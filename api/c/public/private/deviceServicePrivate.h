//------------------------------ tabstop = 4 ----------------------------------
//
// If not stated otherwise in this file or this component's LICENSE file the
// following copyright and licenses apply:
//
// Copyright 2024 Comcast Cable Communications Management, LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0
//
//------------------------------ tabstop = 4 ----------------------------------

//
// Created by Thomas Lea on 7/27/15.
//

#ifndef FLEXCORE_DEVICESERVICEPRIVATE_H
#define FLEXCORE_DEVICESERVICEPRIVATE_H

#include "device-driver/device-driver.h"
#include "provider/barton-core-token-provider.h"
#include <deviceService/securityState.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CURRENT_DEVICE_DESCRIPTOR_URL "currentDeviceDescriptorUrl"
#define CURRENT_DEVICE_DESCRIPTOR_MD5 "currentDeviceDescriptorMd5"
#define CURRENT_DENYLIST_URL          "currentDenylistUrl"
#define CURRENT_DENYLIST_MD5          "currentDenylistMd5"

bool deviceServiceDeviceFound(DeviceFoundDetails *deviceFoundDetails, bool neverReject);

void deviceConfigured(icDevice *device);

typedef struct ReconfigureDeviceContext ReconfigureDeviceContext;
typedef void (*reconfigurationCompleteCallback)(bool result, const char *deviceUuid);

/*
 * Get the age (in milliseconds) since the provided resource was last updated/sync'd with the device.
 *
 * @param deviceUuid - the universally unique identifier for the device
 * @param endpointId - the id of the desired endpoint
 * @param resourceId - the unique id of the desired resource
 * @param ageMillis  - the amount of time elapsed since the resource was last sync'd (valid if result is true)
 *
 * @returns true on success
 */
bool deviceServiceGetResourceAgeMillis(const char *deviceUuid,
                                       const char *endpointId,
                                       const char *resourceId,
                                       uint64_t *ageMillis);

/*
 * Retrieve an icDeviceResource by id.
 *
 * Caller is responsible for calling resourceDestroy() on the non-NULL result
 *
 * @param deviceUuid - the universally unique identifier for the device
 * @param endpointId - the id of the desired endpoint
 * @param resourceId - the unique id of the desired resource
 *
 * @returns the icDeviceResource or NULL if not found
 */
icDeviceResource *deviceServiceGetResourceById(const char *deviceUuid, const char *endpointId, const char *resourceId);

/*
 * Retrieve an icDeviceResource by id.  This will not look on any endpoints, but only on the device itself
 *
 * Caller should NOT destroy the icDeviceResource on the non-NULL result, as it belongs to the icDevice object
 *
 * @param device - the device
 * @param resourceId - the unique id of the desired resource
 *
 * @returns the icDeviceResource or NULL if not found
 */
icDeviceResource *deviceServiceFindDeviceResourceById(icDevice *device, const char *resourceId);

/*
 * Update the value of a resource on a device, notifying watchers when the value
 * changes. Used by device drivers to update a resource for one of their devices.
 *
 * If endpointId is NULL, the resource is updated on the root device itself
 * (a device-level resource); otherwise it is updated on the named endpoint.
 *
 * @param deviceUuid - the universally unique identifier for the device
 * @param endpointId - the id of the endpoint owning the resource, or NULL for a
 *                     device-level (root device) resource
 * @param resourceId - the unique id of the resource to update
 * @param newValue   - the new resource value
 * @param metadata   - optional metadata to attach to the resource-updated event,
 *                     or NULL for none
 */
void updateResource(const char *deviceUuid,
                    const char *endpointId,
                    const char *resourceId,
                    const char *newValue,
                    cJSON *metadata);

void setMetadata(const char *deviceUuid, const char *endpointId, const char *name, const char *value);
char *getMetadata(const char *deviceUuid, const char *endpointId, const char *name);
bool deviceServiceRemoveMetadata(const char *deviceUuid, const char *endpointId, const char *name);
void setBooleanMetadata(const char *deviceUuid, const char *endpointId, const char *name, bool value);
bool getBooleanMetadata(const char *deviceUuid, const char *endpointId, const char *name);
cJSON *getJsonMetadata(const char *deviceUuid, const char *endpointId, const char *name);
void setJsonMetadata(const char *deviceUuid, const char *endpointId, const char *name, cJSON *value);
void deviceServiceProcessDeviceDescriptors();
void timeZoneChanged(const char *timeZone);
void processDenylistedDevices(const char *propValue);
bool addNewResource(const char *ownerUri, icDeviceResource *resource);

/**
 * Caller must call resourceOperationResultDestroy
 */

/**
 * Set devices' OTA firmware upgrade delay
 * @param delaySeconds Time in seconds
 */
void deviceServiceSetOtaUpgradeDelay(uint32_t delaySeconds);

/**
 * Add an endpoint to an existing device, persist to database and send out events.  The endpoint provided
 * must already be added to the device provided.
 * @param device
 * @param endpoint
 */
void deviceServiceAddEndpoint(icDevice *device, icDeviceEndpoint *endpoint);

