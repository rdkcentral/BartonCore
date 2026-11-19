# Design: Guard stale reads during device reconfiguration

Make public reads of a device that is being reconfigured safe without changing the public API: the stored record is replaced in one step, writes made during the reconfiguration are kept, and clients are told what changed. Also order startup readiness after reconfiguration flagging and fix the reconfiguration lifecycle defects this work depends on.

## Context

Reconfiguration (`reconfigureDeviceTask()` in `core/src/deviceService.c`) rebuilds an existing device on its own delayed-task thread when its device class version or an endpoint profile version changed, when its `reconfigurationRequired` metadata is set, or when a driver requests it after a firmware upgrade. It takes a snapshot of the stored device, builds a new `icDevice` through the driver (`configureDevice()`, `fetchInitialResourceValues()`, `registerResources()`), copies custom data from the snapshot into the new device (`yoinkCustomizedDeviceData()`), then deletes the stored record (`jsonDatabaseRemoveDeviceById()`) and adds the new one (`finalizeNewDevice()` → `jsonDatabaseAddDevice()`) with events disabled.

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
- Metadata written, and resource values updated, while a reconfiguration runs survive it.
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

**Decision:** Add `jsonDatabaseReplaceDevice()`. Under the database mutex it looks up the stored record, lets the caller merge live data into the replacement (D3), saves the replacement under the same storage key, and only then swaps the cache entry (removing the old URI entries and adding the new ones). Every database read takes the same mutex, so a reader sees either the old record or the new one. If the device has no stored record, the merge declines, or the save fails, the stored record is left unchanged and the call returns `false`. A record deleted after the reconfiguration's last check is therefore not restored, which also closes the window the base code had between that check and the swap.

```c
// core/src/database/jsonDatabase.h
/**
 * Called by jsonDatabaseReplaceDevice() with the database lock held, to merge data from the record currently stored
 * (liveDevice) into its replacement (newDevice) before the replacement is saved. It must not call back into the
 * database. Return false to abandon the replacement and keep the stored record.
 */
typedef bool (*jsonDatabaseReplaceMergeFunc)(const icDevice *liveDevice, icDevice *newDevice, void *context);

/**
 * Atomically replace a device's stored record with a new one. Readers see either the old record or the new one,
 * never neither. The new record is saved over the old one; if saving fails, the old record is kept.
 *
 * @param device the fully populated replacement, with URIs set. Caller still owns it. If merge is not NULL it is
 * modified by the merge, so on return it matches what was stored.
 * @param merge optional callback that merges live data into the replacement (see jsonDatabaseReplaceMergeFunc)
 * @param mergeContext passed to merge
 * @param previous optional; on success, receives a copy of the record that was replaced (caller destroys it)
 *
 * @return true on success; false if the device is not stored, the merge declined, or the replacement could not be
 * saved. On false the stored record is unchanged.
 */
bool jsonDatabaseReplaceDevice(icDevice *device,
                               jsonDatabaseReplaceMergeFunc merge,
                               void *mergeContext,
                               icDevice **previous);
```

