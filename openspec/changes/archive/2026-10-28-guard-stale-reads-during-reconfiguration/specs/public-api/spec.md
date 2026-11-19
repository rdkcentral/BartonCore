## ADDED Requirements

### Requirement: Reads and writes during device reconfiguration
While a device is being reconfigured (rebuilt with a new model after a firmware or driver update, or a device class or endpoint profile version change), every public read SHALL return the device as stored before the reconfiguration, without an error caused by the reconfiguration, and no read or list SHALL omit the device while its stored record is replaced. Metadata written, and resource values updated, while the reconfiguration runs SHALL be kept in the rebuilt record. Objects returned by read functions are copies taken at the time of the call and are not updated afterwards.

#### Scenario: Read while reconfiguring
- **WHEN** any single-device read (`get_device_by_id()`, `get_device_by_uri()`, `get_endpoint_by_id()`, `get_endpoint_by_uri()`, `get_resource_by_uri()`, `read_resource()`, `read_metadata()`) or list function is called for a device with a pending or running reconfiguration
- **THEN** it SHALL behave as it would for that device's stored record, returning the pre-reconfiguration model

#### Scenario: Read as the record is replaced
- **WHEN** a read or list function runs while a reconfiguration replaces the device's stored record
- **THEN** it SHALL return either the old or the new record, and SHALL NOT report the device as missing

#### Scenario: Write while reconfiguring
- **WHEN** `b_core_client_write_metadata()` is called, or a resource value is updated, for a device whose reconfiguration is running
- **THEN** the write SHALL succeed as usual and its value SHALL be present in the device's record after the reconfiguration completes, if the rebuilt device still has that resource

### Requirement: Reconfiguration completion notification
When a reconfiguration of an existing device finishes, the service SHALL emit `device-configuration-completed` (on success) or `device-configuration-failed` (on failure) with the device's UUID and device class and a session discovery type of `B_CORE_DISCOVERY_TYPE_NONE`, so that clients holding data about the device know to re-query it. The event SHALL be emitted only after the device is no longer reported as reconfiguring, and SHALL NOT be emitted for a reconfiguration that finishes after the service has begun shutting down (except one whose sending had already been decided when shutdown began, which shutdown then waits for), or for a device that no longer has a stored record. A failure to save the rebuilt device SHALL be reported as failure, and the device's stored record SHALL be kept. If the device is removed while its reconfiguration is running or finishing, the event SHALL be emitted before `device-removed`, provided the reconfiguration finishes within the removal's 60-second wait and the removal is not made from that event's own handler. No event SHALL be emitted for a reconfiguration withdrawn before it rebuilds the device: one cancelled before it started, or one whose own `metadata-updated` handler removed the device or stopped the client. A reconfiguration SHALL NOT replace the record of a device whose record is gone, nor replace a record once the service has begun stopping; it is then reported as failed, with no event. `remove_device()` called once the service has begun stopping SHALL return `FALSE` without removing the device. For a reconfiguration started during startup, the event MAY be emitted before `READY_FOR_DEVICE_OPERATION`.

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
When a reconfiguration replaces a device's record, the service SHALL report changed resource values with `resource-updated`, after the replacement and before the reconfiguration's completion event, for each resource (that emits events) on the device, or on an endpoint present in both records, whose value is new or changed. A reconfiguration SHALL NOT send `device-added`, `device-removed`, `endpoint-added` or `endpoint-removed`; clients learn of any other change, such as an endpoint the reconfiguration added, from the completion event. The service SHALL then send `device-configuration-completed`, or `device-configuration-failed` if the reconfiguration failed, with session discovery type `B_CORE_DISCOVERY_TYPE_NONE`.

#### Scenario: Reconfiguration adds a resource
- **WHEN** a reconfiguration gives an existing endpoint a resource it did not have
- **THEN** the service SHALL emit `resource-updated` for that resource with its value, then `device-configuration-completed`

#### Scenario: Reconfiguration adds an endpoint
- **WHEN** a reconfiguration gives the device an endpoint it did not have
- **THEN** the service SHALL NOT emit `endpoint-added` for it, and SHALL emit `device-configuration-completed`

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
