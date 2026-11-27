## ADDED Requirements

### Requirement: Reads and writes during device reconfiguration
While a device is being reconfigured (rebuilt with a new model after a firmware or driver update, or a device class or endpoint profile version change), every public read SHALL return the device as stored before the reconfiguration, without an error caused by the reconfiguration, and no read or list SHALL omit the device while its stored record is replaced. Metadata written while the reconfiguration runs (other than the device's reconfiguration-required flag, which a successful reconfiguration clears), and resource values updated while it runs through the device service's resource-update path (driver reports, and `b_core_client_write_resource()`, which reaches the device service through the driver's report), SHALL be kept in the rebuilt record, for up to 1024 different resources per reconfiguration (a device reporting more stops further resources being kept, though those already kept stay current). A change saved another way (for example a driver updating an endpoint directly) is not kept, and can be reverted until the device reports it again. Objects returned by read functions are copies taken at the time of the call and are not updated afterwards.

#### Scenario: Read while reconfiguring
- **WHEN** any single-device read (`get_device_by_id()`, `get_device_by_uri()`, `get_endpoint_by_id()`, `get_endpoint_by_uri()`, `get_resource_by_uri()`, `read_resource()`, `read_metadata()`) or list function is called for a device with a pending or running reconfiguration
- **THEN** it SHALL behave as it would for that device's stored record, returning the pre-reconfiguration model

#### Scenario: Read as the record is replaced
- **WHEN** a read or list function runs while a reconfiguration replaces the device's stored record
- **THEN** it SHALL return either the old or the new record, and SHALL NOT report the device as missing

#### Scenario: Write while reconfiguring
- **WHEN** `b_core_client_write_metadata()` is called, or a resource value is updated through the resource-update path, for a device whose reconfiguration is running
- **THEN** the write SHALL succeed as usual and its value SHALL be present in the device's record after the reconfiguration completes: for metadata, unless it is the device's reconfiguration-required flag, which a successful reconfiguration clears; for a resource value, if the rebuilt device still has that resource and caches its value, and the resource is one of the first 1024 different resources updated during the reconfiguration

### Requirement: Reconfiguration completion notification
When a reconfiguration of an existing device finishes, the service SHALL emit `device-configuration-completed` (on success) or `device-configuration-failed` (on failure) with the device's UUID and device class and a session discovery type of `B_CORE_DISCOVERY_TYPE_NONE`, so that clients holding data about the device know to re-query it. The event SHALL be emitted only after the device is no longer reported as reconfiguring, and SHALL NOT be emitted for a reconfiguration that finishes after the service has begun shutting down (except one whose sending had already been decided when shutdown began, which shutdown then waits for, for up to 120 seconds), or for a device that no longer has a stored record. A failure to save the rebuilt device SHALL be reported as failure, and the device's stored record SHALL be kept. If the device is removed while its reconfiguration is running or finishing, the event SHALL be emitted before `device-removed`, provided the reconfiguration finishes within the removal's 60-second wait and the removal is not made from that event's own handler. No event SHALL be emitted, and the completion callback SHALL NOT be called, for a reconfiguration cancelled before it started. A reconfiguration that finds, when it starts, that the device's record is gone or the service has begun stopping (for example because a handler of its own `metadata-updated` event removed the device or stopped the client) SHALL NOT rebuild the device; its completion callback receives failure, and no event is emitted. A reconfiguration SHALL NOT replace the record of a device whose record is gone, nor replace a record once the service has begun stopping; if it finds either just before the replacement, its completion callback likewise receives failure, and no event is sent. `remove_device()` called once the service has begun stopping SHALL return `FALSE` without removing the device. For a reconfiguration started during startup, the event MAY be emitted before `READY_FOR_DEVICE_OPERATION`.

#### Scenario: Reconfiguration succeeds
- **WHEN** a reconfiguration of an existing device finishes successfully
- **THEN** the service SHALL emit `device-configuration-completed` with session discovery type `B_CORE_DISCOVERY_TYPE_NONE`

#### Scenario: Reconfiguration fails
- **WHEN** a reconfiguration of an existing device fails and the device still has a stored record
- **THEN** the service SHALL emit `device-configuration-failed` with session discovery type `B_CORE_DISCOVERY_TYPE_NONE`, and the device SHALL no longer be reported as reconfiguring

#### Scenario: Device record gone when the reconfiguration finishes
- **WHEN** a reconfiguration finishes and the device no longer has a stored record
- **THEN** the service SHALL NOT emit a configuration event for it

#### Scenario: Device removed while its reconfiguration finishes
- **WHEN** a device is removed while its reconfiguration's completion event is being sent
- **THEN** the removal SHALL wait (for up to 60 seconds) until that event has been sent before removing the device and emitting `device-removed`, unless the removal is made from that event's own handler

### Requirement: Reconfiguration change notification
When a reconfiguration replaces a device's record, the service SHALL report changed resource values with `resource-updated`, after the replacement and before the reconfiguration's completion event, for each resource (that emits events and is cached) on the device, or on an endpoint present in both records, whose value is new or changed. If a newer value of such a resource is stored by the time its event has been sent (reported after the replacement), the service SHALL send that value as well, up to a bounded number of re-sends. Each of these events SHALL be sent from a fresh read of the stored resource and followed by another read. The first SHALL be sent only if the resource still emits events and is cached. While it emits events, the resource SHALL be sent again whenever its value or mode differs from what was sent, so that the last of these events matches the stored resource as of that last read. A resource that a client stops emitting events after its first event SHALL be sent again only while its mode differs from the last event's, so that its last event carries its stored mode; each such event, like the mode change's own event, carries the value stored when it was read, and a change of its value alone SHALL NOT cause another event, as for any resource that doesn't emit events. A value or mode that changes again before each re-send MAY leave the last of these events older than the stored resource; the completion event, which follows them, is the cue for a client to re-read the device's current values. An event for a concurrent report of the same resource, sent on another thread, MAY arrive after these events, and after the completion event. Once the device has been removed, or the service has begun stopping, no further `resource-updated` SHALL be sent for the reconfiguration, except one whose check had already passed when a stop began on another thread (the stop waits for it, for up to 120 seconds); and one such event MAY follow `device-removed` if a removal on another thread stopped waiting for the reconfiguration. A reconfiguration SHALL NOT send `device-added`, `device-removed`, `endpoint-added` or `endpoint-removed`; clients learn of any other change, such as an endpoint the reconfiguration added, from the completion event. The service SHALL then send `device-configuration-completed`, or `device-configuration-failed` if the reconfiguration failed, with session discovery type `B_CORE_DISCOVERY_TYPE_NONE`.

#### Scenario: Reconfiguration adds a resource
- **WHEN** a reconfiguration gives an existing endpoint a resource it did not have
- **THEN** the service SHALL emit `resource-updated` for that resource with its value, then `device-configuration-completed`

#### Scenario: Reconfiguration adds an endpoint
- **WHEN** a reconfiguration gives the device an endpoint it did not have
- **THEN** the service SHALL NOT emit `endpoint-added` for it, and SHALL emit `device-configuration-completed`

#### Scenario: Value reported just after the replacement
- **WHEN** a driver reports a new value for a resource just after the replacement, and its `resource-updated` is sent before the reconfiguration's own event for that resource
- **THEN** the last `resource-updated` the reconfiguration emits for that resource SHALL carry the reported value

#### Scenario: Resource silenced after its event was read
- **WHEN** a client stops a changed resource emitting events after the reconfiguration has read it for its event
- **THEN** the last `resource-updated` the reconfiguration emits for that resource SHALL carry the mode stored as of its last read of the resource, with the value stored when that event was read, and a value reported for it after the read that last event was sent from, with no change of mode, SHALL NOT cause another event

#### Scenario: Events turned back on while being reported
- **WHEN** a client stops a changed resource emitting events after the reconfiguration has read it for its event, then turns its events back on before the reconfiguration has sent the stored resource
- **THEN** the last `resource-updated` the reconfiguration emits for that resource SHALL carry the value and mode stored as of its last read of the resource

#### Scenario: Silenced resource's mode changed again while being reported
- **WHEN** a client stops a changed resource emitting events after the reconfiguration has read it for its event, then changes its mode again, still without events, before the reconfiguration has sent the stored resource
- **THEN** the last `resource-updated` the reconfiguration emits for that resource SHALL carry the mode stored as of its last read of the resource, with the value stored when that event was read

#### Scenario: Resource silenced before its event
- **WHEN** a handler of one of the reconfiguration's change events stops another changed resource emitting events before that resource's event is sent
- **THEN** the service SHALL NOT emit the reconfiguration's `resource-updated` for that resource

#### Scenario: Device removed from a change event handler
- **WHEN** a handler of a reconfiguration's `resource-updated` removes the device or stops the client
- **THEN** the service SHALL send no further `resource-updated` for that reconfiguration, nor its completion event

#### Scenario: Value that keeps changing
- **WHEN** a resource's value changes again before each of the reconfiguration's re-sends of it
- **THEN** the service SHALL stop re-sending it after a bounded number of re-sends, and SHALL emit the completion event

## MODIFIED Requirements

### Requirement: Resource operations
The system SHALL support reading, writing, and executing resources by URI. `b_core_client_read_resource()` SHALL return the resource's stored value, except that a readable resource whose caching policy is never-cache SHALL be read from the device through its driver. `b_core_client_write_resource()` SHALL send a write command to the device. `b_core_client_execute_resource()` SHALL invoke an executable resource.

#### Scenario: Read resource
- **WHEN** `b_core_client_read_resource()` is called with a valid resource URI
- **THEN** the service SHALL return the resource's value as a string (read from the device through its driver if the resource is never-cache), or set a `BCoreReadResourceError` if the resource is not readable

#### Scenario: Write resource
- **WHEN** `b_core_client_write_resource()` is called with a valid URI and string value
- **THEN** the service SHALL send the value to the device driver, which translates it to the appropriate protocol command

#### Scenario: Execute resource
- **WHEN** `b_core_client_execute_resource()` is called with a valid URI
- **THEN** the service SHALL invoke the executable resource on the device and optionally return a response string

#### Scenario: Query resources by URI pattern
- **WHEN** `b_core_client_query_resources_by_uri()` is called with a URI pattern
- **THEN** the service SHALL return a `GList*` of all `BCoreResource` objects matching the pattern
