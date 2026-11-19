## 1. Atomic commit, replay and change events

- [x] 1.1 Add `jsonDatabaseReplaceDevice()` to `core/src/database/jsonDatabase.{h,c}` (design.md D2): under the database mutex, look up the stored record (fail if none), run the caller's merge callback (fail if it declines), save the replacement under the same key (fail, keeping the stored record, if the save fails), then swap the cache entry and its URI entries; on success optionally return a copy of the replaced record. If loading the replacement into the cache fails after the save, restore the old record in the cache and on disk.
- [x] 1.2 Record resource updates made while a reconfiguration task runs (design.md D3): `RecordedResourceUpdate` and per-context `recordedUpdates` guarded by `recordedUpdatesMtx`; `RecordResourceUpdateDuringReconfiguration()` at the start of `updateResource()` records only while the device's task is running, excluding `dateLastContacted`; `RunReconfiguration()` clears the list just before taking its snapshot.
- [x] 1.3 Replace `yoinkCustomizedDeviceData()` with `MergeLiveDeviceDataForReconfiguration()`, run under the database lock: carry device and endpoint metadata, date added and endpoint labels over from the stored record; decline if a stored endpoint is missing from the rebuilt device; then replay the recorded updates onto resources the rebuilt device has.
- [x] 1.4 Replace the delete-then-add swap in `RunReconfiguration()` with `CommitReconfiguredDevice()`: set URIs, apply the timezone resource as `finalizeNewDevice()` does, call `jsonDatabaseReplaceDevice()`, print the finalized device, then send the change events. A failed commit leaves the stored record and reports the reconfiguration as failed.
- [x] 1.5 Send `resource-updated` after the commit (design.md D4) for resources that emit events and whose value is new or changed, on the device and on endpoints present in both records. No endpoint events are sent.
- [x] 1.6 Treat a driver's `fetchInitialResourceValues` as optional during reconfiguration, as during pairing (the Matter drivers don't provide it; the unconditional call crashed every Matter reconfiguration).

## 2. Startup readiness and the completion event

- [x] 2.1 In `subsystemManagerReadyForDevicesCallback()`/`startDeviceInitialization()`, flag devices needing reconfiguration as pending (synchronously scheduling their reconfiguration, decided with the internal `DeviceNeedsReconfiguring(const icDevice *)` on the already-loaded device) before publishing readiness. Split readiness into `subsystemsReadyForDevices` (internal) and `deviceOperationsReady` (returned by `deviceServiceIsReadyForDeviceOperation()`), set after the pass and before driver notification and the ready event. Rename `deviceInitializationTask()` to `DeviceSynchronizationTask()`. If shutdown begins during the pass, scheduling stops and readiness is not published; a ready callback arriving after shutdown began is ignored. A failed startup reconfiguration falls back to `DeviceSynchronizationTask()` on the reconfiguration's own thread while the device is still pending, skipping drivers without `synchronizeDevice()`.
- [x] 2.2 In a repeated startup pass, skip a device already pending and re-check the others against their current record before scheduling.
- [x] 2.3 Emit `device-configuration-completed`/`-failed` (session discovery type `NONE`) from `FinishReconfiguration()` after the device stops being pending (the context moves to a list of finishing reconfigurations, which it leaves after the event), so removal and shutdown wait for the event; skip it once shutdown has begun or when the device has no stored record (`sendDeviceReconfigurationFinishedEvent()`). The three existing configuration-event senders share one property-setting helper.
- [x] 2.4 Make shutdown wait (up to 120 s) for a startup pass in progress; claim shutdown once; return false from start if a ready-event handler stopped the service during it; publish the event-loop run before its thread starts.

## 3. Lifecycle fixes the commit and events rely on (design.md D8)

