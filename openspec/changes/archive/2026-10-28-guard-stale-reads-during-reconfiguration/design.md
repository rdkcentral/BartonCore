# Design: Guard stale reads during device reconfiguration

Make public reads of a device that is being reconfigured safe without changing the public API: the stored record is replaced in one step, writes made during the reconfiguration are kept, and clients are told what changed. Also order startup readiness after reconfiguration flagging and fix the reconfiguration lifecycle defects this work depends on.

## Context

Reconfiguration (`reconfigureDeviceTask()` in `core/src/deviceService.c`) rebuilds an existing device on its own delayed-task thread when its device class version or an endpoint profile version changed, when its `reconfRequired` metadata (`COMMON_DEVICE_METADATA_RECONFIGURATION_REQUIRED`) is set, or when a driver requests it after a firmware upgrade. It takes a snapshot of the stored device, builds a new `icDevice` through the driver (`configureDevice()`, `fetchInitialResourceValues()`, `registerResources()`), copies custom data from the snapshot into the new device (`yoinkCustomizedDeviceData()`), then deletes the stored record (`jsonDatabaseRemoveDeviceById()`) and adds the new one (`finalizeNewDevice()` → `jsonDatabaseAddDevice()`) with events disabled.

That leaves four problems for public reads, all present on `main`:

- Between the delete and the add, the device has no record. A read in that window finds nothing: `get_device_by_id()` returns `NULL`, `read_metadata()` of a device-level URI succeeds with no value (the database treats an unknown device-level metadata URI as accessible), a read of an endpoint-level metadata URI fails as not accessible, a list omits the device, and a metadata write fails. If the add fails, the device is gone for good.
- Custom data is copied from the snapshot, so metadata written after the snapshot is lost. Resource updates made after the snapshot are applied to the record about to be replaced, or dropped when the resource exists only in the new model (`updateResource()` silently ignores a resource it cannot find).
- The rebuilt device is saved without events, so a client that read the old model is never told it changed.
- `subsystemManagerReadyForDevicesCallback()` publishes readiness (`READY_FOR_DEVICE_OPERATION`) before it schedules the startup reconfigurations, so clients that wait for readiness and then load every device read the old models.

Evidence from a downstream client's integration tests shaped this design. One of its services loads its view of all sensor endpoints, and their metadata, once at startup and then relies on events. On every boot observed (21 of 21, across Barton 4.2.0, `main` and an earlier version of this change), that load overlapped a startup reconfiguration, so its view was built from the old model and never corrected. On some boots it read inside the delete-to-add gap: an empty device-level metadata read left a zone without its cloud identifier, so the alarm reported the wrong device (a CI failure, reproduced deterministically by forcing that one read into the gap), and a failed endpoint-level metadata read made the service drop a zone for the whole boot. The same service treats any failed read as "absent" and never retries.

## References

- `core/src/database/jsonDatabase.c` — The device database: a mutex-protected in-memory cache (`devices`, `resourcesByUri`) backed by one storage file per device, which determines how a replacement can be made atomic for readers.
- BartonCommon `storageSave()` (`libs/config/c`) — Writes a temporary file and renames it over the target, keeping a `.bak`, so saving a device under its existing key never leaves the file missing.
- `docs/USING_BARTON_GUIDE.md` — Client guidance for readiness and reconfiguration, updated by this change.
- `docs/barton-device-service-architecture.md` — The architecture document. It does not describe reconfiguration or the database swap, so it needs no change.

## Goals / Non-Goals

**Goals:**

- A public read during a reconfiguration returns the device as it was before, never "missing", and never fails because of the reconfiguration. No public signature changes.
- Metadata written, and resource values updated (for up to 1024 different resources per reconfiguration), while a reconfiguration runs survive it.
- Clients that handle `resource-updated` learn which values a reconfiguration changed, and every client can learn when it finished.
- At startup, devices needing reconfiguration are flagged before readiness is published.
- A failed save keeps the stored record; a record deleted during the reconfiguration is not restored.
- The reconfiguration lifecycle this relies on (pending state, cancellation, timed waits, shutdown) is correct.

**Non-Goals:**

- Refusing or blocking reads while a device is reconfiguring (D1).
- Delaying readiness until startup reconfigurations finish (D1).
- Reaching a client that loads its view before connecting to the change signals.
- Changing reconfiguration triggers or how drivers rebuild a device, including drivers that reset live values to defaults when they cannot read the device.
- Replaying changes made through paths other than `updateResource()`.
- Coordinating synchronization with removal and reconfiguration (D6).
- Adding or removing endpoints through reconfiguration, and reporting such changes with endpoint events (D4).

## Decisions

### D1: Serve the stored record; fix the replacement instead of the reads

**Decision:** Public reads keep their current behavior during a reconfiguration and return the stored record, which is the old model until the reconfiguration commits. Correctness comes from the commit: it is atomic for readers (D2), keeps writes made in the meantime (D3) and reports what changed (D4).

**Alternatives considered:**

- *Refuse reads with a retryable error (`DEVICE_RECONFIGURING`, `NOT_READY`).* This was the first version of this change: six single-device reads and `write_metadata` gained `GError **` (a breaking change) and failed while the device was pending. It was dropped after testing it with the downstream client. With the client minimally adapted to the new signatures (passing `NULL`), every boot that reconfigured a device dropped all of that device's zones, where the unchanged client passed the same test: the refusal lasted the whole reconfiguration rather than the ~1 ms gap, and the client treats a failed read as "absent". It also left list getters serving the old model (an error there would hide devices), so clients still needed the completion event, and it made every client choose a retry policy for a state that can last 30 minutes.
- *Block reads until the reconfiguration finishes.* Non-breaking, and it would hide the old model too, but a read could block for up to 30 minutes (sleepy Zigbee) unless bounded, after which it returns the old model anyway; it ties up client threads and IPC pools; and a read made from a driver callback or event handler on the reconfiguration's own thread would wait for itself, the class of ordering bug that dominated the reviews of the first version.
- *Delay readiness until startup reconfigurations finish.* It hides the startup window from clients that wait for readiness, but it covers neither runtime reconfigurations nor clients that do not wait for readiness (the downstream service above starts from its own startup sequence), its delay is bounded only by the slowest driver, and it holds back pairing and everything else that waits for readiness. It can be added later on top of this design.

**Rationale:** The damaging failures observed came from the delete-to-add gap, not from reading the old model. Removing the gap and reporting changes helps every client without any client change, and no client gets worse. Reading the old model before the commit is inherent: the new model does not exist yet, so the only alternatives are an error or a wait, both of which cost clients more.

**Trade-offs:** A client that reads during a reconfiguration sees the old model until the commit (milliseconds for most devices, up to minutes for unreachable or sleepy ones). A client that keeps a copy must handle the change events to be corrected, and must connect to them before loading (D4).

---

### D2: Replace the record in one step under the database lock

**Decision:** Add `jsonDatabaseReplaceDevice()`. Under the database mutex it looks up the stored record, lets the caller merge live data into the replacement (D3), swaps the cache entry (removing the old URI entries and adding the new ones), and only then saves the replacement under the same storage key, as `jsonDatabaseAddDevice()` caches before it saves. Every database read takes the same mutex, so a reader sees either the old record or the new one. If the device has no stored record or the merge declines, nothing is changed; if the replacement can't be cached (for example a model with an invalid or duplicate URI) or the save fails, the old record is put back in the cache and nothing different is left on disk. In every case the call returns `false`. A record deleted after the reconfiguration's last check is therefore not restored, which also closes the window the base code had between that check and the swap.