```c
// core/src/database/jsonDatabase.c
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
    else if (saveDevice(device) == false)
    {
        icLogError(
            LOG_TAG, "%s: failed to save replacement for device %s; keeping the stored record", __func__, device->uuid);
    }
    else
    {
        // The new record is on disk. Swap the cache entry; the lock keeps readers from seeing neither.
        icDevice *oldDevice = deviceClone(liveEntry->device);
        hashMapDelete(devices, device->uuid, strlen(device->uuid) + 1, freeDevicesItem);

        if (loadDeviceIntoCache(deviceClone(device)))
        {
            retval = true;
        }
        else
        {
            icLogError(LOG_TAG,
                       "%s: failed to cache replacement for device %s; restoring the old record",
                       __func__,
                       device->uuid);
            if (loadDeviceIntoCache(deviceClone(oldDevice)) == false || saveDevice(oldDevice) == false)
            {
                icLogError(LOG_TAG, "%s: failed to restore the old record for device %s", __func__, device->uuid);
            }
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

**Alternative considered:** Keep delete-then-add but hold a new lock across both from `deviceService.c`. Rejected: every reader would need the new lock, and a failed add would still lose the device. Saving first and swapping the cache second, both under the existing database lock, needs no new lock and keeps the old record on failure.

**Rationale:** `storageSave()` already replaces a file atomically (temporary file and rename, with a `.bak`), so saving under the existing key never leaves the device without a file on disk either; the previous design's exposure to a crash between delete and add is gone.

**Trade-offs:** The database lock is held a little longer than for an add (the merge, a clone of the stored device and a file write). The rare failure to load the new record into the cache after a successful save restores the old record in the cache and on disk.

---

### D3: Carry custom data over from the live record and replay updates made while the task ran

**Decision:** The merge callback, run under the database lock, carries device and endpoint metadata, the date added and endpoint labels over from the record as stored at commit time (instead of the snapshot), and then applies the resource updates recorded while the reconfiguration task ran. Updates are recorded in `updateResource()`, only while the task is running (not during a scheduled delay, which keeps the list bounded by the reconfiguration itself), excluding the high-frequency `dateLastContacted`; the task clears the list when it takes its snapshot, because earlier updates are in the snapshot already and replaying them could overwrite fresher values the driver read. A replayed update to a resource the new model does not have is dropped, as it would be after the swap. If a stored endpoint is missing from the rebuilt device, the merge declines and the stored record is kept (as `yoinkCustomizedDeviceData()` did).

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
//     icLinkedList *recordedUpdates; // RecordedResourceUpdate, in call order

static void RecordResourceUpdateDuringReconfiguration(const char *deviceUuid,
                                                      const char *endpointId,
                                                      const char *resourceId,
                                                      const char *newValue)
{
    if (deviceUuid == NULL || resourceId == NULL || strcmp(COMMON_DEVICE_RESOURCE_DATE_LAST_CONTACTED, resourceId) == 0)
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

    RecordedResourceUpdate *update = calloc(1, sizeof(RecordedResourceUpdate));
    update->endpointId = strdupOpt(endpointId);
    update->resourceId = strdup(resourceId);
    update->value = strdupOpt(newValue);
    update->timeMillis = getCurrentUnixTimeMillis();

    pthread_mutex_lock(&ctx->recordedUpdatesMtx);
    linkedListAppend(ctx->recordedUpdates, update);
    pthread_mutex_unlock(&ctx->recordedUpdatesMtx);
}

static bool MergeLiveDeviceDataForReconfiguration(const icDevice *liveDevice, icDevice *newDevice, void *context)
{
    ReconfigureDeviceContext *ctx = context;

    linkedListDestroy(newDevice->metadata, (linkedListItemFreeFunc) metadataDestroy);
    newDevice->metadata = CloneMetadataList(liveDevice->metadata);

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
        newEndpoint->metadata = CloneMetadataList(liveEndpoint->metadata);

        icDeviceResource *liveLabel = FindResourceInList(liveEndpoint->resources, COMMON_ENDPOINT_RESOURCE_LABEL);
        icDeviceResource *newLabel = FindResourceInList(newEndpoint->resources, COMMON_ENDPOINT_RESOURCE_LABEL);
        if (liveLabel != NULL && newLabel != NULL)
        {
            SetResourceValue(newLabel, liveLabel->value, liveLabel->dateOfLastSyncMillis);
        }
    }

    pthread_mutex_lock(&ctx->recordedUpdatesMtx);
    sbIcLinkedListIterator *updateIt = linkedListIteratorCreate(ctx->recordedUpdates);
    while (linkedListIteratorHasNext(updateIt) == true)
    {
        RecordedResourceUpdate *update = linkedListIteratorGetNext(updateIt);
        icLinkedList *resources = newDevice->resources;
        if (update->endpointId != NULL)
        {
            icDeviceEndpoint *endpoint = FindEndpointInDevice(newDevice, update->endpointId);
            resources = endpoint != NULL ? endpoint->resources : NULL;
        }

        // Updates of resources the rebuilt device doesn't have are dropped, as they would be after the swap.
        icDeviceResource *resource = resources != NULL ? FindResourceInList(resources, update->resourceId) : NULL;
        if (resource != NULL)
        {
            icLogDebug(LOG_TAG,
                       "%s: replaying update made during reconfiguration: device=%s endpoint=%s resource=%s",
                       __func__,
                       newDevice->uuid,
                       stringCoalesce(update->endpointId),
                       update->resourceId);
            SetResourceValue(resource, update->value, update->timeMillis);
        }
    }
    pthread_mutex_unlock(&ctx->recordedUpdatesMtx);

    return true;
}
```

In `RunReconfiguration()`, before the snapshot:

