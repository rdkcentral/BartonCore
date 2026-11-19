# Using Barton

## Overview
Since Barton is ultimately a library, it is intended to be linked in with a host application. A reference application is provided in the top-level `reference` directory and should be the preferred example. The reference application should be the primary example of how to use Barton and its capabilities.

A client can easily provide a full IoT gateway service by incorporating the Barton library and routing requests and events between it and a local user interface or cloud service.

Barton's API is based upon GObject (the GLib Object System) in native C as the primary language.  Other language bindings are available through GObject's introspection layer, GIR.

## Basic Steps

### Preparing your Project

1. Configure Barton as appropriate through cmake options (see `config/cmake/options.cmake`)
2. If using Matter, configure and build your Matter SDK as described in [MATTER_SUPPORT.md]().
3. If using Zigbee, see [ZIGBEE_SUPPORT.md]().
4. If using OpenThread's Border Router, see [THREAD_BORDER_ROUTER_SUPPORT.md]().

### Interacting with Barton from your Code

1. Include `barton-core-client.h`
2. Create a `BCoreInitializeParamsContainer` with `b_core_initialize_params_container_new` and set the main storge directory with `b_core_initialize_params_container_set_storage_dir`
3. If Matter support is included, additional related configuration should be provided by calls to
   - `b_core_initialize_params_container_set_matter_storage_dir`
   - `b_core_initialize_params_container_set_matter_attestation_trust_store_dir`
   - `b_core_initialize_params_container_set_network_credentials_provider`
   - `b_core_initialize_params_container_set_sbmd_dirs`
4. Create the `BCoreClient` instance with `b_core_client_new`
5. Start the client with `b_core_client_start`
6. Wire up any desired events using `g_signal_connect`.  Some typical top-level signals of interest include:
   - `B_CORE_CLIENT_SIGNAL_NAME_DISCOVERY_STARTED`
   - `B_CORE_CLIENT_SIGNAL_NAME_DISCOVERY_STOPPED`
   - `B_CORE_CLIENT_SIGNAL_NAME_DEVICE_DISCOVERED`
   - `B_CORE_CLIENT_SIGNAL_NAME_DEVICE_REJECTED`
   - `B_CORE_CLIENT_SIGNAL_NAME_DEVICE_ADDED`
   - `B_CORE_CLIENT_SIGNAL_NAME_ENDPOINT_ADDED`
   - `B_CORE_CLIENT_SIGNAL_NAME_DEVICE_DISCOVERY_COMPLETED`
   - `B_CORE_CLIENT_SIGNAL_NAME_DEVICE_DISCOVERY_FAILED`

   Once devices are added, additional signals can be connected to get events from those as well.
7. Perform some action with the client such as commissioning a new Matter device with `b_core_client_commission_device` or changing a resource on a device to perform some action with `b_core_client_write_resource`

### Service Readiness and Device Reconfiguration

Barton occasionally rebuilds an existing device in the background (for example after a firmware upgrade or a driver update), replacing its stored endpoints and resources with a new model. This is called reconfiguration.

While a device is being reconfigured, reads return the device as it was before the reconfiguration; they never fail or miss the device because of it, including list functions such as `b_core_client_get_devices`. The new model replaces the old one in a single step, and metadata and resource values written while the reconfiguration runs are kept.

When a reconfiguration finishes, Barton reports what changed with `B_CORE_CLIENT_SIGNAL_NAME_RESOURCE_UPDATED` for each resource whose value is new or changed on the device and its existing endpoints (no `device-added`, `device-removed`, `endpoint-added` or `endpoint-removed` is sent). It then sends `B_CORE_CLIENT_SIGNAL_NAME_DEVICE_CONFIGURATION_COMPLETED` or `_FAILED` for the device with session discovery type `B_CORE_DISCOVERY_TYPE_NONE`. If you keep a copy of a device, re-read it when that event arrives: it is the only signal for anything else the reconfiguration changed, such as an endpoint it added.

If you keep a view of the devices (for example, built at startup from `b_core_client_get_devices` or `b_core_client_get_endpoints_by_profile`), connect to `resource-updated` and the configuration events before reading it. The objects the read functions return are copies that are not updated afterwards, so a change made between your read and your connecting to the signals would otherwise be missed until you read the device again.

Readiness for device operations is announced by the `status-changed` event with reason `READY_FOR_DEVICE_OPERATION`, which may already have been sent before you connected to it; check the `ready-for-operation` property of `b_core_client_get_status()` as well. At startup, devices that need reconfiguring are already marked as reconfiguring when readiness is announced, but readiness does not mean their reconfigurations are done: each reports its own configuration event when it finishes. How long that takes depends on the reason: after a firmware upgrade the drivers wait about 60 seconds for the device to restart, and a battery-powered ("sleepy") Zigbee device is only reconfigured when it next checks in, which can take up to 30 minutes. Stopping the client waits for the handlers of the status-changed event that reports readiness (unless the stop is made from one of them), so don't block in such a handler on a thread that is stopping the client.

No configuration event is sent if the reconfiguration could not be scheduled, the device was removed before its reconfiguration started, the device's record is gone when it finishes, or the service is shutting down (though one already on its way when you stop the client can still arrive). If the device is removed while it is being reconfigured, its configuration event arrives before `device-removed`, unless the reconfiguration takes longer than the removal's 60-second wait or you remove the device from that event's own handler. Configuration events for the same device can overlap if it is reconfigured again while the previous event is still being delivered, so treat each one as a cue to re-read the device, not as its current state. Removing the device or stopping the client waits for these events' handlers to return, so don't block in a handler on a thread that is doing either.

`b_core_client_stop` asks a reconfiguration that is still running to stop (it fails unless it has already replaced the device's record) and waits for it, and likewise waits for a startup pass that is still deciding which devices to reconfigure. Each wait lasts up to 120 seconds, so stopping can take up to 240 seconds longer than usual. If your host ends the process sooner, the interrupted reconfiguration is retried the next time Barton starts. Once stopping has begun, `b_core_client_remove_device` does nothing and returns `FALSE`. Calling `b_core_client_stop` again after it has returned does nothing; don't make overlapping calls, or call it from another thread while `b_core_client_start` is still running. Readiness can be reported from within `b_core_client_start` itself; if a status-changed handler running then stops the client, `b_core_client_start` returns `FALSE`.

`b_core_client_remove_device` waits for a reconfiguration of the device that is already running, for up to 60 seconds, before removing the device. So it can take that long, and shouldn't be called from a handler that the reconfiguration is waiting for.