- [x] 3.1 Clear the pending entry on every exit path: scheduling failure, refused insert, and cancellation; count a cancel only if `cancelDelayTask()` returned the task's reference (`CancelReconfigurationTask()`), otherwise tell the task to terminate and, on removal, wait for it. Clear the task handle under `ctx->mtx` whenever the task stops owning it.
- [x] 3.2 Fix the zero-delay use-after-free: hold a scheduler reference and `ctx->mtx` from before the device becomes pending until the task handle is stored.
- [x] 3.3 Remove a pending entry only if it is still the given context; refuse inserts once shutdown starts; snapshot contexts in `cancelPendingReconfigurationTasks()` under the control lock and cancel after releasing it; refuse requests for devices being removed (requested again if the removal fails, unless a reconfiguration of the device is still running), for devices without a stored record, and without a UUID.
- [x] 3.4 Create the reconfiguration condition variables with `initTimedWaitCond()` so timed waits block; check the context is still pending before each removal wait; bound the shutdown wait by a 120 s deadline.
- [x] 3.5 Don't let removal or shutdown wait on a reconfiguration running on their own thread; the task withdraws without an event if the device is gone or shutdown has begun, and checks the same just before its commit. A removal made once shutdown has begun returns false without removing the device.
- [x] 3.6 Fix the lost quit in `stopMainLoop()`; guard the synchronization thread pool pointer with a mutex.
- [x] 3.7 Report the number of pending reconfigurations as a `device.reconfiguration.pending` gauge.

## 4. Public API documentation (design.md D5)

- [x] 4.1 `api/c/public/barton-core-client.h`: list getters say their results are copies and to connect to `resource-updated` and `device-configuration-completed` before calling if they are kept; single-item getters say their result is a copy; `resource-updated` says it is also sent on reconfiguration; the configuration events say when they are sent for existing devices and that the device may have changed; `b_core_client_start`, `_stop` and `_remove_device` describe the waits and stop-during-start behavior.
- [x] 4.2 `api/c/public/events/barton-core-status-event.h`: document `B_CORE_STATUS_CHANGED_REASON_READY_FOR_DEVICE_OPERATION`.
- [x] 4.3 `docs/USING_BARTON_GUIDE.md`: section "Service Readiness and Device Reconfiguration".

## 5. Unit tests

- [x] 5.1 `core/test/src/deviceServiceReconfigurationTest.c`: wrap `jsonDatabaseReplaceDevice` (save counter, save failure, a record deleted just before the commit), and `sendResourceUpdatedEvent`; let the fake driver give the rebuilt device's endpoint a label resource. Cover: a failed save keeping the stored record and sending a failed event; an update made while the task runs to a resource only the new model has being replayed and reported; an update made while only scheduled not being replayed; metadata written while the task runs surviving; a record deleted before the commit not being restored; a driver without `fetchInitialResourceValues`; a reader never finding the device missing during 200 replacements.
- [x] 5.2 The same suite covers the lifecycle paths of sections 2 and 3 (readiness ordering and withdrawal, completion before `device-removed`, removals and stops from a reconfiguration's own handlers, requests during removals and finishing events, scheduling and cancel outcomes, repeated passes, the gauge, the zero-delay use-after-free).
- [x] 5.3 `api/c/test/barton-core-client-test.c`: `test_sendDeviceReconfigurationFinishedEvent` covers both outcomes, the `NONE` session type, and that nothing is emitted without a device class or UUID.

## 6. Integration tests

- [x] 6.1 `testing/test/reconfiguration_test.py`: with a reconfiguration of a commissioned matter.js device pending (requested through the exported `deviceServiceReconfigureDevice()` with a long delay), single-device, URI and list reads still return the device.
- [x] 6.2 Removing a device whose reconfiguration has not started cancels it promptly and leaves it not pending.
- [x] 6.3 During a real reconfiguration of the Matter device (no delay), repeated single-device and list lookups never miss it, and `device-configuration-completed` arrives.

## 7. Validation

- [x] 7.1 `clang-format` the changed C files and run `openspec validate --specs --strict`.
- [x] 7.2 Build (`--target install`) and run the unit and integration test suites under ASan.