```c
// core/src/deviceService.c
    // Updates made before the snapshot below are already in it; only replay ones made after it.
    pthread_mutex_lock(&ctx->recordedUpdatesMtx);
    linkedListClear(ctx->recordedUpdates, DestroyRecordedResourceUpdate);
    pthread_mutex_unlock(&ctx->recordedUpdatesMtx);
```

**Alternative considered:** Compare the live record with the snapshot at commit time and copy the values that changed. Rejected: it cannot recover an update to a resource that exists only in the new model, which the live record never had (the downstream label case).

**Rationale:** Copying from the live record under the same lock as the swap leaves no window in which a metadata write can be lost. Recording at `updateResource()` covers driver reports and client resource writes, which reach the database through it.

**Trade-offs:** Changes made through other paths (for example `deviceServiceUpdateEndpoint()` or a driver saving a resource directly) are not replayed. Recording takes `reconfigurationControlMutex` briefly on every `updateResource()` call.

---

### D4: Report changed values with `resource-updated`; leave endpoint changes to the completion event

**Decision:** After a successful commit, compare the replaced record with the committed one and send `resource-updated` for each resource that emits events and whose value is new or changed, on the device and on endpoints present in both records. No `device-added`, `device-removed`, `endpoint-added` or `endpoint-removed` is sent. The completion event (D7) follows and is the cue to re-read the device for anything else, such as an endpoint the reconfiguration added. `fetchInitialResourceValues()` becomes optional during reconfiguration, as it already is during pairing: the Matter drivers do not provide it, and calling it unconditionally crashed every Matter reconfiguration (found by the new integration test).