```c
// core/src/database/jsonDatabase.h
/**
 * Called by jsonDatabaseReplaceDevice() with the database lock held, to merge data from the record currently stored
 * (liveDevice) into its replacement (newDevice) before the replacement is saved. liveDevice is the cached record
 * itself, lent for the call: only read it, and don't keep pointers into it (copy what newDevice needs). The callback
 * must not call back into the database. Return false to abandon the replacement and keep the stored record.
 */
typedef bool (*jsonDatabaseReplaceMergeFunc)(const icDevice *liveDevice, icDevice *newDevice, void *context);

/**
 * Atomically replace a device's stored record with a new one. Readers see either the old record or the new one,
 * never neither. The replacement is cached, then saved over the old record; if either step fails, the old record is
 * kept, in the cache and on disk.
 *
 * @param device the fully populated replacement, with URIs set. Caller still owns it. If merge is not NULL it is
 * modified by the merge: on success it then matches what was stored; on failure it may be partly merged.
 * @param merge optional callback that merges live data into the replacement (see jsonDatabaseReplaceMergeFunc)
 * @param mergeContext passed to merge
 * @param previous optional; on success, receives the record that was replaced, no longer cached (caller destroys it)
 *
 * @return true on success; false if the device is not stored, the merge declined, or the replacement could not be
 * cached or saved. On false the stored record is unchanged. (Should putting it back in the cache fail, which only an
 * allocation failure can cause, it is missing from the cache until the database is next loaded; the file on disk is
 * still unchanged.)
 */
bool jsonDatabaseReplaceDevice(icDevice *device,
                               jsonDatabaseReplaceMergeFunc merge,
                               void *mergeContext,
                               icDevice **previous);
```

```c
// core/src/database/jsonDatabase.c
static void FreeCacheEntryOnly(void *key, void *value)
{
    // The key is the device uuid, owned by the device the entry held
    (void) key;
    free(value);
}

/*
 * Take a device's entry out of the cache, as destroyCacheEntry() does, but keep the device and return it (caller owns
 * it). Caller holds the lock.
 */
static icDevice *DetachCachedDevice(DeviceCacheEntry *entry)
{
    icDevice *device = entry->device;

    removeDeviceURIEntries(device);
    hashMapDelete(devices, device->uuid, strlen(device->uuid) + 1, FreeCacheEntryOnly);

    return device;
}

/*
 * Put a record just taken out of the cache back as it was; takes ownership of device. Caller holds the lock. It was
 * cached before, so only an allocation failure can stop it; the file on disk is unchanged, and the record is then
 * missing from the cache only until the database is next loaded.
 */
static void RestoreCachedDevice(icDevice *device, bool dirty)
{
    // For the log only: a failed load destroys device.
    scoped_generic char *uuid = strdup(device->uuid);

    if (loadDeviceIntoCache(device) == false)
    {
        icLogError(LOG_TAG, "%s: failed to restore device %s in the cache", __func__, stringCoalesce(uuid));

        return;
    }

    // The cache owns device now.
    DeviceCacheEntry *entry = hashMapGet(devices, device->uuid, strlen(device->uuid) + 1);

    if (entry != NULL)
    {
        entry->dirty = dirty;
    }
}

bool jsonDatabaseReplaceDevice(icDevice *device,
                               jsonDatabaseReplaceMergeFunc merge,
                               void *mergeContext,
                               icDevice **previous)
{
    bool retval = false;

    if (device == NULL || device->uuid == NULL)
    {
        icLogWarn(LOG_TAG, "Cannot replace NULL device or device with NULL uuid");

        return false;
    }

    pthread_mutex_lock(&mtx);

    DeviceCacheEntry *liveEntry = hashMapGet(devices, device->uuid, strlen(device->uuid) + 1);

    if (liveEntry == NULL)
    {
        icLogWarn(LOG_TAG, "%s: device %s is not stored; not replacing it", __func__, device->uuid);
    }
    else if (merge != NULL && merge(liveEntry->device, device, mergeContext) == false)
    {
        icLogWarn(LOG_TAG, "%s: merge declined for device %s; keeping the stored record", __func__, device->uuid);
    }
    else
    {
        // Swap the cache entry first, so a replacement that can't be cached is refused before anything is written; the
        // lock keeps readers from seeing neither. Only then save it, swapping back if that fails, so the file on disk
        // never holds a record the cache refused, and a failure leaves the stored record unchanged in both.
        bool oldDirty = liveEntry->dirty;
        icDevice *oldDevice = DetachCachedDevice(liveEntry);

        if (loadDeviceIntoCache(deviceClone(device)) == false)
        {
            icLogError(LOG_TAG,
                       "%s: failed to cache replacement for device %s; putting the stored record back",
                       __func__,
                       device->uuid);
            RestoreCachedDevice(oldDevice, oldDirty);
            oldDevice = NULL;
        }
        else if (saveDevice(device) == false)
        {
            icLogError(LOG_TAG,
                       "%s: failed to save replacement for device %s; putting the stored record back",
                       __func__,
                       device->uuid);
            hashMapDelete(devices, device->uuid, strlen(device->uuid) + 1, freeDevicesItem);
            RestoreCachedDevice(oldDevice, oldDirty);
            oldDevice = NULL;
        }
        else
        {
            retval = true;
        }

        if (retval && previous != NULL)
        {
            *previous = oldDevice;
        }
        else
        {
            deviceDestroy(oldDevice);
        }
    }

    pthread_mutex_unlock(&mtx);

    return retval;
}
```

**Alternatives considered:**
- *Keep delete-then-add but hold a new lock across both from `deviceService.c`.* Rejected: every reader would need the new lock, and a failed add would still lose the device.
- *Save first, then swap the cache, restoring the old record in the cache and on disk if the swap fails.* Rejected: the restore is itself a write that can fail, leaving the disk holding a record the cache refused (loaded, or failed over to `.bak`, at the next start) while the call reports the stored record unchanged. Caching first means a refused replacement is never written.

**Rationale:** `storageSave()` already replaces a file atomically (temporary file and rename, with a `.bak`), so saving under the existing key never leaves the device without a file on disk either; the previous design's exposure to a crash between delete and add is gone.

**Trade-offs:** The database lock is held a little longer than for an add (the merge, a clone of the replacement and a file write). Putting the old record back in the cache after a failure can itself fail only on an allocation failure (the same record was cached before); the device is then missing from reads until the database is next loaded, and its file on disk is unchanged.

---

### D3: Carry custom data over from the live record and replay updates made while the task ran

**Decision:** The merge callback, run under the database lock, carries device and endpoint metadata (other than the device's reconfiguration-required flag, which the commit clears; see D4), the date added and endpoint labels over from the record as stored at commit time (instead of the snapshot), and then applies the resource updates recorded while the reconfiguration task ran. Updates are recorded in `updateResource()`, only while the task is running (not during a scheduled delay), excluding the high-frequency `dateLastContacted`. Only the latest update of each resource is kept, in a map keyed by endpoint and resource: replaying it gives the same result as replaying every update in order, and the map stays bounded by the resources the device reports however often, and for however long, it reports them. A device can report resources it doesn't have, so new keys stop being added at `RECORDED_RESOURCE_UPDATES_LIMIT` (1024, far more than any real device has), with one warning; keys already recorded keep being updated. The reconfiguration's own copies (recorded updates, carried-over metadata, the date added, endpoint labels and replayed values the merge sets, and the copy of the replacement that `jsonDatabaseReplaceDevice()` caches), and the stored value copied by `jsonDatabaseSaveResourceValue()` and `jsonDatabaseSaveResourceMode()`, are fail-stop: if memory runs out they abort the process, as GLib allocation does, rather than record or commit a partial copy that would silently lose data; `metadataClone()` aborts likewise. (BartonCommon's list node allocation is unchecked, so a failure there crashes instead; a follow-up ticket covers it.) Stopping loses changes not yet saved to storage, but the stored record stays consistent: the merge runs before anything is saved, and storage writes replace the file whole, so after a restart the reconfiguration-required flag is still set and the reconfiguration runs again. A replayed update to a resource the new model does not have is dropped, as it would be after the commit; so is one whose value `updateResource()` doesn't store either: a resource that is never cached and emits events, whose value it only reports (`UpdateResourceStoresValue()`, shared by both). A never-cached resource that doesn't emit events is stored by `updateResource()`, so its update is replayed. If a stored endpoint is missing from the rebuilt device, the merge declines and the stored record is kept (as `yoinkCustomizedDeviceData()` did).

