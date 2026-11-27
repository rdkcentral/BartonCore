## Why

When the device service rebuilds an existing device in the background (reconfiguration after a firmware or driver update, or a device class or endpoint profile version change), public reads of that device can return data that is missing or about to change, and nothing tells the client to read it again:

- The rebuilt device replaces the stored one in two steps: the old record is deleted, then the new one is added. A read in between finds no device: a single-device lookup returns "not found", a metadata read returns nothing, a list omits the device, and a metadata write fails.
- The reconfiguration builds the new record from a snapshot taken when it starts. Metadata written, and resource values updated, after the snapshot are lost: applied to a record that is about to be replaced, or dropped because the resource exists only in the new model.
- The rebuilt device is saved without events, so a client that read the old model has no signal to re-read it.
- At startup, readiness (`READY_FOR_DEVICE_OPERATION`) is published before devices needing reconfiguration are even flagged.

This was confirmed in the integration tests of a downstream client. A service that loads its view of all devices at startup overlapped the startup reconfiguration on every boot observed (21 of 21). It built that view from the old model, and on some boots it read in the delete-to-add gap: an empty metadata read left a security zone without its cloud identifier, so its alarm reported the wrong device (a CI failure, reproduced deterministically by forcing that read into the gap), and a failed metadata read dropped a zone for the whole boot. A first version of this change refused reads of a device while it was reconfiguring; with that client minimally adapted to the new signatures, every boot dropped all of the device's zones, because the client treats a failed read as "absent" and does not retry. This change therefore keeps reads working and fixes the replacement itself.

## What Changes

- Replace a reconfigured device's record in one step under the device database lock (`jsonDatabaseReplaceDevice()`): the new record is saved over the old one, a failed save keeps the old record, and a record deleted in the meantime is not restored. Readers see the old record or the new one, never neither.
- Carry custom data (metadata, date added, endpoint labels) over from the record as stored at commit time rather than from the snapshot, and replay resource updates made while the reconfiguration task ran onto the new record (the latest value of each, for up to 1024 different resources).
- Save only a resource's value when it is reported, and only its mode when it is changed (`jsonDatabaseSaveResourceValue()`, `jsonDatabaseSaveResourceMode()`), so an update that read the resource before the commit can't write the old model's mode, or an old value, over the new record; a mode change of a resource that is no longer stored fails.
- After the replacement, report changed values with the existing `resource-updated` event, for resources on the device and its existing endpoints, each sent from a fresh read of the stored resource and re-sent, up to a limit, while the stored value or mode differs (for a resource a client silences after its read, only while its mode differs).
- Announce when a reconfiguration finishes (`device-configuration-completed`/`-failed`, session discovery type `NONE`), after the change events.
- At startup, flag devices needing reconfiguration as pending before publishing readiness, and do not publish readiness once shutdown has begun.
- Make the pending state trustworthy: clear it on every exit path (scheduling failure, cancel), count a cancel only if it took effect, and fix a task-handle use-after-free when a zero-delay task finishes before scheduling returns. Report the number of pending reconfigurations as a `device.reconfiguration.pending` gauge.
- Make the reconfiguration timed waits actually block (they used the wrong clock and returned at once), so removal and shutdown really wait for a running reconfiguration.
- Fix pre-existing defects found along the way: a lost event-loop quit that could hang stop; shutdown claimed once; start returning false if a handler on the calling thread stops the client during start; shutdown waiting for a startup pass in progress; removal and stop made from a handler on a reconfiguration's own thread not waiting for themselves; removal refused once shutdown has begun; and a crash reconfiguring any device whose driver does not provide `fetchInitialResourceValues` (all Matter drivers), which is optional during pairing.
- Document on the public API that returned objects are copies, that clients keeping a view should connect to the change signals before reading, and that the change signals also fire on reconfiguration.
- Correct the "Resource operations" requirement, which said `read_resource` reads from the device: it returns the stored value unless the resource is never-cache, as the code already did.

## Capabilities

### New Capabilities
<!-- None. This change modifies existing API and core-service behavior. -->

### Modified Capabilities
- `public-api`: Reads during a reconfiguration return the pre-reconfiguration model and never miss the device; writes during it are kept; reconfiguration changes are reported with the existing events and a completion event. No signature changes.
- `core-services`: Atomic reconfiguration commit with live carry-over and update replay; readiness published only after devices requiring startup reconfiguration are flagged; the pending-reconfiguration state is cleared on every exit path.

## Impact

- **Affected layers**: Core service (`core/src/deviceService.c`: reconfiguration commit, update recording, readiness, scheduling and lifecycle; `core/src/database/jsonDatabase.c`: `jsonDatabaseReplaceDevice()`, `jsonDatabaseSaveResourceValue()`, `jsonDatabaseSaveResourceMode()`; `core/src/event/deviceEventProducer.c`: the completion event; `core/src/device/icDeviceMetadata.c`: `metadataClone()` aborts if memory runs out). Public API documentation only (`api/c/public/barton-core-client.h`, `api/c/public/events/barton-core-status-event.h`, `api/c/public/device-driver/device-driver.h`, the deprecated `api/c/public/private/deviceServicePrivate.h`, and the private `api/c/public/private/device/icDeviceMetadata.h`). Reference application (`reference/src/coreCategory.c`): two crashes on an unknown device ID, found while testing.
- **Affected APIs**: No signature changes. Clients see new events on reconfiguration (`resource-updated`, and `device-configuration-completed`/`-failed` with discovery type `NONE`). `deviceServiceIsReadyForDeviceOperation()` and the status's `isReadyForDeviceOperation` turn true slightly later (after the startup flagging pass). `b_core_change_resource_mode()` returns `FALSE`, and sends no event, if the resource is no longer stored when its mode is saved.
- **Consumers**: Most clients need no code changes; a handler of the configuration events that assumes a pairing or recovery session should check the session discovery type. To benefit fully, a client that keeps a view of devices should connect to the change signals before reading, and re-read a device on its configuration event.
- **CMake flags**: No new flags. Behavior is protocol-agnostic and applies regardless of `BCORE_ZIGBEE`, `BCORE_MATTER`, or `BCORE_THREAD`.
- **Versioning**: No breaking change.

## Non-goals

- Refusing or blocking reads while a device is reconfiguring (see design.md D1).
- Delaying readiness until startup reconfigurations finish (see design.md D1).
- Reaching clients that load their view before connecting to the change signals: no event can reach a client that is not yet listening.
- Changing reconfiguration triggers or how drivers rebuild a device, including drivers that reset live resource values to defaults when they cannot read the device during a reconfiguration.
- Replaying changes made through paths other than `updateResource()` (for example direct endpoint updates).
- Coordinating synchronization with removal and reconfiguration (tried and dropped; see design.md D6).
- Adding or removing endpoints through reconfiguration, and reporting such changes with `endpoint-added`/`endpoint-removed` (see design.md D4).
- A query or flag telling clients a device is being reconfigured (see design.md D5).