```c
// core/src/deviceService.c
static void SendResourceChangeEvents(icLinkedList *previousResources, icLinkedList *currentResources)
{
    sbIcLinkedListIterator *it = linkedListIteratorCreate(currentResources);
    while (linkedListIteratorHasNext(it) == true)
    {
        icDeviceResource *resource = linkedListIteratorGetNext(it);
        if ((resource->mode & RESOURCE_MODE_EMIT_EVENTS) == 0)
        {
            continue;
        }

        icDeviceResource *previous =
            previousResources != NULL ? FindResourceInList(previousResources, resource->id) : NULL;
        bool changed =
            previous == NULL ? resource->value != NULL : stringCompare(previous->value, resource->value, false) != 0;
        if (changed == true)
        {
            sendResourceUpdatedEvent(resource, NULL);
        }
    }
}
/*
 * Tell clients what a reconfiguration changed, with the event they already handle: resource-updated for each resource
 * (that emits events) whose value is new or changed, on the device and on endpoints present in both records. Endpoints
 * a reconfiguration adds are not reported here; clients learn of them from the completion event.
 */
static void SendReconfigurationChangeEvents(const icDevice *previous, icDevice *current)
{
    SendResourceChangeEvents(previous->resources, current->resources);

    sbIcLinkedListIterator *it = linkedListIteratorCreate(current->endpoints);
    while (linkedListIteratorHasNext(it) == true)
    {
        icDeviceEndpoint *endpoint = linkedListIteratorGetNext(it);
        icDeviceEndpoint *previousEndpoint = FindEndpointInDevice(previous, endpoint->id);
        if (previousEndpoint != NULL)
        {
            SendResourceChangeEvents(previousEndpoint->resources, endpoint->resources);
        }
    }
}
/*
 * Commit a rebuilt device: replace its stored record in one step (see jsonDatabaseReplaceDevice()), merging in live
 * data and the updates recorded during the reconfiguration, then send the change events. The device is never without a
 * record, and on failure (including a record removed meanwhile) the stored record is left as it is.
 */
static bool CommitReconfiguredDevice(ReconfigureDeviceContext *ctx, icDevice *newDevice)
{
    setUris(newDevice);

    // if this device has the timezone resource, set it now (as finalizeNewDevice() does)
    icDeviceResource *tzResource = deviceServiceFindDeviceResourceById(newDevice, COMMON_DEVICE_RESOURCE_TIMEZONE);
    if (tzResource != NULL)
    {
        g_autoptr(BCorePropertyProvider) propertyProvider = deviceServiceConfigurationGetPropertyProvider();
        char *posixTZ = b_core_property_provider_get_property_as_string(propertyProvider, POSIX_TIME_ZONE_PROP, NULL);
        if (posixTZ != NULL)
        {
            deviceServiceWriteResource(tzResource->uri, posixTZ);
            free(posixTZ);
        }
    }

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
- *Also send `endpoint-added` and `endpoint-removed` for endpoints the device gained or lost.* Dropped from this change. A reconfiguration cannot remove an endpoint today (the merge declines, D3, so that event could never be sent), and adding endpoints through reconfiguration is not something clients or the reconfiguration flow are designed around yet. Handling endpoint changes during reconfiguration, including how to report them, is left to a separate change.

**Rationale:** In the downstream tests, the label events produced by this change reached the client's existing resource handler and corrected its zones whenever the client had subscribed before the commit.

**Trade-offs:** A client that loads its view before connecting to these signals misses events sent in between; no event can reach it. The guide and the list getters' docblocks tell clients to connect first. A large device can produce a burst of events. An endpoint added by a reconfiguration is reported only through the completion event. A driver that cannot read the device during a reconfiguration and falls back to defaults (for example a cloud driver without fresh data) now reports that reset through `resource-updated`, which it previously did silently; the reset itself is out of scope.

---

### D5: Public API documentation instead of new API

**Decision:** No public signature changes. Document scoped assumptions on the API: the list getters say their results are copies and that a client keeping them should connect to `resource-updated` and `device-configuration-completed` before calling; the single-item getters say their result is a copy; `resource-updated` says it also fires on reconfiguration; `device-configuration-completed` says the device may have changed; `READY_FOR_DEVICE_OPERATION` says some devices may still be reconfiguring.

**Alternative considered:** A non-breaking `b_core_client_is_reconfiguring(uuid)` query, or an `isReconfiguring` flag on returned devices. Rejected: reads already return a consistent record and clients are told when it changes, so a client would have nothing useful to do with the answer.

**Rationale:** Clients that never read the guide or release notes still see the assumptions where they call the API.

---

### D6: Close the startup window

**Decision:** Readiness is split into two flags under `subsystemsAreReadyMutex`: `subsystemsReadyForDevices` (internal, set first and used by the startup reconfiguration's failure fallback) and `deviceOperationsReady` (what `deviceServiceIsReadyForDeviceOperation()` returns, and therefore the status's `isReadyForDeviceOperation`/`isReadyForPairing` and discovery's driver filtering). `subsystemManagerReadyForDevicesCallback()` runs the startup pass synchronously, marking every device that needs reconfiguring as pending, and only then sets `deviceOperationsReady`, notifies drivers and sends `READY_FOR_DEVICE_OPERATION`, unless shutdown has begun (checked under the mutex; shutdown sets its flag before clearing both readiness flags under the same mutex, so readiness is never re-published after it). `deviceServiceIsReadyForDeviceOperation()` also checks the shutting-down flag, a ready callback arriving after shutdown has begun is ignored, and shutdown waits (up to 120 s) for a startup pass in progress, since the pass now runs on the ready-callback thread rather than the thread pool shutdown already waited for; a pass on shutdown's own thread is not waited for. Shutdown is claimed atomically, so a second stop repeats nothing, and start returns false if a ready-event handler stopped the service during it.

```text
subsystemManagerReadyForDevicesCallback():
    set subsystemsReadyForDevices = true
    startDeviceInitialization()        <-- marks every device needing reconfiguration pending (synchronously)
    if not shutting down (checked under subsystemsAreReadyMutex):
        set deviceOperationsReady = true    <-- readiness becomes observable here, and only here
        notifyDriversForServiceStatusChange()
        sendDeviceServiceStatusEvent(ReadyForDeviceOperation)