```c
// core/src/deviceService.c
// A resource update made while its device was being reconfigured.
typedef struct
{
    char *endpointId; // NULL for a device-level resource
    char *resourceId;
    char *value;
    uint64_t timeMillis;
} RecordedResourceUpdate;

// In struct ReconfigureDeviceContext:
//     pthread_mutex_t recordedUpdatesMtx;
//     GHashTable *recordedUpdates;     // "endpointId/resourceId" ("/resourceId" on the device) -> RecordedResourceUpdate
//     bool recordedUpdatesLimitWarned; // RECORDED_RESOURCE_UPDATES_LIMIT was reached and logged

// Global: how many reconfiguration tasks are running.
//     static gint runningReconfigurations;

// Whether updateResource() stores a reported value of this resource. A value that is never cached but emits events is
// only reported; every other value is stored (including one that is never cached and doesn't emit events).
static bool UpdateResourceStoresValue(const icDeviceResource *resource)
{
    return !(resource->cachingPolicy == CACHING_POLICY_NEVER && (resource->mode & RESOURCE_MODE_EMIT_EVENTS) != 0);
}

/*
 * If a reconfiguration of the device is running, record this update so it can be replayed onto the rebuilt record when
 * the reconfiguration commits it. Otherwise an update made while the reconfiguration runs would be lost: applied to the
 * record about to be replaced, or dropped because the resource exists only in the new model. dateLastContacted isn't
 * recorded: it changes on every contact, and the rebuilt record's own value is just as current.
 *
 * An update made while a task is just starting may not be recorded; it is then like one made just before the task ran,
 * which the driver's reading of the device during the reconfiguration supersedes.
 */
static void RecordResourceUpdateDuringReconfiguration(const char *deviceUuid,
                                                      const char *endpointId,
                                                      const char *resourceId,
                                                      const char *newValue)
{
    if (g_atomic_int_get(&runningReconfigurations) == 0 || deviceUuid == NULL || resourceId == NULL ||
        strcmp(COMMON_DEVICE_RESOURCE_DATE_LAST_CONTACTED, resourceId) == 0)
    {
        return;
    }

    g_autoptr(ReconfigureDeviceContext) ctx = NULL;

    mutexLock(&reconfigurationControlMutex);

    if (pendingReconfiguration != NULL)
    {
        ReconfigureDeviceContext *pending =
            hashMapGet(pendingReconfiguration, (char *) deviceUuid, (uint16_t) (strlen(deviceUuid) + 1));

        if (pending != NULL && pending->running == true)
        {
            ctx = acquireReconfigureDeviceContext(pending);
        }
    }

    mutexUnlock(&reconfigurationControlMutex);

    if (ctx == NULL)
    {
        return;
    }

    RecordedResourceUpdate *update = CreateRecordedResourceUpdate(endpointId, resourceId, newValue);
    char *key = g_strdup_printf("%s/%s", endpointId != NULL ? endpointId : "", resourceId);

    // Only the latest update of each resource is kept, replacing any earlier one: replaying it gives the same result as
    // replaying them all in order, and the record stays bounded by the resources the device reports however often it
    // reports them. A device can report resources it doesn't have, so new ones stop being recorded at
    // RECORDED_RESOURCE_UPDATES_LIMIT; those already recorded keep being updated.
    pthread_mutex_lock(&ctx->recordedUpdatesMtx);

    if (g_hash_table_size(ctx->recordedUpdates) < RECORDED_RESOURCE_UPDATES_LIMIT ||
        g_hash_table_contains(ctx->recordedUpdates, key) == TRUE)
    {
        g_hash_table_insert(ctx->recordedUpdates, key, update);
        key = NULL;
        update = NULL;
    }
    else if (ctx->recordedUpdatesLimitWarned == false)
    {
        ctx->recordedUpdatesLimitWarned = true;
        icLogWarn(LOG_TAG,
                  "%s: device %s reported more than %d different resources while being reconfigured; not recording "
                  "updates of further ones",
                  __func__,
                  deviceUuid,
                  RECORDED_RESOURCE_UPDATES_LIMIT);
    }

    pthread_mutex_unlock(&ctx->recordedUpdatesMtx);

    g_free(key);
    DestroyRecordedResourceUpdate(update);
}

/*
 * jsonDatabaseReplaceMergeFunc for a reconfiguration, called with the database lock held. Carries custom data
 * (metadata, date added, endpoint labels) over from the record as it is now rather than from the snapshot the
 * reconfiguration started from, so writes made since the snapshot survive, then replays the resource updates recorded
 * while the reconfiguration ran. The device's reconfiguration-required flag is left out, so the commit clears it in the
 * same write and it is never left set after a commit. Declines (keeping the stored record) if an endpoint of the stored
 * record is missing from the rebuilt one. Running out of memory while copying aborts the process rather than committing
 * a partial copy.
 */
static bool MergeLiveDeviceDataForReconfiguration(const icDevice *liveDevice, icDevice *newDevice, void *context)
{
    ReconfigureDeviceContext *ctx = context;

    linkedListDestroy(newDevice->metadata, (linkedListItemFreeFunc) metadataDestroy);
    newDevice->metadata = CopyMetadataList(liveDevice->metadata, COMMON_DEVICE_METADATA_RECONFIGURATION_REQUIRED);

    icDeviceResource *liveDateAdded = FindResourceInList(liveDevice->resources, COMMON_DEVICE_RESOURCE_DATE_ADDED);
    icDeviceResource *newDateAdded = FindResourceInList(newDevice->resources, COMMON_DEVICE_RESOURCE_DATE_ADDED);

    if (liveDateAdded != NULL && newDateAdded != NULL)
    {
        SetResourceValue(newDateAdded, liveDateAdded->value, liveDateAdded->dateOfLastSyncMillis);
    }

    sbIcLinkedListIterator *it = linkedListIteratorCreate(liveDevice->endpoints);

    while (linkedListIteratorHasNext(it) == true)
    {
        icDeviceEndpoint *liveEndpoint = linkedListIteratorGetNext(it);
        icDeviceEndpoint *newEndpoint = FindEndpointInDevice(newDevice, liveEndpoint->id);

        if (newEndpoint == NULL)
        {
            icLogError(LOG_TAG,
                       "%s: failed to match endpoints for metadata migration! (%s not found)",
                       __func__,
                       liveEndpoint->id);

            return false;
        }

        linkedListDestroy(newEndpoint->metadata, (linkedListItemFreeFunc) metadataDestroy);
        newEndpoint->metadata = CopyMetadataList(liveEndpoint->metadata, NULL);

        icDeviceResource *liveLabel = FindResourceInList(liveEndpoint->resources, COMMON_ENDPOINT_RESOURCE_LABEL);
        icDeviceResource *newLabel = FindResourceInList(newEndpoint->resources, COMMON_ENDPOINT_RESOURCE_LABEL);

        if (liveLabel != NULL && newLabel != NULL)
        {
            SetResourceValue(newLabel, liveLabel->value, liveLabel->dateOfLastSyncMillis);
        }
    }

    pthread_mutex_lock(&ctx->recordedUpdatesMtx);
    GHashTableIter updateIt;
    gpointer recorded = NULL;
    g_hash_table_iter_init(&updateIt, ctx->recordedUpdates);

    while (g_hash_table_iter_next(&updateIt, NULL, &recorded) == TRUE)
    {
        RecordedResourceUpdate *update = recorded;
        icLinkedList *resources = newDevice->resources;

        if (update->endpointId != NULL)
        {
            icDeviceEndpoint *endpoint = FindEndpointInDevice(newDevice, update->endpointId);
            resources = endpoint != NULL ? endpoint->resources : NULL;
        }

        // Updates of resources the rebuilt device doesn't have are dropped, as they would be after the commit. So are
        // values updateResource() only reports without storing (see UpdateResourceStoresValue()).
        icDeviceResource *resource = resources != NULL ? FindResourceInList(resources, update->resourceId) : NULL;

        if (resource != NULL && UpdateResourceStoresValue(resource) == true)
        {
            icLogDebug(LOG_TAG,
                       "%s: replaying update made during reconfiguration: device=%s endpoint=%s resource=%s",
                       __func__,
                       newDevice->uuid,
                       stringCoalesce(update->endpointId),
                       update->resourceId);
            SetResourceValue(resource, update->value, update->timeMillis);
        }
        else
        {
            icLogDebug(LOG_TAG,
                       "%s: not replaying update made during reconfiguration (%s): device=%s endpoint=%s resource=%s",
                       __func__,
                       resource == NULL ? "not in the rebuilt model" : "value not stored",
                       newDevice->uuid,
                       stringCoalesce(update->endpointId),
                       update->resourceId);
        }
    }

    pthread_mutex_unlock(&ctx->recordedUpdatesMtx);

    return true;
}
```