/**
 * Re-enable an endpoint for a device, persist to database and send out events.
 * @param device the device
 * @param endpoint the endpoint
 */
void deviceServiceUpdateEndpoint(icDevice *device, icDeviceEndpoint *endpoint);

/*
 * Tells all of the subsystem to enter LPM
 */
void deviceServiceEnterLowPowerMode();

/*
 * Tells all of the subsystem to exit LPM
 */
void deviceServiceExitLowPowerMode();

/*
 * Determines if system is in LPM
 */
bool deviceServiceIsInLowPowerMode();

/**
 * Indicate that we have successfully communicated with the given device and update its timestamp.
 * @param deviceUuid
 */
void updateDeviceDateLastContacted(const char *deviceUuid);

/**
 * Retrieve the last contact date for a device
 *
 * @param deviceUuid
 *
 * @return the date of last contact in millis
 */
uint64_t getDeviceDateLastContacted(const char *deviceUuid);

/**
 * Retrieve a string representing the current time.
 *
 * @return a timestamp string.  Caller frees.
 */
char *getCurrentTimestampString();

/**
 * device service is ready to pair devices or not
 * @return true if devices can be paired
 */
bool deviceServiceIsReadyForPairing(void);

/**
 * device service is ready for devices operations or not
 * Becomes true only after every device needing startup reconfiguration is flagged as pending, and false once shutdown
 * begins.
 * @return true if device service is ready for device operation
 */
bool deviceServiceIsReadyForDeviceOperation(void);
/*
 * Checks if the device needs reconfiguration
 * Reads the device's current record from the database.
 *
 * @param deviceUuid the uuid of device
 * @return true if reconfiguration is required for the device
 */
bool deviceServiceDeviceNeedsReconfiguring(const char *deviceUuid);

/*
 * Re-configures the device Asynchronously. Rediscovers all the
 * endpoints, clusters and attributes of device and updates the
 * device parameters in JSON database.
 *
 * reconfigurationCompleted is called only when a scheduled reconfiguration runs. It isn't called for a request that
 * isn't scheduled (no device ID, no stored record, a reconfiguration of the device already pending, the service
 * stopping, or a failure to schedule it), nor for a scheduled one that is cancelled before it starts (by a removal of
 * the device or a stop). A reconfiguration that finds, when it starts, that the device's record is gone or the service
 * has begun stopping (for example, a handler of its metadata-updated event removed the device or stopped the client)
 * calls it with false without reconfiguring. A request made while the device is being removed is held until the removal
 * ends: dropped if the removal succeeds, or if a reconfiguration of the device is pending then; otherwise made again.
 * Requests held during one removal are merged, keeping the first callback given.
 *
 * @param deviceUuid the uuid of device to be reconfigured
 * @param delaySeconds the delay in seconds after which reconfiguration should be scheduled
 * @param reconfigurationCompleted callback that will be triggered when reconfiguration is complete
 * @param allowAsap indicates if reconfiguration allowed as soon as possible
 */
void deviceServiceReconfigureDevice(const char *deviceUuid,
                                    uint32_t delaySeconds,
                                    reconfigurationCompleteCallback reconfigurationCompleted,
                                    bool allowAsap);

/*
 * Retrieves the post upgrade action specified for this device from its device descriptor.
 */
PostUpgradeAction deviceServiceGetPostUpgradeAction(const char *deviceUuid);

/*
 * Does a timed wait on reconfiguration condition variable.
 * This API blocks until it gets a signal on the condition
 * variable or timeout occurs.
 * @return true if the condition is signaled  within timeout
 *         else returns false in case of a timeout
 * @see deviceServiceSendReconfigurationSignal
 */
bool deviceServiceWaitForReconfigure(const char *deviceUuid);

/*
 * Sends a signal on reconfiguration condition variable.
 * @param shouldTerminate if true terminates reconfiguration task
 * @return true if signal is sent successfully
 */
bool deviceServiceSendReconfigurationSignal(const char *deviceUuid, bool shouldTerminate);

/*
 * @return true if a reconfiguration of the device is scheduled or running. False once its work is done, including while
 *         its completion event is being sent.
 */
bool deviceServiceIsReconfigurationPending(const char *deviceUuid);

/*
 * Check if reconfiguration allowed as soon as possible
 * @param deviceUuid the uuid of device to be reconfigured
 * @return true if reconfiguration allowed on device rejoin
 */
bool deviceServiceIsReconfigurationAllowedAsap(const char *deviceUuid);

/**
 * Determine if the service is to stop. Use this when
 * executing slow tasks (e.g., network I/O) to safely quit at cancellation points, e.g.,
 * just before synchronous I/O.
 * @return true when service shutdown was requested
 */
bool deviceServiceIsShuttingDown(void);

/**
 * Get the token provider for the device service. Intended for internal use only.
 * @return the token provider
 */
BCoreTokenProvider *deviceServiceGetTokenProvider(void);

#ifdef __cplusplus
}
#endif

#endif // FLEXCORE_DEVICESERVICEPRIVATE_H