```

A failed startup reconfiguration falls back to `DeviceSynchronizationTask()` (renamed from `deviceInitializationTask()`, since it now only synchronizes), run on the reconfiguration's own thread while the device is still pending, as on the base code, so a removal or shutdown waits for it; drivers without `synchronizeDevice()` are skipped (the previous direct call crashed for them). A repeated pass (the subsystem manager can call the ready callback more than once) skips a device already pending and re-checks the others against their current record. `startDeviceInitialization()` decides with an internal `DeviceNeedsReconfiguring(const icDevice *)` on the devices it already loaded.

**Alternatives considered:** A single readiness flag set after the pass, rejected because the fallback needs subsystem readiness during the pass. Holding shutdown until an in-flight readiness notification was delivered, dropped because readiness already reads false once shutdown begins. Coordinating synchronization with removal and reconfiguration (deferring a synchronization during a removal or reconfiguration, removal waiting for a running synchronization, deferring a reconfiguration while one runs, and handing a skipped synchronization on), tried and dropped: each hand-off depended on which party finished first, and each fix for one order broke another.

**Rationale:** Clients that wait for readiness see devices needing reconfiguration as such from the first moment readiness is observable.

**Trade-offs:** Readiness is published slightly later (the version checks, and a metadata read per device whose versions match). Startup synchronization and zero-delay reconfiguration can now call a driver before its `serviceStatusChanged()` sees the ready status; no in-tree driver depends on the old order.

---

### D7: Announce when a reconfiguration finishes

**Decision:** `FinishReconfiguration()` runs the completion callback while the device is still pending, then in one locked step moves the context from the pending map to a list of finishing reconfigurations, sends `device-configuration-completed` (success) or `device-configuration-failed` with session discovery type `B_CORE_DISCOVERY_TYPE_NONE` through `sendDeviceReconfigurationFinishedEvent()`, and leaves the list. Removal and shutdown wait for finishing reconfigurations as well as pending ones, so the event precedes `device-removed` and teardown. No event is sent once shutdown has begun (except one already decided, which shutdown waits for) or when the device has no stored record. A failed commit is reported as failure; because the stored record is kept (D2), the failed event is sent.

For the whole of a device's removal, new reconfigurations of it are refused, kept, and requested again if the removal fails, unless a reconfiguration of the device is still running then. A request for a device with no stored record is refused. Removal and shutdown do not wait for a reconfiguration running on their own thread (a handler of an event it sends, such as `metadata-updated`); the task then withdraws without an event if the device is gone or shutdown has begun, and checks the same just before its commit. A removal made once shutdown has begun returns false without removing the device.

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

`RecordedResourceUpdate` (D3) holds one recorded update: endpoint ID (`NULL` for a device-level resource), resource ID, value and the time it was made. `ReconfigureDeviceContext` gains `recordedUpdatesMtx` and `recordedUpdates`, created with the context in `deviceServiceReconfigureDevice()` and destroyed in `destroyReconfigureDeviceContext()`. `jsonDatabaseReplaceMergeFunc` (D2) is the merge callback type.

## Interfaces

### Public C API (`api/c/public/barton-core-client.h`)

| Function or signal | Change |
| --- | --- |
| `b_core_client_get_devices`, `_get_devices_by_device_class`, `_get_devices_by_subsystem`, `_get_endpoints_by_profile` | Docblock: results are copies; connect to the change signals before calling if you keep them |
| `b_core_client_get_device_by_id`, `_get_device_by_uri`, `_get_endpoint_by_id`, `_get_endpoint_by_uri`, `_get_resource_by_uri` | Docblock: the result is a copy |
| `resource-updated` | Also sent when a reconfiguration adds or changes a resource's value |
| `device-configuration-completed` / `-failed` | Also sent, with session discovery type `NONE`, when an existing device's reconfiguration finishes |
| `b_core_client_start`, `b_core_client_stop`, `b_core_client_remove_device` | Docblocks describe the waits and the stop-during-start behavior (D6, D7) |

### Status event (`api/c/public/events/barton-core-status-event.h`)

`B_CORE_STATUS_CHANGED_REASON_READY_FOR_DEVICE_OPERATION` is documented: paired devices can be read and operated; some may still be reconfiguring, and each reports its configuration event when done.

### Internal

`jsonDatabaseReplaceDevice()` (D2) is new in `core/src/database/jsonDatabase.h`. `sendDeviceReconfigurationFinishedEvent()` is new in `core/src/event/deviceEventProducer.h`.

## Implementation Detail

### Thread safety

- `subsystemsReadyForDevices` and `deviceOperationsReady` are read and written under `subsystemsAreReadyMutex`.
- `pendingReconfiguration` and `finishingReconfigurations` are accessed under `reconfigurationControlMutex`.
- `RecordResourceUpdateDuringReconfiguration()` takes `reconfigurationControlMutex` only to look the context up and take a reference, then appends under `recordedUpdatesMtx`; it never holds both.
- The merge callback runs under the database mutex and takes `recordedUpdatesMtx` inside it. Nothing takes the database mutex while holding `recordedUpdatesMtx`, so the order database → `recordedUpdatesMtx` has no reverse edge. The merge does not call back into the database.
- The scheduler's lock order is `ctx->mtx` → `reconfigurationControlMutex` → leaf locks (gauge, logging), `ctx->mtx` → the delayed-task lock, and `ctx->mtx` → the database lock. `cancelPendingReconfigurationTasks()` no longer nests the other way.
- Change events are sent after the commit, outside the database lock, on the reconfiguration's thread, before the completion event; removal and shutdown wait for that thread as for the reconfiguration.

### GObject / GIR

No new types, functions, signals or properties, and no signature changes. The GIR typelib only picks up the docblock text.

## Migrations

No data migration: records are rewritten in place. No breaking API change, so no major version bump. Rollback is a revert.

Guidance for consumers (also in `docs/USING_BARTON_GUIDE.md`):

- To keep a view of devices, connect to `resource-updated` and the configuration events before reading it.
- Re-read a device on `device-configuration-completed`/`-failed` with session discovery type `NONE` if you keep a copy.
- Readiness does not mean startup reconfigurations are done.
- `b_core_client_stop()` can take up to 120 s longer when a reconfiguration is running; a host that ends the process sooner has it retried at the next start.

## Testing Philosophy

### Commit, replay and change events

`core/test/src/deviceServiceReconfigurationTest.c` starts the real device service with drivers, subsystems and events faked via `--wrap`, keeps devices in the real JSON database in a temporary directory, and captures scheduled reconfigurations so each test decides when they run. A fake driver can give the rebuilt device's endpoint a label resource the stored endpoint lacks. Tests cover: a failed save keeping the stored record and reporting failure with a failed event; an update made during driver configuration to a resource only the new model has being replayed and reported with `resource-updated`; an update made while the reconfiguration is only scheduled not being replayed; metadata written during the reconfiguration surviving it; a record deleted just before the commit not being restored and no event being sent; a driver without `fetchInitialResourceValues` being reconfigured; and a reader thread polling the device while it is replaced 200 times never finding it missing.

### Lifecycle

The same suite covers the D6–D8 paths: devices flagged before readiness is published; readiness withheld or withdrawn once shutdown begins; completion un-pending before the event and the startup failure fallback; scheduling failure; cancellation that does or does not take effect; removal and shutdown blocking until a running reconfiguration finishes, with the completion event before `device-removed`; removals and stops made from a reconfiguration's own handlers; requests made during removals, finishing events and for unknown devices; repeated startup passes; the pending gauge; and the zero-delay use-after-free. Waits are bounded, so a regression fails rather than hangs.

### Public API and events

`api/c/test/barton-core-client-test.c` covers `sendDeviceReconfigurationFinishedEvent()` for both outcomes and the `NONE` session type.

### Integration

`testing/test/reconfiguration_test.py` commissions a matter.js device and calls the exported `deviceServiceReconfigureDevice()` through `ctypes`, because reconfiguration has no public trigger and the client cannot be restarted in-process. It checks that a device with a pending reconfiguration is still served by single-device, URI and list reads; that removing a device cancels a not-yet-started reconfiguration; and that during a real reconfiguration of the Matter device repeated single-device and list lookups never miss it and `device-configuration-completed` arrives.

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

**Mitigation:** Only resources that emit events and whose value actually changed are reported; reconfigurations are infrequent.

### Longer database lock hold

**Risk:** The commit holds the database mutex across the merge, a clone and a file write.

**Mitigation:** An add already saves under the same lock; the extra work is in memory and proportional to one device.

### Synchronization is not coordinated

**Risk:** A startup pass's synchronization can still run while its device is being removed, or while another reconfiguration of it is pending or running, as on the base code.

**Mitigation:** The startup failure fallback runs while still pending, so a removal waits for it. A coordinated version was tried and dropped (D6); a per-device lifecycle record is the follow-up.

### A removal or stop made underneath a driver call

**Risk:** A client handler of an event a driver sends during `configureDevice()` or the fallback's `synchronizeDevice()` runs on the reconfiguration's thread. A removal or stop made there goes ahead without waiting (it cannot), and the driver carries on against a removed device or stopped service when the handler returns, as on the base code.

**Mitigation:** The task re-checks before its commit and the replace refuses a missing record, so the device is not saved back. The guide tells clients not to block in such handlers.

### A removal's terminate request can outlive a failed removal

**Risk:** Only a sleepy device's check-in wait honours the terminate request; if the removal then fails, the request can still stop that reconfiguration, which is not requested again, unless a later check-in signal replaced it first (as on the base code).

**Mitigation:** Documented on `b_core_client_remove_device()`; follow-up.

### Integration test depends on a private symbol

**Risk:** `testing/test/reconfiguration_test.py` calls the exported `deviceServiceReconfigureDevice()` through `ctypes`, which is not a supported client interface.

**Mitigation:** The in-tree Matter and Zigbee drivers call it after firmware upgrades, so it stays exported; the test uses it only to drive Barton's own state.