**Alternatives considered:**
- *Compare the live record with the snapshot at commit time and copy the values that changed.* Rejected: it cannot recover an update to a resource that exists only in the new model, which the live record never had (the downstream label case).
- *Record every update in a list, in call order.* Rejected: the list grows with every report for as long as the task runs (up to 30 minutes for a sleepy device), and all of it is replayed under the database lock.
- *Clear the recorded updates when the task takes its snapshot.* Rejected: the rebuilt record's values come from the driver, not the snapshot, so the clear would only discard updates made after the task started (for example from a `metadata-updated` handler).

**Rationale:** Copying from the live record under the same lock as the swap leaves no window in which a metadata write can be lost. Recording at `updateResource()` covers driver reports and client resource writes, which reach the database through it.

**Trade-offs:** Changes made through other paths (for example `deviceServiceUpdateEndpoint()` or a driver saving a resource directly) are not replayed. While any reconfiguration task runs, recording takes `reconfigurationControlMutex` briefly on every `updateResource()` call; otherwise an atomic count of running tasks lets it return at once. An update made just as a task starts may not be recorded; it is then treated like one made just before the task ran. A replayed update is applied over whatever the driver read while rebuilding the device, even when that reading is newer (the update was recorded before the driver read the device); the record then holds the older value until the device next reports that resource. Before this change such updates were lost instead, so the driver's reading always won.

---

### D4: Report changed values with `resource-updated`; leave endpoint changes to the completion event

**Decision:** The commit clears the device's reconfiguration-required flag in the same write (the merge leaves it out of the carried-over metadata, so a failed commit keeps it set and nothing can leave it set after a successful one). After the commit, compare the replaced record with the committed one, and send `resource-updated` for each resource that emits events, whose value `updateResource()` stores, and whose value is new or changed, on the device and on endpoints present in both records. A value `updateResource()` only reports isn't kept current in the record, so there is nothing to compare, and `updateResource()` already reported any update of it made during the reconfiguration. The events are sent outside the database lock, each from a fresh read of the stored resource, and the first only if the resource still gets change events (`ResourceGetsChangeEvents()`: it emits events and its stored value is kept current, the same rule that picks the resources to report), since a client, or a handler of an earlier event on this thread, may change its mode after the commit. Neither reports nor mode changes are ordered with these events: a driver report saved after a read may have sent a newer value first, and a mode change's own event (which `deviceServiceChangeResourceMode()` always sends) may come before the event sent from an older read. So every event is followed by another read, and the stored resource is sent again whenever its value or mode differs from what was sent. Once a client has silenced the resource, only a mode that differs from the last event's is sent again: the last event then carries its stored mode. Like the mode change's own event (which `deviceServiceChangeResourceMode()` sends with the stored value), such a re-send carries the value stored at its read; a change of the value alone sends nothing, as for any resource that doesn't emit events. Sending an older value with the new mode instead would invent a record never stored, and could end on a value older than the one the mode change's own event already carried. The loop therefore ends on the stored resource as of its last read (for a silenced resource, on its stored mode), and a change saved after that read sends its own event after the loop's last one: a report of a resource that emits events, or a mode change. The loop is bounded: if the value or mode changes again before each re-send, it stops after `RECONFIGURATION_EVENT_RESEND_LIMIT` (8) re-sends, and clients may then hold an older value or mode than the stored one; the completion event follows the change events, and a client that re-reads the device on it, as the guide recommends, sees the stored values. A stop begun on another thread while an event is between its check and its send is followed by that one event (the stop waits for the task, for up to 120 seconds); the spec allows it. So does the spec for a removal on another thread that stops waiting for the reconfiguration (its 60-second wait), after which one such event can follow `device-removed`; that wait is a separate, pre-existing problem. Separately, as for any two concurrent reports of one resource, an event for a report on another thread can arrive after these events, even after the completion event, and leave a client with an older value until the value next changes; that race is not specific to reconfiguration and is left to a separate change. Both are accepted (see Trade-offs below). Handlers run on the reconfiguration's own thread, where a removal or stop doesn't wait for the task, so the events stop as soon as the device is gone or shutdown has begun. No `device-added`, `device-removed`, `endpoint-added` or `endpoint-removed` is sent. The completion event (D7) follows and is the cue to re-read the device for anything else, such as an endpoint the reconfiguration added. `fetchInitialResourceValues()` becomes optional during reconfiguration, as it already is during pairing: the Matter drivers do not provide it, and calling it unconditionally crashed every Matter reconfiguration (found by the new integration test).

```c
// core/src/deviceService.c
// Whether a reconfiguration's change events announce this resource from the stored record: it emits events and its
// stored value is kept current. A value updateResource() only reports isn't, so its events come from the reports.
static bool ResourceGetsChangeEvents(const icDeviceResource *resource)
{
    return (resource->mode & RESOURCE_MODE_EMIT_EVENTS) != 0 && UpdateResourceStoresValue(resource) == true;
}

// How many times SendResourceChangeEvent() re-sends one resource's stored record (value and mode), after its first
// event, before it stops.
#define RECONFIGURATION_EVENT_RESEND_LIMIT 8

/*
 * Send resource-updated for a resource the reconfiguration changed, unless the device is gone or shutdown has begun (a
 * handler of an earlier event, run on this thread, may have removed the device or stopped the service; neither waits
 * for this task). Every event is sent from a fresh read of the stored resource, and every event is followed by another
 * read: if what is stored differs from what was just sent, it is sent again (for a silenced resource, only if its
 * mode differs; see below). So the last event matches the stored resource as of the last read (for a silenced
 * resource, its stored mode), and anything saved after that read sends its own event, if any, after it.
 *
 * This matters because neither reports nor mode changes are ordered with these events: a driver report saved after a
 * read may already have sent a newer value, and a client (or a handler of an earlier event on this thread) may change
 * the resource's mode, whose own event (sent by deviceServiceChangeResourceMode()) can come before the one sent from
 * the older read. The first event is sent only if the resource still gets change events (ResourceGetsChangeEvents()).
 * After that, while it gets change events it is sent again when its value or mode differs. Once it is silenced (a
 * client has turned its events off), it is sent again only when its mode differs from the last event's, so the last
 * event carries its stored mode. Like the mode change's own event, such a re-send carries the value stored at its read;
 * a value change alone doesn't trigger one, as for any resource that doesn't emit events.
 *
 * This is bounded: a resource whose value or mode changes again before each re-send stops the loop after
 * RECONFIGURATION_EVENT_RESEND_LIMIT re-sends, and clients may then hold an older value or mode than the stored one
 * until the next change. Returns false if events must stop.
 */
static bool SendResourceChangeEvent(const char *deviceUuid, const char *uri)
{
    g_autofree char *sentValue = NULL;
    uint8_t sentMode = 0;

    for (int sends = 0;; sends++)
    {
        if (IsDeviceGoneOrStopping(deviceUuid) == true)
        {
            return false;
        }

        scoped_icDeviceResource *stored = jsonDatabaseGetResourceByUri(uri);

        if (stored == NULL)
        {
            break;
        }

        if (sends == 0)
        {
            if (ResourceGetsChangeEvents(stored) == false)
            {
                break;
            }
        }
        else
        {
            // Defensive: a resource whose value updateResource() doesn't store has no value to send. Its caching
            // policy changes only when the record is replaced (by a commit, not while this runs, or by a database
            // reload or restore) or a resource or endpoint is saved whole (jsonDatabaseSaveResource(),
            // jsonDatabaseSaveEndpoint()).
            if (UpdateResourceStoresValue(stored) == false)
            {
                break;
            }

            bool sameMode = stored->mode == sentMode;
            bool sameValue = stringCompare(stored->value, sentValue, false) == 0;

            // Silenced: only a mode change is re-sent.
            bool resend = sameMode == false || (sameValue == false && ResourceGetsChangeEvents(stored) == true);

            if (resend == false)
            {
                break;
            }
        }

        if (sends > RECONFIGURATION_EVENT_RESEND_LIMIT)
        {
            icLogWarn(LOG_TAG,
                      "%s: %s kept changing while its reconfiguration's change events were sent; stopped re-sending",
                      __func__,
                      uri);
            break;
        }

        sendResourceUpdatedEvent(stored, NULL);
        g_free(sentValue);
        sentValue = g_strdup(stored->value);
        sentMode = stored->mode;
    }

    return true;
}

// Returns false if events must stop (see SendResourceChangeEvent()).
static bool
SendResourceChangeEvents(const char *deviceUuid, icLinkedList *previousResources, icLinkedList *currentResources)
{
    sbIcLinkedListIterator *it = linkedListIteratorCreate(currentResources);

    while (linkedListIteratorHasNext(it) == true)
    {
        icDeviceResource *resource = linkedListIteratorGetNext(it);

        // A value updateResource() only reports isn't kept current in the record, so there is nothing to compare; any
        // update made during the reconfiguration was already reported by updateResource().
        if (ResourceGetsChangeEvents(resource) == false)
        {
            continue;
        }

        icDeviceResource *previous =
            previousResources != NULL ? FindResourceInList(previousResources, resource->id) : NULL;
        bool changed =
            previous == NULL ? resource->value != NULL : stringCompare(previous->value, resource->value, false) != 0;

        if (changed == true && SendResourceChangeEvent(deviceUuid, resource->uri) == false)
        {
            return false;
        }
    }

    return true;
}

/*
 * Tell clients what a reconfiguration changed, with the event they already handle: resource-updated for each resource
 * (that emits events and is cached) whose value is new or changed, on the device and on endpoints present in both
 * records. Endpoints a reconfiguration adds are not reported here; clients learn of them from the completion event.
 * Stops once the device is gone or shutdown has begun.
 */
static void SendReconfigurationChangeEvents(const icDevice *previous, icDevice *current)
{
    if (SendResourceChangeEvents(current->uuid, previous->resources, current->resources) == false)
    {
        return;
    }

    sbIcLinkedListIterator *it = linkedListIteratorCreate(current->endpoints);

    while (linkedListIteratorHasNext(it) == true)
    {
        icDeviceEndpoint *endpoint = linkedListIteratorGetNext(it);
        icDeviceEndpoint *previousEndpoint = FindEndpointInDevice(previous, endpoint->id);

        if (previousEndpoint != NULL &&
            SendResourceChangeEvents(current->uuid, previousEndpoint->resources, endpoint->resources) == false)
        {
            return;
        }
    }
}

/*
 * Commit a rebuilt device: replace its stored record in one step (see jsonDatabaseReplaceDevice()), merging in live
 * data and the updates recorded during the reconfiguration and clearing its reconfiguration-required flag, then send
 * the change events. The device is never without a record, and on failure (including a record removed meanwhile) the
 * stored record is left as it is.
 */
static bool CommitReconfiguredDevice(ReconfigureDeviceContext *ctx, icDevice *newDevice)
{
    setUris(newDevice);

    icDevice *previous = NULL;

    if (jsonDatabaseReplaceDevice(newDevice, MergeLiveDeviceDataForReconfiguration, ctx, &previous) == false)
    {
        return false;
    }

    icLogDebug(LOG_TAG, "device finalized:");
    devicePrint(newDevice, "");

    SendReconfigurationChangeEvents(previous, newDevice);
    deviceDestroy(previous);

    return true;
}
```

```c
// core/src/deviceService.c, RunReconfiguration()
                else if (driver->fetchInitialResourceValues != NULL &&
                         driver->fetchInitialResourceValues(driver->callbackContext, newDevice, initialValues) == false)
```

**Alternatives considered:**

- *Only the completion event (`device-configuration-completed`), after which clients re-read the device.* Kept as well, but on its own it helps only clients written for it; `resource-updated` updates clients that already track resource changes.
- *After the re-send limit, mark the resource as owed an event, and have its next `updateResource()` send the stored value even if unchanged.* Tried and dropped. It moved the re-send loop onto driver threads, where a commit of the same device can run concurrently, and each fix for the races that followed (a stale copy sent, a resource the commit made report-only, the report's metadata, marks outliving the service) added branches whose combinations opened new ones. The staleness it prevented is the same as for concurrent reports of one resource without this change, and re-reading the device on the completion event corrects it.
- *Also send `endpoint-added` and `endpoint-removed` for endpoints the device gained or lost.* Dropped from this change. A reconfiguration cannot remove an endpoint today (the merge declines, D3, so that event could never be sent), and adding endpoints through reconfiguration is not something clients or the reconfiguration flow are designed around yet. Handling endpoint changes during reconfiguration, including how to report them, is left to a separate change.

**Rationale:** In the downstream tests, the label events produced by this change reached the client's existing resource handler and corrected its zones whenever the client had subscribed before the commit.

**Trade-offs:** A client that loads its view before connecting to these signals misses events sent in between; no event can reach it. The guide and the list getters' docblocks tell clients to connect first. A large device can produce a burst of events. A resource whose value or mode changes during every one of its re-sends stops them at a fixed limit, which can leave a client that only follows `resource-updated` holding an older value or mode than the stored one until it next changes (late for a device that rarely reports); a client that re-reads the device on the completion event sees the stored values. An event for a concurrent report of the same resource on another thread can arrive after the change events, and even after the completion event, as it can outside reconfiguration; re-reading on the completion event doesn't cover that case. An endpoint added by a reconfiguration is reported only through the completion event. A driver that cannot read the device during a reconfiguration and falls back to defaults (for example a cloud driver without fresh data) now reports that reset through `resource-updated`, which it previously did silently; the reset itself is out of scope.

---

### D5: Public API documentation instead of new API

**Decision:** No public signature changes. Document scoped assumptions on the API: the list getters say their results are copies and that a client keeping them should connect to `resource-updated` and `device-configuration-completed` before calling; the single-item getters say their result is a copy; `resource-updated` says it also fires on reconfiguration; `device-configuration-completed` says the device may have changed; `READY_FOR_DEVICE_OPERATION` says some devices may still be reconfiguring.

**Alternative considered:** A non-breaking `b_core_client_is_reconfiguring(uuid)` query, or an `isReconfiguring` flag on returned devices. Rejected: reads already return a consistent record and clients are told when it changes, so a client would have nothing useful to do with the answer.

**Rationale:** Clients that never read the guide or release notes still see the assumptions where they call the API.

---

### D6: Close the startup window

**Decision:** Readiness is split into two flags under `subsystemsAreReadyMutex`: `subsystemsReadyForDevices` (internal, set first and used by the startup reconfiguration's failure fallback) and `deviceOperationsReady` (what `deviceServiceIsReadyForDeviceOperation()` returns, and therefore the status's `isReadyForDeviceOperation`/`isReadyForPairing` and discovery's driver filtering). `subsystemManagerReadyForDevicesCallback()` runs the startup pass synchronously, marking every device that needs reconfiguring as pending, and only then sets `deviceOperationsReady`, notifies drivers and sends `READY_FOR_DEVICE_OPERATION`, unless shutdown has begun (checked under the mutex; shutdown sets its flag before clearing both readiness flags under the same mutex, so readiness is never re-published after it). `deviceServiceIsReadyForDeviceOperation()` also checks the shutting-down flag, a ready callback arriving after shutdown has begun is ignored, and shutdown waits (up to 120 s) for a startup pass in progress, since the pass now runs on the ready-callback thread rather than the thread pool shutdown already waited for; a pass on shutdown's own thread is not waited for. Shutdown is claimed atomically, so a second stop repeats nothing, and start returns false if a ready-event handler on its own thread stopped the service during it (stopping it from another thread during start is not supported).

```text
subsystemManagerReadyForDevicesCallback():
    set subsystemsReadyForDevices = true
    startDeviceInitialization()        <-- marks every device needing reconfiguration pending (synchronously)
    if not shutting down (checked under subsystemsAreReadyMutex):
        set deviceOperationsReady = true    <-- readiness becomes observable here, and only here
        notifyDriversForServiceStatusChange()
        sendDeviceServiceStatusEvent(ReadyForDeviceOperation)
```

A failed startup reconfiguration falls back to `DeviceSynchronizationTask()` (renamed from `deviceInitializationTask()`, since it now only synchronizes), unless the device's record is gone or the service is stopping (then it only logs at debug level), run on the reconfiguration's own thread while the device is still pending, as on the base code, so a removal or shutdown waits for it; drivers without `synchronizeDevice()` are skipped (the previous direct call crashed for them). A repeated pass (the subsystem manager can call the ready callback more than once) skips a device already pending and re-checks the others against their current record. `startDeviceInitialization()` decides with an internal `DeviceNeedsReconfiguring(const icDevice *)` on the devices it already loaded.

**Alternatives considered:** A single readiness flag set after the pass, rejected because the fallback needs subsystem readiness during the pass. A separate mechanism holding shutdown until an in-flight readiness notification is delivered, not needed: readiness already reads false once shutdown begins, and shutdown waits for that notification as part of the startup pass it belongs to. Coordinating synchronization with removal and reconfiguration (deferring a synchronization during a removal or reconfiguration, removal waiting for a running synchronization, deferring a reconfiguration while one runs, and handing a skipped synchronization on), tried and dropped: each hand-off depended on which party finished first, and each fix for one order broke another.

**Rationale:** Once readiness is observable, every device that needs reconfiguring is already pending, so whatever acts on readiness finds it pending rather than racing the pass: a removal waits for or cancels its reconfiguration, a driver notified of readiness sees it as pending, and a sleepy Zigbee device that checks in is fast-polled for it. Clients cannot query the pending state; for them, readiness still does not mean that startup reconfigurations are done.

**Trade-offs:** Readiness is published slightly later (the version checks, and a metadata read per device whose versions match). Startup synchronization and zero-delay reconfiguration can now call a driver before its `serviceStatusChanged()` sees the ready status; no in-tree driver depends on the old order.

---

### D7: Announce when a reconfiguration finishes

**Decision:** `FinishReconfiguration()` runs the completion callback while the device is still pending, then in one locked step moves the context from the pending map to a list of finishing reconfigurations, sends `device-configuration-completed` (success) or `device-configuration-failed` with session discovery type `B_CORE_DISCOVERY_TYPE_NONE` through `sendDeviceReconfigurationCompletedEvent()` or `sendDeviceReconfigurationFailedEvent()`, and leaves the list. Removal and shutdown wait for finishing reconfigurations as well as pending ones, so the event precedes `device-removed` and teardown. No event is sent once shutdown has begun (except one already decided, which shutdown waits for, for up to 120 seconds; a follow-up ticket covers what happens when that wait gives up) or when the device has no stored record. A failed commit is reported as failure; because the stored record is kept (D2), the failed event is sent.

For the whole of a device's removal, new reconfigurations of it are refused, kept, and requested again if the removal fails, unless a reconfiguration of the device is still running then. A request for a device with no stored record is refused. Removal and shutdown do not wait for a reconfiguration running on their own thread (a handler of an event it sends, such as `metadata-updated`); the task then stops as failed, without an event, if the device is gone or shutdown has begun, and checks the same just before its commit. A removal made once shutdown has begun returns false without removing the device.

**Alternative considered:** A dedicated `device-reconfigured` signal, rejected as new public surface that duplicates the configuration events. Failing a running reconfiguration when a removal asks it to stop, dropped: when that removal then failed, the reconfiguration was lost, and requesting it again needed hand-offs with gaps in both orders.

**Rationale:** Reconfiguration was silent; clients holding a copy had no cue to re-read.

**Trade-offs:** Removal can wait up to 60 s, and stop up to 120 s, for a running reconfiguration and its event, so a client handler that blocks on the thread doing either holds it that long. Startup reconfigurations can finish, and send their event, before `READY_FOR_DEVICE_OPERATION`.

---

### D8: The pending state must not outlive the scheduled work

**Decision:** Every exit path from `deviceServiceReconfigureDevice()` clears the pending entry, and the related pre-existing defects are fixed:

- Scheduling failure (`scheduleDelayTask()` returns 0) removes the context from the pending map and releases the task's reference; a refused insert releases both references.
- Zero-delay use-after-free: the scheduler holds its own reference and holds `ctx->mtx` from before the device becomes pending until the task handle is stored, so a task that finishes first cannot free the context, and a removal waits for the handle and cancels the task.
- `CancelReconfigurationTask()` counts a cancel only if `cancelDelayTask()` returned the task's reference (released, fixing a leak); otherwise the task is told to terminate and, on removal, waited for. The handle is cleared under `ctx->mtx` whenever the task stops owning it, so a freed or reused handle is never cancelled.
- The pending entry is removed only if it is still the given context; the map refuses inserts once shutdown starts; `cancelPendingReconfigurationTasks()` snapshots contexts under the control lock and works on them after releasing it.
- Timed waits actually wait: both reconfiguration condition variables are created with `initTimedWaitCond()` (the shared one once, via `pthread_once`), because `incrementalCondTimedWait()` computes a monotonic deadline and every wait on the default realtime clock returned at once. The removal wait checks that its context is still pending before each wait, and the shutdown wait uses an overall 120 s deadline.
- A `device.reconfiguration.pending` gauge reports the number of pending reconfigurations.
- `stopMainLoop()` quits until the event thread reports its loop returned (a quit issued before the loop started was lost, hanging stop); a stop on the event thread itself quits once and detaches it.

**Alternative considered:** Leaving these defects to follow-up tickets. Rejected for the ones above: the change events, the completion event and the commit's checks rely on an accurate pending state and on removal and shutdown really waiting.

**Rationale:** A device stuck pending would otherwise keep recording updates and block removals, and a cancel that did not take effect let a removal return while the task still re-saved the device.

**Trade-offs:** Shutdown can take up to 120 s longer when a reconfiguration is running, as the code always intended. A thread that fails to start after `scheduleDelayTask()` returned a handle is not detected.

## Data Storage

No schema or file-format change. The device's storage file is rewritten in place by `storageSave()` instead of being deleted and re-created. In memory, `DeviceCacheEntry` for the device is replaced under the database mutex, with its `resourcesByUri` entries removed and re-added in the same critical section.

## Data Structures

`RecordedResourceUpdate` (D3) holds one recorded update: endpoint ID (`NULL` for a device-level resource), resource ID, value and the time it was made. `ReconfigureDeviceContext` gains `recordedUpdatesMtx` and `recordedUpdates` (a `GHashTable` holding the latest update per endpoint and resource), created with the context in `deviceServiceReconfigureDevice()` and destroyed in `destroyReconfigureDeviceContext()`. `jsonDatabaseReplaceMergeFunc` (D2) is the merge callback type.

## Interfaces

### Public C API (`api/c/public/barton-core-client.h`)

| Function or signal | Change |
| --- | --- |
| `b_core_client_get_devices`, `_get_devices_by_device_class`, `_get_devices_by_subsystem`, `_get_endpoints_by_profile` | Docblock: results are copies; connect to the change signals before calling if you keep them |
| `b_core_client_get_device_by_id`, `_get_device_by_uri`, `_get_endpoint_by_id`, `_get_endpoint_by_uri`, `_get_resource_by_uri` | Docblock: the result is a copy |
| `resource-updated` | Also sent when a reconfiguration adds or changes the value of a cached resource that emits events, with no metadata |
| `device-configuration-completed` / `-failed` | Also sent, with session discovery type `NONE`, when an existing device's reconfiguration finishes |
| `b_core_client_start`, `b_core_client_stop`, `b_core_client_remove_device` | Docblocks describe the waits and the stop-during-start behavior (D6, D7) |

### Status event (`api/c/public/events/barton-core-status-event.h`)

`B_CORE_STATUS_CHANGED_REASON_READY_FOR_DEVICE_OPERATION` is documented: paired devices can be read and operated; some may still be reconfiguring, and each reports its configuration event when done.

### Driver API (`api/c/public/device-driver/device-driver.h`)

`serviceStatusChanged` is documented: the notification is not synchronized with `shutdown()`, and can arrive after startup synchronization or reconfiguration has already called `synchronizeDevice()` or `configureDevice()` (D6).

### Deprecated private API (`api/c/public/private/deviceServicePrivate.h`)

`deviceServiceIsReadyForDeviceOperation()` and `deviceServiceIsReconfigurationPending()` are documented: readiness becomes true only after the startup pass has flagged devices and false once shutdown begins; pending means scheduled or running; `deviceServiceDeviceNeedsReconfiguring()` reads the device's current record. `deviceServiceReconfigureDevice()` now documents when its completion callback isn't called: for a request that isn't scheduled (no device ID, no stored record, a duplicate, the service stopping, or a scheduling failure), and for a scheduled one cancelled before it starts by a removal or stop; that a scheduled one which finds, when it starts, that the device's record is gone or the service has begun stopping (for example, a handler of its `metadata-updated` event removed the device or stopped the client) gets the callback with failure without being rebuilt (as on main for a record that is gone; on main a stopping service didn't stop it); and that one made during a removal is held, then dropped if the removal succeeds (or a reconfiguration is pending then) or made again if it fails, merged with any other held request. On main a duplicate, a request after shutdown and a scheduling failure also got no callback (and a missing device ID crashed), and a request whose device had disappeared by the time it ran got the callback with failure. New here are the refusal of a device with no stored record, the holding of requests during a removal, and the stop, before any driver call, of a reconfiguration that finds the record gone or the service stopping when it starts: they keep a reconfiguration from re-saving a removed device or starting once shutdown has begun.

### Reference application (`reference/src/coreCategory.c`)

Two commands that crashed on an unknown device ID now report it, and an uninitialized `GError` is initialized. These were found while testing the change.

### Internal

`jsonDatabaseReplaceDevice()` (D2), `jsonDatabaseSaveResourceValue()` and `jsonDatabaseSaveResourceMode()` are new in `core/src/database/jsonDatabase.h`. The last two save only a resource's value and sync time, or only its mode, so a copy read before a commit can't write the old model's mode, or an old value, over the rebuilt record; `updateResource()` and `deviceServiceChangeResourceMode()` use them instead of `jsonDatabaseSaveResource()`. Both return `false` only if the resource is no longer stored (a failed storage write is logged and leaves the device dirty, to be written later); the callers then send no event, and the mode change fails. `sendDeviceReconfigurationCompletedEvent()` and `sendDeviceReconfigurationFailedEvent()` are new in `core/src/event/deviceEventProducer.h`.

## Implementation Detail

### Thread safety

- `subsystemsReadyForDevices` and `deviceOperationsReady` are read and written under `subsystemsAreReadyMutex`.
- `pendingReconfiguration` and `finishingReconfigurations` are accessed under `reconfigurationControlMutex`.
- `RecordResourceUpdateDuringReconfiguration()` first reads `runningReconfigurations` atomically (incremented and decremented under `reconfigurationControlMutex` with each context's `running` flag) and returns if it is zero. Otherwise it takes `reconfigurationControlMutex` only to look the context up and take a reference, then stores the update under `recordedUpdatesMtx`; it never holds both.
- The merge callback runs under the database mutex and takes `recordedUpdatesMtx` inside it. Nothing takes the database mutex while holding `recordedUpdatesMtx`, so the order database → `recordedUpdatesMtx` has no reverse edge. The merge does not call back into the database.
- The scheduler's lock order is `ctx->mtx` → `reconfigurationControlMutex` → leaf locks (gauge, logging), `ctx->mtx` → the delayed-task lock, and `ctx->mtx` → the database lock. `cancelPendingReconfigurationTasks()` no longer nests the other way.
- Change events are sent after the commit, outside the database lock, on the reconfiguration's thread, before the completion event; removal and shutdown on other threads wait for that thread as for the reconfiguration. A removal or stop from a handler on that thread doesn't wait, so the events re-check before each send and stop once the device is gone or shutdown has begun. A driver report on another thread can save and announce a value between the commit and the corresponding change event; each change event is sent from a fresh read and followed by another read (D4), so the newer value is sent again, within the re-send limit, though an event for a concurrent report still being sent on another thread can arrive after them, even after the completion event. A report that read the resource before the commit and saves after it (blocked on the database mutex while the commit held it) writes only the value and sync time (`jsonDatabaseSaveResourceValue()`), so the rebuilt record's mode and caching policy survive; a mode change likewise writes only the mode.

### GObject / GIR

No new types, functions, signals or properties, and no signature changes. The GIR typelib only picks up the docblock text.

## Migrations

No data migration: records are rewritten in place. No breaking API change, so no major version bump. Rollback is a revert.

Guidance for consumers (also in `docs/USING_BARTON_GUIDE.md`):

- To keep a view of devices, connect to `resource-updated` and the configuration events before reading it.
- Re-read a device on `device-configuration-completed`/`-failed` with session discovery type `NONE` if you keep a copy.
- Readiness does not mean startup reconfigurations are done.
- `b_core_client_stop()` can take up to 240 s longer: up to 120 s for running reconfigurations and their completion events, and up to 120 s for a startup pass in progress. A host that ends the process sooner has an interrupted reconfiguration retried at the next start.

## Testing Philosophy

### Commit, replay and change events

`core/test/src/deviceServiceReconfigurationTest.c` starts the real device service with drivers, subsystems and events faked via `--wrap`, keeps devices in the real JSON database in a temporary directory, and captures scheduled reconfigurations so each test decides when they run. A fake driver can give the rebuilt device's endpoint a label resource the stored endpoint lacks, a device resource the stored device lacks, and a never-cached, event-only resource with a default value. Tests cover: a failed save keeping the stored record and reporting failure with a failed event; an update made during driver configuration to a resource only the new model has being replayed and reported with `resource-updated`; an update made while the reconfiguration is only scheduled not being replayed; an update made after the task started but before its snapshot (from a `metadata-updated` handler) being replayed; only the latest of many updates of one resource being replayed and reported, once; a never-cached value being reported once and neither replayed nor reported again, nor its default reported; a value reported just after the commit being what the commit's event for it carries; removal and stop from a `resource-updated` handler stopping the remaining change events; the label, endpoint and device metadata and date added of the stored record replacing the rebuilt device's defaults, with only changed resources that emit events reported; a successful commit clearing the reconfiguration-required flag; a rebuilt device lacking a stored endpoint being declined, keeping the record and its reconfiguration-required flag; resources of an added endpoint not being reported; a reader started while the database lock is held for a replacement staying blocked until it finds the new record; a stored never-cached value (no events) being replayed; a value that keeps changing faster than the re-sends stopping them at the limit, the reconfiguration completing, and an unchanged report afterwards sending nothing; a resource silenced after its event was read ending with its stored mode, whether or not its value changed, re-sent only for its mode, and ending with its stored value and mode when events are turned back on and a newer value reported, or the mode changed again, before the event sent from that read; a resource that a handler of an earlier change event made stop emitting events getting no change event; each endpoint present in both records reporting its changes; a value cleared to no value being reported once; a report for another device made during a reconfiguration being stored as usual; `dateLastContacted` not being replayed; a successful removal no longer refusing requests for a device paired again under the same ID; a failed removal with no refused request requesting nothing; a report and a mode change straddling the commit (held just after their read) keeping the rebuilt mode and value, or, when the commit drops the resource, sending no event and failing the mode change; the recorded-update limit not recording a resource first reported after it while still updating resources already recorded; metadata written during the reconfiguration surviving it; a record deleted just before the commit not being restored and no event being sent; a driver without `fetchInitialResourceValues` being reconfigured; and a reader thread polling the device while it is replaced 200 times never finding it missing.

`core/test/src/database/jsonDatabaseTest.c` tests `jsonDatabaseSaveResourceValue()` (keeps the stored mode and caching policy) and `jsonDatabaseSaveResourceMode()` (keeps the stored value and sensitive flag), and tests `jsonDatabaseReplaceDevice()` directly against mocked storage: a successful replacement returning the previous record and persisting the new one; a device that isn't stored, and a merge that declines, writing nothing; and a replacement that can't be cached, or can't be saved, keeping the stored record in the cache and on disk (checked by reloading the database from storage).

### Lifecycle

The same suite covers the D6–D8 paths: devices flagged before readiness is published; readiness withheld or withdrawn once shutdown begins, and not carried over to a client started again in the same process; completion un-pending before the event and the startup failure fallback; scheduling failure; cancellation that does or does not take effect; removal and shutdown blocking until a running reconfiguration finishes, with the completion event before `device-removed`; removals and stops made from a reconfiguration's own handlers (reporting failure to the caller), and a reconfiguration that finds shutdown begun when it starts stopping before any driver call; requests made during removals, finishing events and for unknown devices; repeated startup passes; the pending gauge; and the zero-delay use-after-free. Waits are bounded, so a regression fails rather than hangs.

### Public API and events

`api/c/test/barton-core-client-test.c` covers `sendDeviceReconfigurationCompletedEvent()` and `sendDeviceReconfigurationFailedEvent()` and the `NONE` session type.

### Integration

`testing/test/reconfiguration_test.py` commissions a matter.js device and calls the exported `deviceServiceReconfigureDevice()` through `ctypes`, because reconfiguration has no public trigger and the client cannot be restarted in-process. It checks that a device with a pending reconfiguration is still served by single-device, URI and list reads; that removing a device, or stopping the client, cancels a not-yet-started reconfiguration (stop returns well within its wait and sends no configuration event); and that during a real reconfiguration of the Matter device repeated single-device and list lookups never miss it, `device-configuration-completed` arrives, and each cached resource whose last `resource-updated` came before that event, with none after, had its stored value in it.

### Downstream verification

The downstream client's integration tests were run against this design with the client unchanged: the original test passed in loops; a device-level metadata read forced into the replacement waited on the database lock and returned the value; and with the commit delayed past a cloud update, the update was replayed and reached the client through `resource-updated`, where the base code lost it.

## Documentation Plan

### `docs/USING_BARTON_GUIDE.md`

**Audience:** Client developers

Section "Service Readiness and Device Reconfiguration": what reconfiguration is; that reads during it return the old model and never miss the device; that writes during it are kept; the `resource-updated` events and the completion event; connecting to the signals before loading a view; what readiness does and does not mean; when no configuration event is sent; and the waits in stop and remove.

### `api/c/public/barton-core-client.h` and `api/c/public/events/barton-core-status-event.h`

**Audience:** Client developers

The scoped docblocks listed under Interfaces.

### OpenSpec

**Audience:** Barton developers

`openspec/specs/public-api/spec.md` gains "Reads and writes during device reconfiguration", "Reconfiguration completion notification" and "Reconfiguration change notification", and corrects "Resource operations". `openspec/specs/core-services/spec.md` gains "Reconfiguration pending state", "Atomic reconfiguration commit" and "Pending reconfiguration metric", and extends "DeviceService orchestrator lifecycle".

## Risks / Trade-offs

### Clients that load before subscribing

**Risk:** A client that reads its view and only then connects to the change signals misses a commit that happens in between, and keeps the old model until it next reads the device. The downstream service that motivated this change does this at startup.

**Mitigation:** The list getters' docblocks and the guide tell clients to connect first. Nothing on Barton's side can reach a client that is not listening; delaying readiness (D1) would help such clients only if they wait for readiness.

### The old model is visible until the commit

**Risk:** Reads during a long reconfiguration (an unreachable Matter device, a sleepy Zigbee device waiting up to 30 minutes for a check-in) return the old model for that long.

**Mitigation:** Inherent (D1). The change events and the completion event correct clients when the commit happens.

### Replay covers only `updateResource()`

**Risk:** A driver that changes a device during a reconfiguration through another path (endpoint updates, direct resource saves, metadata on an endpoint only the new model has) loses that change.

**Mitigation:** Driver reports and client resource writes go through `updateResource()`. Other paths are a follow-up.

### Reconfiguration can reset live values

**Risk:** A driver that cannot read the device while rebuilding it uses defaults, which replace live values (for example a faulted state) until the device reports again. This predates the change; it is now visible as `resource-updated`.

**Mitigation:** Out of scope; tracked as a follow-up.

### Event bursts

**Risk:** Rebuilding a large device sends one `resource-updated` per changed resource.

**Mitigation:** Only resources that emit events, whose values `updateResource()` stores, and whose value actually changed are reported, each with at most `RECONFIGURATION_EVENT_RESEND_LIMIT` re-sends; a resource a client silences after its read is re-sent only for its mode. Reconfigurations are infrequent.

### Longer database lock hold

**Risk:** The commit holds the database mutex across the merge, a clone and a file write.

**Mitigation:** An add already saves under the same lock; the extra work is in memory and proportional to one device.

### Synchronization is not coordinated

**Risk:** A startup pass's synchronization can still run while its device is being removed, or while another reconfiguration of it is pending or running, as on the base code.

**Mitigation:** The startup failure fallback runs while still pending, so a removal waits for it. A coordinated version was tried and dropped (D6); a per-device lifecycle record is the follow-up.

### A removal or stop made underneath a driver call

**Risk:** A client handler of an event a driver sends during `configureDevice()` or the fallback's `synchronizeDevice()` runs on the reconfiguration's thread. A removal or stop made there goes ahead without waiting (it cannot), and the driver carries on against a removed device or stopped service when the handler returns, as on the base code.

**Mitigation:** The task re-checks before its commit and the replace refuses a missing record, so the device is not saved back; the change events after the commit stop once the device is gone or shutdown has begun. The guide tells clients to remove devices and stop the client from their own thread rather than directly from a signal handler. Making driver calls cancellable, or keeping services alive until the task's thread exits, is a follow-up.

### A removal's terminate request can outlive a failed removal

**Risk:** Only a sleepy device's check-in wait honors the terminate request; if the removal then fails, the request can still stop that reconfiguration, which is not requested again, unless a later check-in signal replaced it first (as on the base code).

**Mitigation:** Documented on `b_core_client_remove_device()`; follow-up.

### Integration test depends on a private symbol

**Risk:** `testing/test/reconfiguration_test.py` calls the exported `deviceServiceReconfigureDevice()` through `ctypes`, which is not a supported client interface.

**Mitigation:** The in-tree Matter and Zigbee drivers call it after firmware upgrades, so it stays exported; the test uses it only to drive Barton's own state.
