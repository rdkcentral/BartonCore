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
// Created by Thomas Lea on 7/28/15.
//

#define LOG_TAG      "deviceService"
#define G_LOG_DOMAIN LOG_TAG

#include "barton-core-client.h"
#include "deviceDescriptor.h"
#include "devicePrivateProperties.h"
#include "deviceServiceConfiguration.h"
#include "icConfig/storage.h"
#include "provider/barton-core-property-provider.h"
#include <curl/curl.h>
#include <glib.h>
#include <inttypes.h>
#include <pthread.h>
#include <regex.h>
#include <stdbool.h>
#include <sys/time.h>

#include "deviceDescriptor.h"
#include "deviceServiceCommFail.h"
#include "deviceStorageMonitor.h"
#include "event/deviceEventHandler.h"
#include "events/barton-core-storage-changed-event.h"
#include <cjson/cJSON.h>
#include <commonDeviceDefs.h>
#include <database/jsonDatabase.h>
#include <device/icDeviceMetadata.h>
#include <device/icDeviceResource.h>
#include <deviceDescriptors.h>
#include <deviceHelper.h>
#include <deviceService.h>
#include <deviceServiceStatus.h>
#include <icConcurrent/delayedTask.h>
#include <icConcurrent/threadPool.h>
#include <icConcurrent/threadUtils.h>
#include <icConcurrent/timedWait.h>
#include <icTime/timeUtils.h>
#include <icUtil/stringUtils.h>
#include <jsonHelper/jsonHelper.h>
#include <resourceTypes.h>

#ifdef BARTON_CONFIG_ZIGBEE
#include "subsystems/zigbee/zigbeeEventTracker.h"
#include <subsystems/zigbee/zigbeeSubsystem.h>
#endif

#ifdef BARTON_CONFIG_MATTER
#include <subsystems/matter/matterSubsystem.h>
#endif

#include "device-driver/device-driver.h"
#include "device/deviceModelHelper.h"
#include "deviceCommunicationWatchdog.h"
#include "deviceDescriptorHandler.h"
#include "deviceDiscoveryFilters.h"
#include "deviceDriverManager.h"
#include "deviceDrivers/zigbeeDriverCommon.h"
#include "deviceServicePrivate.h"
#include "event/deviceEventProducer.h"
#include "icUtil/systemCommandUtils.h"
#include "observability/observabilityMetrics.h"
#include "subsystemManager.h"

#define logFmt(fmt) "%s: " fmt, __func__
#include <icLog/logging.h>

#define DEVICE_DESCRIPTOR_BYPASS_SYSTEM_PROP       "deviceDescriptorBypass"

#define SHOULD_NOT_PERSIST_AFTER_RMA_METADATA_NAME "shouldNotPersistAfterRMA"

#define CONFIG_CHANGE_MAX_INTERVAL_MS              5000

#define DEFAULT_COMM_FAIL_MINS                     56

static bool isDeviceServiceInLPM = false;

static pthread_mutex_t lowPowerModeMutex = PTHREAD_MUTEX_INITIALIZER;

char *deviceServiceConfigDir = NULL; // non-static with namespace friendly name so it can be altered by test code

static pthread_mutex_t deviceServiceClientMutex = PTHREAD_ERRORCHECK_MUTEX_INITIALIZER_NP;
static BCoreClient *client = NULL;

/* Private functions */
static DeviceDriver *getDeviceDriverForUri(const char *uri);

static bool finalizeNewDevice(icDevice *device, bool sendEvents, bool inRepairMode);

static void subsystemManagerReadyForDevicesCallback();

static void PublishReadinessForDevices(void);

static pthread_cond_t *ReadyCallbacksCond(void);

static void WaitForStartupPassesLocked(void);

static bool IsReadyCallbackRunningElsewhereLocked(void);

static void deviceDescriptorsReadyForPairingCallback(void);

static void descriptorsUpdatedCallback(void);

static bool deviceDescriptorsListIsReady(void);

static void scheduleDeviceDescriptorsProcessingTask(void);

static icLinkedList *deviceServiceGetResourcesByUriPatternInternal(const char *uriPattern);

static icDeviceResource *deviceServiceGetResourceByIdInternal(const char *deviceUuid,
                                                              const char *endpointId,
                                                              const char *resourceId,
                                                              bool logDebug);

static void denylistDevice(const char *uuid);

static bool checkDeviceDiscoveryFilters(icDevice *device, icInitialResourceValues *initialValues);

static void markDeviceRejected(const char *deviceUuid);

static void clearRejectedDevices(void);

static void markDevicePairingFailed(const char *deviceUuid);

static void clearPairingFailedDevices(void);

static bool updateDataOfRecoveredDevice(icDevice *device);

static void destroyReconfigureDeviceContext(ReconfigureDeviceContext *ctx);

typedef enum
{
    RECONFIGURATION_INSERTED,
    RECONFIGURATION_ALREADY_PENDING,
    // Requested again if the removal fails, unless a reconfiguration of the device is still pending then.
    RECONFIGURATION_DEFERRED_FOR_REMOVAL,
    RECONFIGURATION_SHUTTING_DOWN,
    // No stored record (decided outside the insert, see deviceServiceReconfigureDevice()).
    RECONFIGURATION_UNKNOWN_DEVICE,
    // From CheckDeviceWithoutRecord() only: the record exists after all, so the request goes on to the insert.
    RECONFIGURATION_PROCEED,
} ReconfigurationInsertResult;

static void LogReconfigurationNotScheduled(const char *deviceUuid, ReconfigurationInsertResult reason);

static ReconfigurationInsertResult CheckDeviceWithoutRecord(const char *deviceUuid,
                                                            uint32_t delaySeconds,
                                                            reconfigurationCompleteCallback reconfigurationCompleted,
                                                            bool allowAsap);

static ReconfigurationInsertResult deviceServiceSetReconfigureDeviceContext(ReconfigureDeviceContext *ctx,
                                                                            uint32_t delaySeconds);

static ReconfigureDeviceContext *deviceServiceGetReconfigureDeviceContext(const char *deviceUuid);

static bool deviceServiceRemoveReconfigureDeviceContext(ReconfigureDeviceContext *ctx);

static bool RemoveReconfigureDeviceContextLocked(ReconfigureDeviceContext *ctx);

static void cancelPendingReconfigurationTasks();

static bool sendReconfigurationSignal(ReconfigureDeviceContext *ctx, bool shouldTerminate);

static void waitForPendingReconfigurationsToComplete();

static void pendingReconfigurationFreeFunc(void *key, void *value);

static void reconfigureDeviceTask(void *arg);

static void
FinishReconfiguration(ReconfigureDeviceContext *ctx, const char *deviceUuid, const char *deviceClass, bool result);

static bool DeviceNeedsReconfiguring(const icDevice *device);

static void waitForOrCancelPendingReconfiguration(const char *uuid);

static ReconfigureDeviceContext *CancelReconfigurationTask(ReconfigureDeviceContext *ctx);

static pthread_cond_t *ReconfigurationControlCond(void);

static bool IsReconfigurationContextPendingLocked(const ReconfigureDeviceContext *ctx);

static bool IsFinishingElsewhereLocked(const char *deviceUuid);

static bool IsRunningOnThisThreadLocked(const ReconfigureDeviceContext *ctx);

static bool IsDeviceGoneOrStopping(const char *deviceUuid);

static void RunReconfiguration(ReconfigureDeviceContext *ctx);

static uint16_t CountBlockingReconfigurationsLocked(void);

static void BeginFinishingReconfiguration(ReconfigureDeviceContext *ctx);

static void EndFinishingReconfiguration(ReconfigureDeviceContext *ctx);

static void reconfigurationCompletedCallback(bool result, const char *deviceUuid);


static void BeginDeviceRemoval(const char *deviceUuid);

static void EndDeviceRemoval(const char *deviceUuid, bool removed);

static bool DeferIfBeingRemovedLocked(const char *deviceUuid,
                                      uint32_t delaySeconds,
                                      reconfigurationCompleteCallback reconfigurationCompleted,
                                      bool allowAsap);

/* Private data */

/**
 * Reference-counted wrapper for list of started device drivers.
 * Provides clear ownership semantics and automatic cleanup.
 */
typedef struct
{
    icLinkedList *drivers; // list of DeviceDriver* that successfully started
    gint ref_count;        // atomic reference count
} RcDriverList;

/* Create a new RcDriverList with ref count of 1 */
static RcDriverList *rc_driver_list_new(void)
{
    RcDriverList *list = g_new0(RcDriverList, 1);
    list->drivers = linkedListCreate();
    list->ref_count = 1;
    return list;
}

/* Increment reference count (thread-safe) */
static RcDriverList *rc_driver_list_ref(RcDriverList *list)
{
    if (list != NULL)
    {
        g_atomic_int_inc(&list->ref_count);
    }
    return list;
}

/* Decrement reference count and free if zero (thread-safe) */
static void rc_driver_list_unref(RcDriverList *list)
{
    if (list != NULL && g_atomic_int_dec_and_test(&list->ref_count))
    {
        linkedListDestroy(list->drivers, standardDoNotFreeFunc);
        g_free(list);
    }
}

/* GLib autoptr cleanup function */
G_DEFINE_AUTOPTR_CLEANUP_FUNC(RcDriverList, rc_driver_list_unref)

/* Helper for hashmap cleanup - unrefs RcDriverList values */
static void rcDriverListHashMapFreeFunc(void *key, void *value)
{
    (void) key;
    rc_driver_list_unref((RcDriverList *) value);
}

typedef struct
{
    char *deviceClass;
    uint16_t timeoutSeconds;
    bool findOrphanedDevices;
    icLinkedList *filters;
    RcDriverList *startedDrivers; // reference-counted list of DeviceDriver*

    // used for shutdown delay and/or canceling
    bool useMonotonic;
    pthread_cond_t cond;
    pthread_mutex_t mtx;
} discoverDeviceClassContext;

struct ReconfigureDeviceContext
{
    char *deviceUuid;
    uint32_t taskHandle;     // reconfiguration task handle
    pthread_mutex_t mtx;     // mutex for condition variable not the whole context
    pthread_cond_t cond;     // condition variable to wait for reconfiguration signal
    bool isSignaled;         // boolean predicate for conditional variable
    bool isAllowedAsap;      // indicates if reconfiguration allowed as soon as possible
    bool shouldTerminate;    // set when waiting reconfiguration tasks are asked to terminate; stays set
    uint32_t timeoutSeconds; // timeout to wait for reconfiguration signal
    reconfigurationCompleteCallback
        reconfigurationCompleted; // optional callback, triggered once reconfiguration task completes

    // The thread sending this reconfiguration's completion event (set while it is in finishingReconfigurations).
    pthread_t finishingThread;

    // The thread running its task, while running (under reconfigurationControlMutex). A removal or shutdown made on
    // that thread (from a handler of an event the task sends) doesn't wait for it; see IsRunningOnThisThreadLocked().
    pthread_t runningThread;
    bool running;

    // Resource updates made while the task runs, the latest one per resource, replayed onto the rebuilt record when it
    // is committed (see RecordResourceUpdateDuringReconfiguration()).
    pthread_mutex_t recordedUpdatesMtx;
    GHashTable *recordedUpdates;     // "endpointId/resourceId" ("/resourceId" on the device) -> RecordedResourceUpdate
    bool recordedUpdatesLimitWarned; // RECORDED_RESOURCE_UPDATES_LIMIT was reached and logged
};

// A resource update made while its device was being reconfigured.
typedef struct
{
    char *endpointId; // NULL for a device-level resource
    char *resourceId;
    char *value;
    uint64_t timeMillis;
} RecordedResourceUpdate;

static void DestroyRecordedResourceUpdate(void *item)
{
    RecordedResourceUpdate *update = item;

    if (update != NULL)
    {
        g_free(update->endpointId);
        g_free(update->resourceId);
        g_free(update->value);
        g_free(update);
    }
}

// Copies an update to record. GLib allocation aborts if memory runs out, so the copy is never partial.
static RecordedResourceUpdate *
CreateRecordedResourceUpdate(const char *endpointId, const char *resourceId, const char *value)
{
    RecordedResourceUpdate *update = g_new0(RecordedResourceUpdate, 1);

    update->endpointId = g_strdup(endpointId);
    update->resourceId = g_strdup(resourceId);
    update->value = g_strdup(value);
    update->timeMillis = getCurrentUnixTimeMillis();

    return update;
}

static inline void releaseReconfigureDeviceContext(ReconfigureDeviceContext *ctx);
static ReconfigureDeviceContext *acquireReconfigureDeviceContext(ReconfigureDeviceContext *ctx);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(ReconfigureDeviceContext, releaseReconfigureDeviceContext);

static pthread_mutex_t discoveryControlMutex = PTHREAD_ERRORCHECK_MUTEX_INITIALIZER_NP;
static icHashMap *activeDiscoveries = NULL;
#define RECONFIGURATION_TIMEOUT_SEC         (30 * 60)
#define PENDING_RECONFIGURATION_TIMEOUT_SEC (1 * 60)
#define SHUTDOWN_RECONFIGURATION_WAIT_SEC   (2 * PENDING_RECONFIGURATION_TIMEOUT_SEC)
#define SHUTDOWN_STARTUP_PASS_WAIT_SEC      (2 * PENDING_RECONFIGURATION_TIMEOUT_SEC)
#define EVENT_LOOP_QUIT_POLL_MILLIS         10
// The most different resources whose updates a running reconfiguration records for replay (see
// RecordResourceUpdateDuringReconfiguration()); far more than any real device has.
#define RECORDED_RESOURCE_UPDATES_LIMIT     1024
static pthread_mutex_t reconfigurationControlMutex = PTHREAD_ERRORCHECK_MUTEX_INITIALIZER_NP;
// Only access through ReconfigurationControlCond(): timed waits need the monotonic clock initTimedWaitCond() sets.
static pthread_cond_t reconfigurationControlCond;
static icHashMap *pendingReconfiguration = NULL;
// How many reconfiguration tasks are running, so updateResource() can skip looking for one when none is.
static gint runningReconfigurations = 0;
// Reconfigurations that are no longer pending but are still sending their completion event. Removal and shutdown wait
// for them, so device-removed can't precede the event and shutdown can't tear down the event producer under it.
static GPtrArray *finishingReconfigurations = NULL;

// Devices being removed (uuid -> DeviceRemoval). New reconfigurations of them are refused, so none can be scheduled
// after a removal's last check and re-save the device it deletes, or leave a deleted device reported as reconfiguring.
typedef struct
{
    int removals; // removals of this device in progress
    bool anyRemovalSucceeded;
    // Reconfigurations refused while removing, merged into one and requested again once the removals end if none of
    // them succeeded (the device still exists), unless a reconfiguration of the device is still running then (one a
    // removal gave up waiting for, or one on whose thread a removal was made; see EndDeviceRemoval()).
    bool hasRefusedRequest;
    uint32_t refusedDelaySeconds;
    reconfigurationCompleteCallback refusedCompleted;
    bool refusedAllowAsap;
} DeviceRemoval;

static GHashTable *devicesBeingRemoved = NULL;

static ObservabilityGauge *pendingReconfigurationGauge = NULL;
static uint16_t discoveryTimeoutSeconds = 0;

static discoverDeviceClassContext *startDiscoveryMonitorForDeviceClass(const char *deviceClass,
                                                                       icLinkedList *filters,
                                                                       uint16_t timeoutSeconds,
                                                                       bool findOrphanedDevices,
                                                                       RcDriverList *startedDrivers);

static bool deviceServiceIsUriAccessible(const char *uri);

static pthread_mutex_t subsystemsAreReadyMutex = PTHREAD_MUTEX_INITIALIZER;

// Subsystems can serve devices; set before the startup reconfiguration/synchronization pass.
static bool subsystemsReadyForDevices = false;

// Published readiness (deviceServiceIsReadyForDeviceOperation); set only after the startup pass has marked every device
// needing reconfiguration as pending, so no caller can observe "ready" while a soon-to-be-replaced device is unflagged.
static bool deviceOperationsReady = false;

// Readiness callbacks (startup passes) running, under subsystemsAreReadyMutex. Shutdown waits for them before tearing
// down the drivers and thread pool they use, except those running on its own thread (a handler of the ready event that
// stops the service), which readyCallbackDepth counts.
static int readyCallbacksInFlight = 0;
static __thread int readyCallbackDepth = 0;
// Only access through ReadyCallbacksCond(): timed waits need the monotonic clock initTimedWaitCond() sets.
static pthread_cond_t readyCallbacksCond;

static bool isDeviceDescriptorsListReady = false;

static pthread_mutex_t deviceDescriptorsListLatestMutex = PTHREAD_MUTEX_INITIALIZER;

// set of UUIDs that are not fully added yet but have been marked to be removed.
static icHashMap *markedForRemoval = NULL;

static pthread_mutex_t markedForRemovalMutex = PTHREAD_MUTEX_INITIALIZER;

// set of UUIDs that were rejected.
static icHashMap *rejected = NULL;

static pthread_mutex_t rejectedMutex = PTHREAD_MUTEX_INITIALIZER;

// set of UUIDs that were unsuccessful in pairing
static icHashMap *failedToPair = NULL;

static pthread_mutex_t failedToPairMutex = PTHREAD_ERRORCHECK_MUTEX_INITIALIZER_NP;

// Guards the pool pointer, so shutdown can't destroy the pool while a task is being added to it.
static pthread_mutex_t deviceInitializerThreadPoolMutex = PTHREAD_MUTEX_INITIALIZER;
static icThreadPool *deviceInitializerThreadPool = NULL;
#define MAX_DEVICE_SYNC_THREADS 5
#define MAX_DEVICE_SYNC_QUEUE   128
static void startDeviceInitialization(void);

static void DeviceSynchronizationTask(void *arg);

static bool QueueDeviceSynchronization(const char *deviceUuid);

// 1 more minute than we allow for a legacy sensor to upgrade
#define MAX_DRIVERS_SHUTDOWN_SECS (31 * 60)
static void shutdownDeviceDriverManager();

static pthread_mutex_t deviceDriverManagerShutdownMtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t deviceDriverManagerShutdownCond = PTHREAD_COND_INITIALIZER;

/* Atomic: g_atomic_int_set/get */
static gboolean shuttingDown;

#define DEVICE_DESCRIPTOR_PROCESSOR_DELAY_SECS 30
static uint32_t deviceDescriptorProcessorTask = 0;
static pthread_mutex_t deviceDescriptorProcessorMtx = PTHREAD_MUTEX_INITIALIZER;

static void deviceServiceScrubDevices(void)
{
    // Do house keeping on devices.  Right now the only check is for any devices with all endpoints disabled,
    // in which case we remove the device
    icLinkedList *devices = jsonDatabaseGetDevices();
    icLinkedListIterator *iter = linkedListIteratorCreate(devices);
    while (linkedListIteratorHasNext(iter) == true)
    {
        icDevice *device = (icDevice *) linkedListIteratorGetNext(iter);

        bool hasEnabledEndpoint = false;
        icLinkedListIterator *endpointIter = linkedListIteratorCreate(device->endpoints);
        while (linkedListIteratorHasNext(endpointIter) == true)
        {
            icDeviceEndpoint *endpoint = (icDeviceEndpoint *) linkedListIteratorGetNext(endpointIter);
            if (endpoint->enabled == true)
            {
                hasEnabledEndpoint = true;
                break;
            }
        }
        linkedListIteratorDestroy(endpointIter);

        if (hasEnabledEndpoint == false)
        {
            icLogInfo(LOG_TAG, "Device %s has no enabled endpoints when loaded, removing device", device->uuid);
            jsonDatabaseRemoveDeviceById(device->uuid);
        }
    }
    linkedListIteratorDestroy(iter);

    linkedListDestroy(devices, (linkedListItemFreeFunc) deviceDestroy);
}

bool deviceServiceRestoreConfig(const char *tempRestoreDir)
{
    g_autofree gchar *storageDir = deviceServiceConfigurationGetStorageDir();

    scoped_icLinkedListNofree *deviceDrivers = deviceDriverManagerGetDeviceDrivers();
    scoped_icLinkedListIterator *driverPreRestoreIterator = linkedListIteratorCreate(deviceDrivers);

    // Let any drivers do anything they need to do pre config
    //
    while (linkedListIteratorHasNext(driverPreRestoreIterator))
    {
        DeviceDriver *driver = (DeviceDriver *) linkedListIteratorGetNext(driverPreRestoreIterator);
        if (driver->preRestoreConfig != NULL)
        {
            icLogDebug(
                LOG_TAG, "%s: performing pre restore config actions for driver %s", __FUNCTION__, driver->driverName);
            driver->preRestoreConfig(driver->callbackContext);
        }
    }

    if (jsonDatabaseRestore(tempRestoreDir))
    {
        deviceServiceScrubDevices();
    }
    else
    {
        icLogError(LOG_TAG, "Failed to restore json database!");
        return false;
    }

    // Let any subsystems do their thing
    if (subsystemManagerRestoreConfig(tempRestoreDir, storageDir) == false)
    {
        icLogError(LOG_TAG, "Failed to restore subsystem config");
        return false;
    }

    scoped_icLinkedListIterator *driverRestoreIterator = linkedListIteratorCreate(deviceDrivers);

    while (linkedListIteratorHasNext(driverRestoreIterator))
    {
        DeviceDriver *driver = (DeviceDriver *) linkedListIteratorGetNext(driverRestoreIterator);
        if (driver->restoreConfig != NULL)
        {
            if (!driver->restoreConfig(driver->callbackContext, tempRestoreDir, storageDir))
            {
                icLogError(LOG_TAG, "Failed to restore config for driver %s", driver->driverName);
                return false;
            }
        }
    }

    // ----------------------------------------------------------------
    // get list of devices and loop though them to check 'shouldNotPersistAfterRMA' metadata
    // ----------------------------------------------------------------
    scoped_icDeviceList *deviceList = deviceServiceGetAllDevices();
    scoped_icLinkedListIterator *deviceIterator = linkedListIteratorCreate(deviceList);

    while (linkedListIteratorHasNext(deviceIterator))
    {
        icDevice *device = (icDevice *) linkedListIteratorGetNext(deviceIterator);

        if (device->uuid == NULL || device->deviceClass == NULL)
        {
            icLogWarn(LOG_TAG,
                      "%s: unable to use device with uuid=%s and deviceClass=%s",
                      __FUNCTION__,
                      stringCoalesce(device->uuid),
                      stringCoalesce(device->deviceClass));
            continue;
        }

        bool denylistDeviceAfterRma =
            getBooleanMetadata(device->uuid, NULL, SHOULD_NOT_PERSIST_AFTER_RMA_METADATA_NAME);

#ifndef BARTON_CONFIG_M1LTE
        // If M1 driver is not supported on this platform, then delete device and denylist
        if (stringCompare(device->deviceClass, M1LTE_DC, false) == 0)
        {
            denylistDeviceAfterRma = true;
        }
#endif

        if (denylistDeviceAfterRma)
        {
            denylistDevice(device->uuid);
        }
    }

    subsystemManagerPostRestoreConfig();

    scoped_icLinkedListIterator *driverPostRestoreIterator = linkedListIteratorCreate(deviceDrivers);

    // Let any drivers do anything they need to do post config
    //
    while (linkedListIteratorHasNext(driverPostRestoreIterator))
    {
        DeviceDriver *driver = (DeviceDriver *) linkedListIteratorGetNext(driverPostRestoreIterator);
        if (driver->postRestoreConfig != NULL)
        {
            icLogDebug(
                LOG_TAG, "%s: performing post restore config actions for driver %s", __FUNCTION__, driver->driverName);
            driver->postRestoreConfig(driver->callbackContext);
        }
    }

    return true;
}

// return a list of drivers appropriate for discovery considering system state.
static icLinkedList *getDriversForDiscovery(const char *deviceClass)
{
    icLinkedList *drivers = deviceDriverManagerGetDeviceDriversByDeviceClass(deviceClass);

    // if we are not fully ready for device operation, remove all drivers that are not tagged for neverReject
    if (!deviceServiceIsReadyForDeviceOperation())
    {
        scoped_icLinkedListIterator *it = linkedListIteratorCreate(drivers);

        while (linkedListIteratorHasNext(it))
        {
            DeviceDriver *driver = (DeviceDriver *) linkedListIteratorGetNext(it);

            if (!driver->neverReject)
            {
                icInfo("Removing rejectable driver %s from discovery since device service is not ready yet",
                       driver->driverName);
                linkedListIteratorDeleteCurrent(it, standardDoNotFreeFunc);
            }
        }
    }

    return drivers;
}

/*
 * Validate if discovery can be started for a device class.
 * Returns true if the device class can be discovered, false otherwise.
 */
static bool validateDeviceClassForDiscovery(const char *deviceClass, icLinkedList *drivers, bool findOrphanedDevices)
{
    // Check if we have at least one driver
    if (drivers == NULL || linkedListCount(drivers) == 0)
    {
        icWarn("No drivers available for discovery.  Is device service ready?");
        return false;
    }

    // If recovery mode, ensure at least one driver supports recovery
    if (findOrphanedDevices == true)
    {
        int recoveryDriversFound = 0;
        sbIcLinkedListIterator *driverIterator = linkedListIteratorCreate(drivers);
        while (linkedListIteratorHasNext(driverIterator) == true)
        {
            DeviceDriver *driver = (DeviceDriver *) linkedListIteratorGetNext(driverIterator);
            if (driver->recoverDevices != NULL)
            {
                recoveryDriversFound++;
            }
            else
            {
                icLogWarn(LOG_TAG, "driver %s does not support device recovery", driver->driverName);
            }
        }
        if (recoveryDriversFound == 0)
        {
            return false;
        }
    }

    return true;
}

/*
 * Check if discovery should start based on descriptor list readiness.
 * Returns true if discovery should proceed, false otherwise.
 */
static bool checkDescriptorReadinessForDiscovery(const char *deviceClass, icLinkedList *drivers)
{
    // If descriptors are ready, we can always proceed
    if (deviceDescriptorsListIsReady() == true)
    {
        return true;
    }

    // Descriptor list not ready - check if any driver has neverReject=true
    icLogWarn(LOG_TAG, "discover start called with allowlist in bad state");

    bool hasNeverRejectDriver = false;
    sbIcLinkedListIterator *driverIterator = linkedListIteratorCreate(drivers);
    while (linkedListIteratorHasNext(driverIterator) == true)
    {
        const DeviceDriver *driver = (DeviceDriver *) linkedListIteratorGetNext(driverIterator);
        if (driver->neverReject == true)
        {
            hasNeverRejectDriver = true;
            icLogInfo(LOG_TAG, "discovery of devices for driver %s can not be rejected", driver->driverName);
        }
    }

    if (!hasNeverRejectDriver)
    {
        icLogWarn(LOG_TAG, "discovery for %s cannot be started with allowlist in bad state", deviceClass);
    }

    return hasNeverRejectDriver;
}

/*
 * Start discovery on related drivers for a specific device class.
 *
 * Returns a new RcDriverList with ref count of 1 containing successfully started drivers.
 * The returned list is never NULL but may be empty if all drivers failed.
 * Caller receives ownership of one reference and must call rc_driver_list_unref().
 */
static RcDriverList *
startDriverDiscoveryForDeviceClass(const char *deviceClass, bool findOrphanedDevices, bool *anyFailed)
{
    RcDriverList *startedDrivers = rc_driver_list_new();
    icLinkedList *drivers = deviceDriverManagerGetDeviceDriversByDeviceClass(deviceClass);
    *anyFailed = false;

    if (drivers == NULL)
    {
        return startedDrivers; // Return empty list, never NULL
    }

    sbIcLinkedListIterator *driverIterator = linkedListIteratorCreate(drivers);
    while (linkedListIteratorHasNext(driverIterator))
    {
        DeviceDriver *driver = (DeviceDriver *) linkedListIteratorGetNext(driverIterator);

        // Skip drivers not eligible for discovery
        if (driver->neverReject == false && deviceDescriptorsListIsReady() == false)
        {
            icLogInfo(LOG_TAG,
                      "device descriptor list is not latest, skipping %s for device class %s",
                      driver->driverName,
                      deviceClass);
            continue;
        }

        bool driverStarted = false;
        if (findOrphanedDevices == true)
        {
            if (driver->recoverDevices != NULL)
            {
                icLogDebug(LOG_TAG, "telling %s to start device recovery...", driver->driverName);

                driverStarted = driver->recoverDevices(driver->callbackContext, deviceClass);

                if (!driverStarted)
                {
                    icLogError(LOG_TAG,
                               "device driver %s failed to start device recovery for device class %s",
                               driver->driverName,
                               deviceClass);
                    *anyFailed = true;
                }
                else
                {
                    icLogDebug(LOG_TAG, "device driver %s started device recovery successfully", driver->driverName);
                    linkedListAppend(startedDrivers->drivers, driver);
                }
            }
        }
        else
        {
            if (driver->discoverDevices != NULL)
            {
                icLogDebug(LOG_TAG, "telling %s to start discovering...", driver->driverName);

                driverStarted = driver->discoverDevices(driver->callbackContext, deviceClass);

                if (!driverStarted)
                {
                    icLogError(LOG_TAG,
                               "device driver %s failed to start discovery for device class %s",
                               driver->driverName,
                               deviceClass);
                    *anyFailed = true;
                }
                else
                {
                    icLogDebug(LOG_TAG, "device driver %s started discovering successfully", driver->driverName);
                    linkedListAppend(startedDrivers->drivers, driver);
                }
            }
        }
    }

    linkedListDestroy(drivers, standardDoNotFreeFunc);
    return startedDrivers;
}

/*
 * Rollback discovery by stopping all started drivers.
 */
static void rollbackFailedDiscovery(icHashMap *startedDriversPerClass, bool findOrphanedDevices)
{
    icLogError(LOG_TAG, "Rolling back discovery/recovery start due to driver failures");

    sbIcHashMapIterator *mapIterator = hashMapIteratorCreate(startedDriversPerClass);
    while (hashMapIteratorHasNext(mapIterator))
    {
        char *deviceClass = NULL;
        uint16_t keyLen = 0;
        RcDriverList *startedDrivers = NULL;
        hashMapIteratorGetNext(mapIterator, (void **) &deviceClass, &keyLen, (void **) &startedDrivers);

        if (startedDrivers != NULL && startedDrivers->drivers != NULL)
        {
            // Stop all drivers that successfully started for this device class
            sbIcLinkedListIterator *driverIterator = linkedListIteratorCreate(startedDrivers->drivers);
            while (linkedListIteratorHasNext(driverIterator))
            {
                DeviceDriver *driver = (DeviceDriver *) linkedListIteratorGetNext(driverIterator);
                if (driver->stopDiscoveringDevices != NULL)
                {
                    icLogDebug(
                        LOG_TAG, "stopping %s for device class %s due to rollback", driver->driverName, deviceClass);
                    driver->stopDiscoveringDevices(driver->callbackContext, deviceClass);
                }
            }
        }

        // Send stopped event for this device class
        if (findOrphanedDevices)
        {
            sendRecoveryStoppedEvent(deviceClass);
        }
        else
        {
            sendDiscoveryStoppedEvent(deviceClass);
        }
    }

    // Destroy hashmap with proper cleanup function that unrefs each RcDriverList
    hashMapDestroy(startedDriversPerClass, rcDriverListHashMapFreeFunc);
}

/*
 * Start discovery monitoring for successfully started device classes.
 */
static void startDiscoveryMonitors(icLinkedList *newDeviceClassDiscoveries,
                                   icHashMap *startedDriversPerClass,
                                   icLinkedList *filters,
                                   uint16_t timeoutSeconds,
                                   bool findOrphanedDevices)
{
    sbIcLinkedListIterator *iterator = linkedListIteratorCreate(newDeviceClassDiscoveries);
    while (linkedListIteratorHasNext(iterator))
    {
        const char *deviceClass = linkedListIteratorGetNext(iterator);

        RcDriverList *startedDrivers =
            hashMapGet(startedDriversPerClass, (void *) deviceClass, (uint16_t) (strlen(deviceClass) + 1));

        // Take a reference for the monitor context
        rc_driver_list_ref(startedDrivers);

        discoverDeviceClassContext *ctx = startDiscoveryMonitorForDeviceClass(
            deviceClass, filters, timeoutSeconds, findOrphanedDevices, startedDrivers);
        hashMapPut(activeDiscoveries, ctx->deviceClass, (uint16_t) (strlen(deviceClass) + 1), ctx);
    }

    // Destroy hashmap with proper cleanup function that unrefs each RcDriverList
    hashMapDestroy(startedDriversPerClass, rcDriverListHashMapFreeFunc);
}

/*
 * assume 'deviceClasses' is a list of strings
 */
bool deviceServiceDiscoverStart(icLinkedList *deviceClasses,
                                icLinkedList *filters,
                                uint16_t timeoutSeconds,
                                bool findOrphanedDevices)
{
    bool result = deviceClasses != NULL;

    icLogDebug(LOG_TAG, "deviceServiceDiscoverStart");

    if (deviceClasses == NULL)
    {
        return false;
    }

    mutexLock(&discoveryControlMutex);

    discoveryTimeoutSeconds = timeoutSeconds;
    icLinkedList *newDeviceClassDiscoveries = linkedListCreate();

    // Phase 1: Validate device classes and check if discovery can start
    sbIcLinkedListIterator *iterator = linkedListIteratorCreate(deviceClasses);
    while (linkedListIteratorHasNext(iterator) && result)
    {
        char *deviceClass = linkedListIteratorGetNext(iterator);

        // Check if already discovering for this device class
        if (hashMapGet(activeDiscoveries, deviceClass, (uint16_t) (strlen(deviceClass) + 1)) != NULL)
        {
            icLogWarn(
                LOG_TAG,
                "deviceServiceDiscoverStart: asked to start discovery for device class %s which is already running",
                deviceClass);
            continue;
        }

        // Get drivers and validate
        icLinkedList *drivers = getDriversForDiscovery(deviceClass);
        bool isValid = validateDeviceClassForDiscovery(deviceClass, drivers, findOrphanedDevices);

        if (isValid)
        {
            // Check descriptor readiness
            bool canStart = checkDescriptorReadinessForDiscovery(deviceClass, drivers);
            if (canStart)
            {
                linkedListAppend(newDeviceClassDiscoveries, deviceClass);
            }
            else
            {
                result = false;
            }
        }
        else
        {
            result = false;
        }

        linkedListDestroy(drivers, standardDoNotFreeFunc);
    }

    result = result && linkedListCount(newDeviceClassDiscoveries) != 0;

    // Phase 2: Send discovery started event and start drivers
    if (result)
    {
        // Build and send discovery started event
        icLinkedList *deviceClassesForEvent = linkedListClone(newDeviceClassDiscoveries);
        sbIcHashMapIterator *activeDiscoveriesIt = hashMapIteratorCreate(activeDiscoveries);
        while (hashMapIteratorHasNext(activeDiscoveriesIt) == true)
        {
            char *key = NULL;
            uint16_t keyLen = 0;
            void *value = NULL;
            hashMapIteratorGetNext(activeDiscoveriesIt, (void **) &key, &keyLen, &value);
            linkedListAppend(deviceClassesForEvent, strdup(key));
        }
        sendDiscoveryStartedEvent(deviceClassesForEvent, timeoutSeconds, findOrphanedDevices);
        linkedListDestroy(deviceClassesForEvent, NULL);

        // Start drivers for each device class
        icHashMap *startedDriversPerClass = hashMapCreate();
        bool anyDriverFailed = false;

        sbIcLinkedListIterator *driverStartIterator = linkedListIteratorCreate(newDeviceClassDiscoveries);
        while (linkedListIteratorHasNext(driverStartIterator))
        {
            const char *deviceClass = linkedListIteratorGetNext(driverStartIterator);
            bool driverFailed = false;

            RcDriverList *startedDrivers =
                startDriverDiscoveryForDeviceClass(deviceClass, findOrphanedDevices, &driverFailed);

            if (driverFailed)
            {
                anyDriverFailed = true;
            }

            hashMapPut(
                startedDriversPerClass, (void *) deviceClass, (uint16_t) (strlen(deviceClass) + 1), startedDrivers);
        }

        // Phase 3: Handle success or rollback
        if (anyDriverFailed)
        {
            rollbackFailedDiscovery(startedDriversPerClass, findOrphanedDevices);
            result = false;
        }
        else
        {
            startDiscoveryMonitors(
                newDeviceClassDiscoveries, startedDriversPerClass, filters, timeoutSeconds, findOrphanedDevices);
        }
    }

    linkedListDestroy(newDeviceClassDiscoveries, standardDoNotFreeFunc);
    mutexUnlock(&discoveryControlMutex);

    return result;
}

bool deviceServiceDiscoverStop(icLinkedList *deviceClasses)
{
    mutexLock(&discoveryControlMutex);

    if (deviceClasses == NULL) // stop all active discovery
    {
        icLogDebug(LOG_TAG, "deviceServiceDiscoverStop: stopping all active discoveries");

        icHashMapIterator *iterator = hashMapIteratorCreate(activeDiscoveries);
        while (hashMapIteratorHasNext(iterator))
        {
            char *class;
            uint16_t classLen;
            discoverDeviceClassContext *ctx;
            if (hashMapIteratorGetNext(iterator, (void **) &class, &classLen, (void **) &ctx))
            {
                icLogDebug(LOG_TAG, "deviceServiceDiscoverStop: sending stop signal for device class %s", class);
                pthread_cond_signal(&ctx->cond);
            }
        }
        hashMapIteratorDestroy(iterator);
    }
    else
    {
        icLinkedListIterator *iterator = linkedListIteratorCreate(deviceClasses);
        while (linkedListIteratorHasNext(iterator))
        {
            char *item = (char *) linkedListIteratorGetNext(iterator);

            icLogDebug(LOG_TAG, "deviceServiceDiscoverStop: stopping discovery for device class %s", item);
            discoverDeviceClassContext *ctx =
                (discoverDeviceClassContext *) hashMapGet(activeDiscoveries, item, (uint16_t) (strlen(item) + 1));
            if (ctx != NULL)
            {
                pthread_cond_signal(&ctx->cond);
            }
        }
        linkedListIteratorDestroy(iterator);
    }

    mutexUnlock(&discoveryControlMutex);

    // The event will get sent when the discovery actually stops

    return true;
}

#ifdef BARTON_CONFIG_MATTER
struct OnboardMatterDeviceArgs
{
    union
    {
        char *setupPayload;
        uint64_t nodeId;
    };

    uint16_t timeoutSeconds;
};

struct commissionMatterDeviceArgs
{
    char *setupPayload;
    uint16_t timeoutSeconds;
};

static void *commissionMatterDeviceFunc(void *args)
{
    struct commissionMatterDeviceArgs *cmda = (struct commissionMatterDeviceArgs *) args;

    matterSubsystemCommissionDevice(cmda->setupPayload, cmda->timeoutSeconds);

    free(cmda->setupPayload);
    free(cmda);
    return NULL;
}

static void *pairMatterDeviceFunc(void *args)
{
    struct OnboardMatterDeviceArgs *cmda = (struct OnboardMatterDeviceArgs *) args;
    matterSubsystemPairDevice(cmda->nodeId, cmda->timeoutSeconds);
    free(cmda);

    return NULL;
}
#endif

bool deviceServiceCommissionDevice(const char *setupPayload, uint16_t timeoutSeconds)
{
    bool result = false;

    // for now, this is a Matter only operation done in the background
#ifdef BARTON_CONFIG_MATTER
    struct commissionMatterDeviceArgs *args = calloc(1, sizeof(*args));
    args->setupPayload = strdup(setupPayload);
    args->timeoutSeconds = timeoutSeconds;

    result = createDetachedThread(commissionMatterDeviceFunc, args, "MatterCommDev");
    if (!result)
    {
        icLogError(LOG_TAG, "Unable to create matter commissioning thread");
        free(args->setupPayload);
        free(args);
    }
#endif

    return result;
}

bool deviceServiceAddMatterDevice(uint64_t nodeId, uint16_t timeoutSeconds)
{
    bool result = false;
    // Since we don’t block Matter devices with the DDL, this requirement is only here to ensure we have a chance to
    // customize device configuration at pairing time
    if (deviceDescriptorsListIsReady() == false)
    {
        icLogWarn(LOG_TAG, "add matter device called with allowlist in bad state");
        return false;
    }

#ifdef BARTON_CONFIG_MATTER
    struct OnboardMatterDeviceArgs *args = calloc(1, sizeof(*args));
    args->nodeId = nodeId;
    args->timeoutSeconds = timeoutSeconds;

    result = createDetachedThread(pairMatterDeviceFunc, args, "MatterPairDev");
    if (!result)
    {
        icLogError(LOG_TAG, "Unable to create matter pairing thread");
        free(args);
    }
#endif

    return result;
}

bool deviceServiceOpenCommissioningWindow(const char *nodeId, uint16_t timeoutSeconds, char **setupCode, char **qrCode)
{
    bool result = false;

#ifdef BARTON_CONFIG_MATTER
    result = matterSubsystemOpenCommissioningWindow(nodeId, timeoutSeconds, setupCode, qrCode);
#endif

    return result;
}

bool deviceServiceIsDiscoveryActive()
{
    bool result;
    mutexLock(&discoveryControlMutex);
    result = hashMapCount(activeDiscoveries) > 0;
    mutexUnlock(&discoveryControlMutex);
    return result;
}

bool deviceServiceIsInRecoveryMode()
{
    bool retval = false;
    mutexLock(&discoveryControlMutex);
    icHashMapIterator *iterator = hashMapIteratorCreate(activeDiscoveries);
    if (iterator != NULL)
    {
        while (hashMapIteratorHasNext(iterator) == true)
        {
            void *mapKey;
            void *mapVal;
            uint16_t mapKeyLen = 0;
            if (hashMapIteratorGetNext(iterator, &mapKey, &mapKeyLen, &mapVal) == true)
            {
                discoverDeviceClassContext *ddcCtx = (discoverDeviceClassContext *) mapVal;
                if (ddcCtx != NULL)
                {
                    if (ddcCtx->findOrphanedDevices == true)
                    {
                        retval = true;
                        break;
                    }
                }
            }
        }
        hashMapIteratorDestroy(iterator);
    }
    mutexUnlock(&discoveryControlMutex);
    return retval;
}

bool deviceServiceRemoveDevice(const char *uuid)
{
    bool result = false;

    // Nothing is removed once shutdown has begun: the driver, the event producer and the database are being torn down.
    if (deviceServiceIsShuttingDown() == true)
    {
        icLogWarn(LOG_TAG, "Not removing device %s: the service is stopping", stringCoalesce(uuid));

        return false;
    }

    icDevice *device = jsonDatabaseGetDeviceById(uuid);

    if (device != NULL)
    {
        // Any device (especially sleepy devices) may still have a pending reconfiguration operation
        // that needs to be waited on or canceled before we can safely remove it. Refuse new ones until the removal is
        // over.
        BeginDeviceRemoval(uuid);
        waitForOrCancelPendingReconfiguration(uuid);

        // Shutdown may have begun since the check above (for example while this waited for a reconfiguration); don't
        // then delete the device, tell its driver and send device-removed while those are torn down.
        if (deviceServiceIsShuttingDown() == true)
        {
            icLogWarn(LOG_TAG, "Not removing device %s: the service is stopping", uuid);
            EndDeviceRemoval(uuid, false);
            deviceDestroy(device);

            return false;
        }

        if (jsonDatabaseRemoveDeviceById(uuid) == false)
        {
            icLogError(LOG_TAG, "Failed to remove device %s", uuid);
            EndDeviceRemoval(uuid, false);
            deviceDestroy(device);
            return false;
        }

        icLinkedListIterator *iterator = linkedListIteratorCreate(device->endpoints);
        while (linkedListIteratorHasNext(iterator))
        {
            icDeviceEndpoint *endpoint = (icDeviceEndpoint *) linkedListIteratorGetNext(iterator);
            if (endpoint != NULL && endpoint->enabled == true)
            {
                sendEndpointRemovedEvent(endpoint, device->deviceClass, true);
            }
        }
        linkedListIteratorDestroy(iterator);

        DeviceDriver *driver = deviceDriverManagerGetDeviceDriver(device->managingDeviceDriver);
        if (driver != NULL && driver->deviceRemoved != NULL)
        {
            driver->deviceRemoved(driver->callbackContext, device);
        }

        sendDeviceRemovedEvent(device->uuid, device->deviceClass);

        EndDeviceRemoval(uuid, true);
        deviceDestroy(device);

        result = true;
    }
    else if (uuid != NULL)
    {
        // It may currently be being added. Add the uuid to the toRemove list
        icLogDebug(LOG_TAG, "Device %s not created yet, marking for removal", uuid);
        pthread_mutex_lock(&markedForRemovalMutex);
        char *key = strdup(uuid);
        uint16_t keyLen = (uint16_t) strlen(key) + 1;
        int *val = calloc(1, sizeof(int)); // Not used
        hashMapPut(markedForRemoval, key, keyLen, val);
        pthread_mutex_unlock(&markedForRemovalMutex);
        result = true;
    }

    return result;
}

/*
 * Checks if provided uri of endpoint/resource/metadata is accessible i.e. resolves to an
 * endpoint that has not been disabled.
 */
static bool deviceServiceIsUriAccessible(const char *uri)
{
    bool retVal = false;

    if (uri == NULL)
    {
        icLogWarn(LOG_TAG, "%s: invalid argument", __FUNCTION__);
        return retVal;
    }

    if ((retVal = jsonDatabaseIsUriAccessible(uri)) == false)
    {
        icLogTrace(LOG_TAG, "%s: URI %s is not accessible", __FUNCTION__, uri);
    }

    return retVal;
}

icDeviceResource *deviceServiceGetResourceByUri(const char *uri)
{
    icDeviceResource *result = NULL;

    if (uri == NULL)
    {
        icLogError(LOG_TAG, "%s: invalid arguments", __FUNCTION__);
        return NULL;
    }

    if (deviceServiceIsUriAccessible(uri) == false)
    {
        icLogWarn(LOG_TAG, "%s: resource %s is not accessible", __FUNCTION__, uri);
        return NULL;
    }

    result = jsonDatabaseGetResourceByUri(uri);
    if (result == NULL)
    {
        // if this uri was for an endpoint resource, try again on the root device to support a sort of inheritance
        icDeviceEndpoint *endpoint = jsonDatabaseGetEndpointByUri(uri);
        if (endpoint != NULL)
        {
            icDevice *device = jsonDatabaseGetDeviceById(endpoint->deviceUuid);
            if (device != NULL)
            {
                char *subUri = (char *) (uri + strlen(endpoint->uri));
                char *altUri = (char *) calloc(1, strlen(device->uri) + strlen(subUri) + 1);
                sprintf(altUri, "%s%s", device->uri, subUri);
                result = jsonDatabaseGetResourceByUri(altUri);
                free(altUri);
                deviceDestroy(device);
            }

            endpointDestroy(endpoint);
        }
    }

    if (result == NULL)
    {
        icLogError(LOG_TAG, "Could not find resource for URI %s", uri);
        return NULL;
    }

    // go to the driver if we are not supposed to cache it and it is readable.  If it is always
    // cached, then the resource should always have the value.  This means resources should not
    // be created with NULL values, unless the driver is going to populate it on its own later
    if (result->cachingPolicy == CACHING_POLICY_NEVER && result->mode & RESOURCE_MODE_READABLE)
    {
        // gotta go to the device driver
        DeviceDriver *driver = getDeviceDriverForUri(uri);

        if (driver == NULL)
        {
            icLogError(LOG_TAG, "Could not find device driver for URI %s", uri);
            resourceDestroy(result);
            return NULL;
        }
        else if (driver->readResource == NULL)
        {
            icLogError(LOG_TAG, "Device driver for URI %s does not support 'read' operation", uri);
            resourceDestroy(result);
            return NULL;
        }

        char *value = NULL;
        if (driver->readResource(driver->callbackContext, result, &value))
        {
            // free the old value before updating with new
            free(result->value);

            result->value = value;
        }
        else
        {
            // the read failed... dont send stale data back to caller
            resourceDestroy(result);
            result = NULL;
        }
    }

    return result;
}

static bool isUriPattern(const char *uri)
{
    // Right now we only support using * as wildcard
    return strchr(uri, '*') != NULL;
}

static char *createRegexFromPattern(const char *uri)
{
    // Figure out how big the regex will be
    int wildcardChars = 0;
    int i = 0;
    for (; uri[i]; ++i)
    {
        if (uri[i] == '*')
        {
            ++wildcardChars;
        }
    }

    // Build the regex, essentially just replacing * with .*
    char *regexUri = (char *) malloc(i + wildcardChars + 1);
    int j = 0;
    for (i = 0; uri[i]; ++i)
    {
        if (uri[i] == '*')
        {
            regexUri[j++] = '.';
        }
        regexUri[j++] = uri[i];
    }

    regexUri[j] = '\0';

    return regexUri;
}

static bool deviceServiceWriteResourceNoPattern(const char *uri, const char *value)
{
    bool result = false;

    icDeviceResource *resource = jsonDatabaseGetResourceByUri(uri);
    if (resource == NULL)
    {
        // if this uri was for an endpoint resource, try again on the root device to support a sort of inheritance
        icDeviceEndpoint *endpoint = jsonDatabaseGetEndpointByUri(uri);
        if (endpoint != NULL)
        {
            icDevice *device = jsonDatabaseGetDeviceById(endpoint->deviceUuid);
            if (device != NULL)
            {
                char *subUri = (char *) (uri + strlen(endpoint->uri));
                char *altUri = (char *) calloc(1, strlen(device->uri) + strlen(subUri) + 1);
                sprintf(altUri, "%s%s", device->uri, subUri);
                resource = jsonDatabaseGetResourceByUri(altUri);
                free(altUri);
                deviceDestroy(device);
            }

            endpointDestroy(endpoint);
        }
    }

    if (resource == NULL)
    {
        icLogError(LOG_TAG, "Could not find resource for URI %s", uri);
        return false;
    }

    if ((resource->mode & RESOURCE_MODE_WRITEABLE) == 0)
    {
        icLogError(LOG_TAG, "Attempt to alter a non-writable resource (%s) rejected.", uri);
        resourceDestroy(resource);
        return false;
    }

    DeviceDriver *driver = getDeviceDriverForUri(uri);
    if (driver == NULL)
    {
        icLogError(LOG_TAG, "Could not find device driver for URI %s", uri);
    }
    else if (driver->writeResource == NULL)
    {
        icLogError(LOG_TAG, "Device driver for URI %s does not support 'write' operations", uri);
    }
    else
    {
        // The device driver's contract states that they will call us back at updateResource if successful
        //  we save the change there
        result = driver->writeResource(driver->callbackContext, resource, resource->value, value);
    }

    resourceDestroy(resource);

    return result;
}

bool deviceServiceWriteResource(const char *uri, const char *value)
{
    bool result = false;

    if (uri == NULL)
    {
        icLogError(LOG_TAG, "%s: NULL argument passed to function", __FUNCTION__);
        return false;
    }

    // check if we are dealing with pattern and get resource(s) accordingly
    //
    icLinkedList *resources = deviceServiceGetResourcesByUriPatternInternal(uri);
    if (resources != NULL)
    {
        result = true;
        icLinkedListIterator *iter = linkedListIteratorCreate(resources);
        while (linkedListIteratorHasNext(iter) == true)
        {
            icDeviceResource *item = (icDeviceResource *) linkedListIteratorGetNext(iter);
            // iterate over resources uri and check accessibility
            //
            if (deviceServiceIsUriAccessible(item->uri) == true)
            {
                result &= deviceServiceWriteResourceNoPattern(item->uri, value);
            }
            else
            {
                icLogDebug(LOG_TAG, "%s: %s is not accessible", __FUNCTION__, item->uri);
                result = false;
            }
        }
        linkedListIteratorDestroy(iter);
        linkedListDestroy(resources, (linkedListItemFreeFunc) resourceDestroy);
    }

    return result;
}

bool deviceServiceExecuteResource(const char *uri, const char *arg, char **response)
{
    bool result = false;

    if (uri == NULL)
    {
        icLogError(LOG_TAG, "deviceServiceExecuteResource: invalid arguments");
        return false;
    }

    if (deviceServiceIsUriAccessible(uri) == false)
    {
        icLogWarn(LOG_TAG, "%s: resource %s is not accessible", __FUNCTION__, uri);
        return false;
    }

    icDeviceResource *resource = jsonDatabaseGetResourceByUri(uri);
    if (resource == NULL)
    {
        // if this uri was for an endpoint resource, try again on the root device to support a sort of inheritance
        icDeviceEndpoint *endpoint = jsonDatabaseGetEndpointByUri(uri);
        if (endpoint != NULL)
        {
            icDevice *device = jsonDatabaseGetDeviceById(endpoint->deviceUuid);
            if (device != NULL)
            {
                char *subUri = (char *) (uri + strlen(endpoint->uri));
                char *altUri = (char *) calloc(1, strlen(device->uri) + strlen(subUri) + 1);
                sprintf(altUri, "%s%s", device->uri, subUri);
                resource = jsonDatabaseGetResourceByUri(altUri);
                free(altUri);
                deviceDestroy(device);
            }

            endpointDestroy(endpoint);
        }
    }

    if (resource == NULL)
    {
        icLogError(LOG_TAG, "Could not find resource for URI %s", uri);
        return false;
    }

    if ((resource->mode & RESOURCE_MODE_EXECUTABLE) == 0)
    {
        icLogError(LOG_TAG, "Attempt to execute a non-executable resource (%s) rejected.", uri);
        resourceDestroy(resource);
        return false;
    }

    DeviceDriver *driver = getDeviceDriverForUri(uri);
    if (driver == NULL)
    {
        icLogError(LOG_TAG, "Could not find device driver for URI %s", uri);
    }
    else
    {
        if (driver->executeResource != NULL)
        {
            result = driver->executeResource(driver->callbackContext, resource, arg, response);

            if (driver->subsystemName == NULL && result == true)
            {
                // For devices that are not wired up to a subsystem, their dateLastContacted resource will not be
                // updated after successfully executing a resource, so it's done here instead.
                updateDeviceDateLastContacted(resource->deviceUuid);
            }
        }
    }

    resourceDestroy(resource);

    return result;
}

bool deviceServiceChangeResourceMode(const char *uri, uint8_t newMode)
{
    icLogDebug(LOG_TAG, "%s: uri=%s, newMode=%" PRIx8, __FUNCTION__, uri, newMode);

    if (uri == NULL)
    {
        icLogError(LOG_TAG, "%s: invalid arguments", __FUNCTION__);
        return false;
    }

    if (deviceServiceIsUriAccessible(uri) == false)
    {
        icLogWarn(LOG_TAG, "%s: resource %s is not accessible", __FUNCTION__, uri);
        return false;
    }

    icDeviceResource *resource = jsonDatabaseGetResourceByUri(uri);
    if (resource == NULL)
    {
        // if this uri was for an endpoint resource, try again on the root device to support a sort of inheritance
        icDeviceEndpoint *endpoint = jsonDatabaseGetEndpointByUri(uri);
        if (endpoint != NULL)
        {
            icDevice *device = jsonDatabaseGetDeviceById(endpoint->deviceUuid);
            if (device != NULL)
            {
                char *subUri = (char *) (uri + strlen(endpoint->uri));
                char *altUri = (char *) calloc(1, strlen(device->uri) + strlen(subUri) + 1);
                sprintf(altUri, "%s%s", device->uri, subUri);
                resource = jsonDatabaseGetResourceByUri(altUri);
                free(altUri);
                deviceDestroy(device);
            }

            endpointDestroy(endpoint);
        }
    }

    if (resource == NULL)
    {
        icLogError(LOG_TAG, "Could not find resource for URI %s", uri);
        return false;
    }

    // we do not allow removing the sensitive bit
    if ((resource->mode & RESOURCE_MODE_SENSITIVE) && !(newMode & RESOURCE_MODE_SENSITIVE))
    {
        icLogWarn(LOG_TAG, "%s: attempt to remove sensitive mode rejected", __FUNCTION__);
        resource->mode = (newMode | RESOURCE_MODE_SENSITIVE);
    }
    else
    {
        resource->mode = newMode;
    }

    // Only the mode: the stored value is kept, in case it changed (or a reconfiguration replaced the record) since the
    // resource was read.
    if (jsonDatabaseSaveResourceMode(resource) == false)
    {
        // Gone since it was read: the device was removed, or a reconfiguration dropped the resource.
        icLogWarn(LOG_TAG, "%s: %s is no longer stored; its mode was not changed", __FUNCTION__, uri);
        resourceDestroy(resource);

        return false;
    }

    // Sent even if the resource no longer emits events: a change of mode saved after SendResourceChangeEvent()'s last
    // read of the resource is announced only by this event.
    sendResourceUpdatedEvent(resource, NULL);

    resourceDestroy(resource);

    return true;
}

icDeviceEndpoint *deviceServiceGetEndpoint(const char *deviceUuid, const char *endpointId)
{
    icDeviceEndpoint *result = NULL;

    if (deviceUuid != NULL && endpointId != NULL)
    {
        result = jsonDatabaseGetEndpointById(deviceUuid, endpointId);

        if (result != NULL && result->enabled == false)
        {
            // we cant return this endpoint...
            endpointDestroy(result);
            result = NULL;
        }
    }

    return result;
}

static bool getDeviceDescriptorCascadeAddDeleteEndpoints(icDevice *device)
{

    bool retVal = false;
    if (device != NULL)
    {
        scoped_DeviceDescriptor *dd = deviceServiceGetDeviceDescriptorForDevice(device);
        if (dd != NULL)
        {
            retVal = dd->cascadeAddDeleteEndpoints;
        }
    }
    return retVal;
}

bool deviceServiceRemoveEndpointById(const char *deviceUuid, const char *endpointId)
{
    icLogDebug(LOG_TAG, "%s: deviceUuid=%s, endpointId=%s", __FUNCTION__, deviceUuid, endpointId);

    bool result = false;
    AUTO_CLEAN(deviceDestroy__auto) icDevice *device = jsonDatabaseGetDeviceById(deviceUuid);
    AUTO_CLEAN(endpointDestroy__auto) icDeviceEndpoint *endpoint = jsonDatabaseGetEndpointById(deviceUuid, endpointId);

    if (endpoint == NULL || device == NULL)
    {
        icLogError(LOG_TAG,
                   "deviceServiceRemoveEndpointById: device/endpoint not found for deviceId %s and endpointId %s",
                   deviceUuid,
                   endpointId);
        return false;
    }

    if (endpoint->enabled == true)
    {
        bool multiEndpointCascadeDelete = getDeviceDescriptorCascadeAddDeleteEndpoints(device);

        if (multiEndpointCascadeDelete)
        {
            icLogInfo(LOG_TAG, "MultiEndpointUnitDeletion (%s)- removing the whole thing.", endpoint->deviceUuid);
            deviceServiceRemoveDevice(endpoint->deviceUuid);
        }
        else
        {
            endpoint->enabled = false;

            // go ahead and save the change to this endpoint now even though we might drop the entire device below
            jsonDatabaseSaveEndpoint(endpoint);

            // check to see if we have any enabled endpoints left and remove the whole device if not
            bool atLeastOneActiveEndpoint = false;

            icLinkedListIterator *iterator = linkedListIteratorCreate(device->endpoints);
            while (linkedListIteratorHasNext(iterator))
            {
                icDeviceEndpoint *ep = linkedListIteratorGetNext(iterator);
                if (ep->enabled == true && strcmp(ep->id, endpoint->id) != 0) // dont count the one we just disabled
                {
                    atLeastOneActiveEndpoint = true;
                    break;
                }
            }
            linkedListIteratorDestroy(iterator);
            if (atLeastOneActiveEndpoint == false)
            {
                icLogInfo(LOG_TAG,
                          "No more enabled endpoints exist on this device (%s), removing the whole thing.",
                          endpoint->deviceUuid);
                sendEndpointRemovedEvent(endpoint, device->deviceClass, true);
                deviceServiceRemoveDevice(endpoint->deviceUuid);
            }
            else
            {
                // Let the driver know in case it wants to react
                DeviceDriver *driver = deviceDriverManagerGetDeviceDriver(device->managingDeviceDriver);
                if (driver != NULL && driver->endpointDisabled != NULL)
                {
                    driver->endpointDisabled(driver->callbackContext, endpoint);
                }
                sendEndpointRemovedEvent(endpoint, device->deviceClass, false);
            }
        }
        result = true;
    }
    return result;
}

/*
 * Get a device descriptor for a device
 * @param device the device to retrieve the descriptor for
 * @return the device descriptor or NULL if its not found.  Caller is responsible for calling deviceDescriptorFree()
 */
DeviceDescriptor *deviceServiceGetDeviceDescriptorForDevice(icDevice *device)
{
    DeviceDescriptor *dd = NULL;
    icDeviceResource *manufacturer = deviceServiceFindDeviceResourceById(device, COMMON_DEVICE_RESOURCE_MANUFACTURER);
    icDeviceResource *model = deviceServiceFindDeviceResourceById(device, COMMON_DEVICE_RESOURCE_MODEL);
    icDeviceResource *hardwareVersion =
        deviceServiceFindDeviceResourceById(device, COMMON_DEVICE_RESOURCE_HARDWARE_VERSION);
    icDeviceResource *firmwareVersion =
        deviceServiceFindDeviceResourceById(device, COMMON_DEVICE_RESOURCE_FIRMWARE_VERSION);

    if (manufacturer != NULL && model != NULL && firmwareVersion != NULL && hardwareVersion != NULL)
    {
        dd = deviceDescriptorsGet(manufacturer->value, model->value, hardwareVersion->value, firmwareVersion->value);
    }

    return dd;
}

void deviceServiceProcessDeviceDescriptors()
{
    icLogDebug(LOG_TAG, "%s", __FUNCTION__);

    // presume that we are starting out, or just downloaded a new set of device descriptors
    // need to clear out what we had before so that we're forced to re-parse them
    //
    deviceDescriptorsCleanup();

    // also presume that if we're mid-discovery that updating the device descriptors won't
    // necessarily make a previously-rejected device acceptable
    if (deviceServiceIsDiscoveryActive() == false)
    {
        clearRejectedDevices();
        clearPairingFailedDevices();
    }

    // Dont let the device driver manager shutdown while we are processing descriptors
    pthread_mutex_lock(&deviceDriverManagerShutdownMtx);

    icLinkedList *devices = jsonDatabaseGetDevices();
    icLinkedListIterator *iterator = linkedListIteratorCreate(devices);
    while (linkedListIteratorHasNext(iterator))
    {
        icDevice *device = (icDevice *) linkedListIteratorGetNext(iterator);
        DeviceDriver *driver = getDeviceDriverForUri(device->uri);
        if (driver == NULL)
        {
            icLogError(
                LOG_TAG, "deviceServiceProcessDeviceDescriptors: could not find device driver for %s", device->uuid);
            continue;
        }

        if (driver->processDeviceDescriptor == NULL)
        {
            // this driver doesnt support reprocessing device descriptors
            continue;
        }

        DeviceDescriptor *dd = deviceServiceGetDeviceDescriptorForDevice(device);
        if (dd != NULL)
        {
            // forward this descriptor to the device
            // Notice: processDeviceDescriptor doesn't require drivers to
            // update the 'device,' e.g., if metadata changes. Don't count
            // on 'device' being up-to-date after this call.
            driver->processDeviceDescriptor(driver->callbackContext, device, dd);

            deviceDescriptorFree(dd);

            // FIXME: Just do DD metadata -> device metadata here
        }
    }

    /*
     * Metadata updates may have been saved, but not necessarily in the 'device' above.
     * Resetting the global timeout will apply any commFailOverrideSeconds to drivers.
     */

    deviceServiceCommFailSetTimeoutSecs(deviceServiceCommFailGetTimeoutSecs());

    pthread_mutex_unlock(&deviceDriverManagerShutdownMtx);

    // cleanup
    linkedListIteratorDestroy(iterator);
    linkedListDestroy(devices, (linkedListItemFreeFunc) deviceDestroy);
}

/****************** LOW POWER MODE FUNCTIONS ***********************/

/*
 * Tells all of the subsystem to enter LPM
 */
void deviceServiceEnterLowPowerMode()
{
    pthread_mutex_lock(&lowPowerModeMutex);

    // since we are already in LPM just bail,
    // nothing to do
    //
    if (isDeviceServiceInLPM == true)
    {
        pthread_mutex_unlock(&lowPowerModeMutex);
        return;
    }

    // now set our LPM flag to true
    //
    isDeviceServiceInLPM = true;
    pthread_mutex_unlock(&lowPowerModeMutex);

    subsystemManagerEnterLPM();

    deviceServiceNotifySystemPowerEvent(POWER_EVENT_LPM_ENTER);
}

/*
 * Tells all of the subsystem to exit LPM
 */
void deviceServiceExitLowPowerMode()
{
    pthread_mutex_lock(&lowPowerModeMutex);

    // since we are already not in LPM just bail,
    // nothing to do
    //
    if (isDeviceServiceInLPM == false)
    {
        pthread_mutex_unlock(&lowPowerModeMutex);
        return;
    }

    // now set our LPM flag to false
    //
    isDeviceServiceInLPM = false;
    pthread_mutex_unlock(&lowPowerModeMutex);

    subsystemManagerExitLPM();

    deviceServiceNotifySystemPowerEvent(POWER_EVENT_LPM_EXIT);
}

/*
 * Determines if system is in LPM
 */
bool deviceServiceIsInLowPowerMode()
{
    pthread_mutex_lock(&lowPowerModeMutex);
    bool retVal = isDeviceServiceInLPM;
    pthread_mutex_unlock(&lowPowerModeMutex);

    return retVal;
}

char *getCurrentTimestampString()
{
    return stringBuilder("%" PRIu64, getCurrentUnixTimeMillis());
}

void updateDeviceDateLastContacted(const char *deviceUuid)
{
    char *dateBuf = getCurrentTimestampString();

    updateResource(deviceUuid, NULL, COMMON_DEVICE_RESOURCE_DATE_LAST_CONTACTED, dateBuf, NULL);

    free(dateBuf);
}

uint64_t getDeviceDateLastContacted(const char *deviceUuid)
{
    uint64_t result = 0;

    icDeviceResource *resource =
        deviceServiceGetResourceById(deviceUuid, NULL, COMMON_DEVICE_RESOURCE_DATE_LAST_CONTACTED);

    if (resource != NULL)
    {
        result = strtoull(resource->value, NULL, 10);
    }

    return result;
}

/****************** PRIVATE INTERNAL FUNCTIONS ***********************/

/*
 * step 2 of the startup sequence:
 * optional callback notification that occurs when
 * all services are initialized and ready for use.
 * this is triggered by the WATCHDOG_INIT_COMPLETE
 * event.
 */
void allServicesAvailableNotify(void)
{
    icLogDebug(LOG_TAG, "got watchdog event that all services are running");

    // Initialize our device descriptor handling
    //
    deviceServiceDeviceDescriptorsInit(deviceDescriptorsReadyForPairingCallback, descriptorsUpdatedCallback);

    subsystemManagerAllServicesAvailable();
}

// One run of the event loop, shared by the event thread and start/stop. Per run, so a detached thread from an earlier
// run can't mark a later one as exited.
typedef struct
{
    GMainLoop *loop;
    gint exited; // atomic: set by the event thread once its loop has returned
} EventLoopRun;

static void EventLoopRunClear(EventLoopRun *run)
{
    g_main_loop_unref(run->loop);
}

static void EventLoopRunRelease(EventLoopRun *run)
{
    g_atomic_rc_box_release_full(run, (GDestroyNotify) EventLoopRunClear);
}

// MT unsafe: accessed only by the thread starting or stopping the service, which may be the event thread itself (a
// callback on it that stops the service). NULL when no event loop is running.
static EventLoopRun *eventLoopRun;
static pthread_t eventThread;
// On the event thread, the run it is executing; set before it can dispatch anything, so a stop from a callback on it is
// recognized even while startMainLoop() is still returning.
static __thread EventLoopRun *eventThreadRun = NULL;

/**
 * This is run by startMainLoop as the glib global default thread context
 */
static void *glibEventRunner(EventLoopRun *run)
{
    g_return_val_if_fail(run != NULL, NULL);

    g_info("eventLoop start");

    eventThreadRun = run;
    g_main_loop_run(run->loop);
    g_info("eventLoop quit");
    g_atomic_int_set(&run->exited, TRUE);

    EventLoopRunRelease(run);

    return NULL;
}

/**
 * Create a thread to handle the default, global main thread context.
 * This is used to support glib signals (and async callbacks) that are wired to
 * objects constructed on any thread.
 * Because our application framework already has a blocking call in main(), a separate thread is
 * created to house the main loop. All signal and async callbacks are invoked
 * on this thread; do not make blocking calls in those callbacks. Prefer to use
 * GTask or other threading techniques to isolate the main loop from "heavy" operations
 * that would otherwise block it.
 *
 * Additional GMainLoops and thread contexts can be created as necessary to
 * segment async; generally the default is all you need, so avoid creating
 * these message queues for no specific reason.
 *
 * For objects that are naturally confined to a thread for their entire life cycle,
 * those threads may push a default context to pin callbacks to their own main loops. Doing so allows threads
 * to receive specific signals/callbacks for objects constructed within them, instead of signaling the global
 * main context.
 * @see https://developer-old.gnome.org/glib/stable/glib-The-Main-Event-Loop.html
 * @see https://developer-old.gnome.org/glib/stable/glib-The-Main-Event-Loop.html#g-main-context-pusher-new
 * @note Only to be invoked by the thread starting the service
 */
static void startMainLoop(void)
{
    EventLoopRun *run = g_atomic_rc_box_new0(EventLoopRun);
    run->loop = g_main_loop_new(NULL, FALSE);

    // Published before the thread starts: it may dispatch a callback that stops the service before createThread()
    // returns.
    eventLoopRun = run;

    if (createThread(&eventThread, (taskFunc) glibEventRunner, g_atomic_rc_box_acquire(run), "glibEvt") == false)
    {
        // No loop to stop, so stopping doesn't wait for one that never ran.
        icLogError(LOG_TAG, "%s: could not start the event loop thread", __FUNCTION__);
        eventLoopRun = NULL;
        EventLoopRunRelease(run); // the reference the thread would have owned
        EventLoopRunRelease(run);
    }
}

static void stopMainLoop(void)
{
    EventLoopRun *run = g_steal_pointer(&eventLoopRun);

    // Already stopped (the service can be stopped more than once), or the loop never started.
    if (run == NULL)
    {
        return;
    }

    // Stopped from the event thread itself (a callback dispatched on it): its loop is running, so a single quit takes
    // effect once that callback returns. It can't be waited for or joined from here, so let it clean up on its own.
    if (eventThreadRun == run)
    {
        icLogDebug(LOG_TAG, "%s: stopped from the event thread; detaching it", __FUNCTION__);
        g_main_loop_quit(run->loop);
        pthread_detach(pthread_self());
        EventLoopRunRelease(run);

        return;
    }

    // A g_main_loop_quit() issued before the event thread enters g_main_loop_run() is lost (run marks the loop running
    // again), so quit until the thread reports that its loop returned. Quitting directly, rather than from a source,
    // also works when the application iterates the default context itself and could dispatch that source first.
    while (g_atomic_int_get(&run->exited) == FALSE)
    {
        g_main_loop_quit(run->loop);
        g_usleep(EVENT_LOOP_QUIT_POLL_MILLIS * G_TIME_SPAN_MILLISECOND);
    }

    pthread_join(eventThread, NULL);

    EventLoopRunRelease(run);
}

bool deviceServiceInitialize(BCoreClient *service)
{
    g_return_val_if_fail(service != NULL, false);

    g_atomic_int_set(&shuttingDown, FALSE);

    mutexLock(&deviceServiceClientMutex);
    client = g_object_ref(service);
    mutexUnlock(&deviceServiceClientMutex);

    g_autoptr(BCoreInitializeParamsContainer) params = b_core_client_get_initialize_params(service);

    deviceServiceConfigurationStartup(params);

    if (deviceServiceConfigDir == NULL)
    {
        deviceServiceConfigDir = deviceServiceConfigurationGetStorageDir();
    }

#ifdef HAVE_STORAGE_SET_CONFIG_PATH
    storageSetConfigPath(deviceServiceConfigDir);
#endif

    if (!jsonDatabaseInitialize())
    {
        icLogError(LOG_TAG, "Failed to initialize database.");
        return false;
    }

    return true;
}

static void OnCommFailMonitorIntervalPropertyChanged(BCorePropertyProvider *provider,
                                                     const gchar *propertyName,
                                                     const gchar *oldValue,
                                                     const gchar *newValue,
                                                     gpointer userData)
{
    (void) provider;
    (void) oldValue;
    (void) userData;

    if (g_strcmp0(propertyName, COMM_FAIL_MONITOR_INTERVAL_SECS_PROP) != 0)
    {
        return;
    }

    if (newValue == NULL)
    {
        return;
    }

    guint64 secs = g_ascii_strtoull(newValue, NULL, 10);

    if (secs > 0)
    {
        deviceCommunicationWatchdogSetMonitorInterval((uint32_t) secs);
    }
}

// TODO: Document subsys and driver lifecycles, what type of operations are allowed prior to "all drivers starte"
// TODO: Possibly factor out DeviceDriver initialize() functions in favor of self-registration and DeviceDriver
//       callbacks, so DeviceDriver::startup() and DeviceDriver::shutdown() have clearer purpose/consistency.
/**
 * Start up the device service. Drivers and subsystems have a complex lifecycle:
 * 1. Load drivers (driverManagerInitialize) (sync)
 * 2. Init subsystems (sync + async). Subsystems not ready until async readyForDevices callback received
 * 3. Start drivers. This may occur before subsystems are ready for devices. Subsystems MUST be able to support
 *    DeviceDriver::startup immediately after Subsystem::initialize()
 * 4. Async wait for subsystemManager to signal subsystemManagerReadyForDevicesCallback: all drivers started and all
 * subsystem hardware (e.g., Zigbee network) is ready. When there are no subsystems, this is still called after all
 * drivers are started. Once ready for devices, a service status event is emitted to signal clients that they may use
 * devices.
 * 5. Run normal operations (indefinitely)
 * 6. Shutdown subsystems. Subsystems asynchronously become unready
 * 7. Stop device drivers; drivers receive DeviceDriver::shutdown()
 */
bool deviceServiceStart(void)
{
    g_autoptr(BCoreClient) service = NULL;
    mutexLock(&deviceServiceClientMutex);
    service = g_object_ref(client);
    mutexUnlock(&deviceServiceClientMutex);

    deviceEventProducerStartup(service);

    deviceEventHandlerStartup();

    startMainLoop();

    deviceServiceCommFailInit();

    // Allow the watchdog check interval to be modified via property for environments where e.g. devices need
    // a short commFailOverrideSeconds.
    // If this property is not set, then the default 60s interval is unchanged.
    // The signal handler also applies the property when it is written after startup.
    {
        g_autoptr(BCorePropertyProvider) propertyProvider = deviceServiceConfigurationGetPropertyProvider();
        guint32 monitorIntervalSecs =
            b_core_property_provider_get_property_as_uint32(propertyProvider, COMM_FAIL_MONITOR_INTERVAL_SECS_PROP, 0);

        if (monitorIntervalSecs > 0)
        {
            deviceCommunicationWatchdogSetMonitorInterval(monitorIntervalSecs);
        }

        g_signal_connect(propertyProvider,
                         B_CORE_PROPERTY_PROVIDER_SIGNAL_PROPERTY_CHANGED,
                         G_CALLBACK(OnCommFailMonitorIntervalPropertyChanged),
                         NULL);
    }

    deviceStorageMonitorStart();

    if (deviceServiceConfigDir != NULL)
    {
        char *allowlistPath = NULL;
        char *denylistPath = NULL;

        allowlistPath = (char *) calloc(1, strlen(deviceServiceConfigDir) + strlen("/AllowList.xml") + 1);
        if (allowlistPath == NULL)
        {
            icLogError(LOG_TAG, "Failed to allocate allowlistPath");
            return false;
        }
        sprintf(allowlistPath, "%s/AllowList.xml", deviceServiceConfigDir);

        denylistPath = (char *) calloc(1, strlen(deviceServiceConfigDir) + strlen("/DenyList.xml") + 1);
        if (denylistPath == NULL)
        {
            icLogError(LOG_TAG, "Failed to allocate denylistPath");
            free(allowlistPath);
            return false;
        }
        sprintf(denylistPath, "%s/DenyList.xml", deviceServiceConfigDir);

        deviceDescriptorsInit(allowlistPath, denylistPath);

        // Clean up any things that should not be
        deviceServiceScrubDevices();

        free(allowlistPath);
        free(denylistPath);
    }

    activeDiscoveries = hashMapCreate();
    markedForRemoval = hashMapCreate();
    rejected = hashMapCreate();
    failedToPair = hashMapCreate();
    mutexLock(&reconfigurationControlMutex);
    pendingReconfiguration = hashMapCreate();
    finishingReconfigurations = g_ptr_array_new_with_free_func((GDestroyNotify) releaseReconfigureDeviceContext);
    devicesBeingRemoved = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    pendingReconfigurationGauge = observabilityGaugeCreate(
        "device.reconfiguration.pending", "Devices with a pending or in-progress reconfiguration", "1");
    observabilityGaugeRecord(pendingReconfigurationGauge, 0);
    mutexUnlock(&reconfigurationControlMutex);

    if (deviceDriverManagerInitialize() != true)
    {
        return false;
    }

    mutexLock(&deviceInitializerThreadPoolMutex);
    deviceInitializerThreadPool = threadPoolCreate("DevInit", 0, MAX_DEVICE_SYNC_THREADS, MAX_DEVICE_SYNC_QUEUE);
    mutexUnlock(&deviceInitializerThreadPoolMutex);

    subsystemManagerInitialize(subsystemManagerReadyForDevicesCallback);

#ifdef BARTON_CONFIG_ZIGBEE
    // start event tracker
    //

    // FIXME: make this self-init
    initEventTracker();
#endif

    deviceDriverManagerStartDeviceDrivers();

    subsystemManagerAllDriversStarted();

    // The call above can publish readiness on this thread, and a handler of the ready event may stop the service.
    if (deviceServiceIsShuttingDown() == true)
    {
        icLogWarn(LOG_TAG, "%s: stopped while starting", __FUNCTION__);

        return false;
    }

    g_autoptr(BCorePropertyProvider) propertyProvider = deviceServiceConfigurationGetPropertyProvider();
    deviceServiceCommFailSetTimeoutSecs(
        b_core_property_provider_get_property_as_uint32(
            propertyProvider, TOUCHSCREEN_SENSOR_COMMFAIL_TROUBLE_DELAY, DEFAULT_COMM_FAIL_MINS) *
        60);
    return true;
}

void deviceServiceShutdown()
{
    icLogDebug(LOG_TAG, "%s: shutting down", __FUNCTION__);

    // Claimed once: stopping again, or while another stop is in progress, does nothing.
    bool claimed = g_atomic_int_compare_and_exchange(&shuttingDown, FALSE, TRUE);

    if (claimed == false)
    {
        icLogDebug(LOG_TAG, "%s: already stopped or stopping", __FUNCTION__);

        return;
    }

    deviceEventHandlerShutdown();

    deviceStorageMonitorStop();

    // cleanup
    //
    mutexLock(&subsystemsAreReadyMutex);
    subsystemsReadyForDevices = false;
    deviceOperationsReady = false;

    // A startup pass in progress uses drivers and the thread pool; it stops at its next device now that shutdown has
    // begun, so let it finish before tearing those down.
    WaitForStartupPassesLocked();
    mutexUnlock(&subsystemsAreReadyMutex);

    mutexLock(&deviceDescriptorsListLatestMutex);
    isDeviceDescriptorsListReady = false;
    mutexUnlock(&deviceDescriptorsListLatestMutex);

    // cancel any pending reconfiguration tasks and wait for the
    // running ones to complete
    //
    cancelPendingReconfigurationTasks();
    waitForPendingReconfigurationsToComplete();
    mutexLock(&reconfigurationControlMutex);
    hashMapDestroy(pendingReconfiguration, pendingReconfigurationFreeFunc);
    pendingReconfiguration = NULL;
    g_clear_pointer(&finishingReconfigurations, g_ptr_array_unref);
    g_clear_pointer(&devicesBeingRemoved, g_hash_table_unref);
    g_clear_pointer(&pendingReconfigurationGauge, observabilityGaugeRelease);
    mutexUnlock(&reconfigurationControlMutex);

    deviceServiceCommFailShutdown();

    icLogInfo(LOG_TAG, "%s: stopping device synchronization", __FUNCTION__);
    mutexLock(&deviceInitializerThreadPoolMutex);
    icThreadPool *threadPool = g_steal_pointer(&deviceInitializerThreadPool);
    mutexUnlock(&deviceInitializerThreadPoolMutex);
    threadPoolDestroy(threadPool);

    if (deviceServiceConfigDir != NULL)
    {
        free(deviceServiceConfigDir);
        deviceServiceConfigDir = NULL;
    }

    pthread_mutex_lock(&deviceDescriptorProcessorMtx);
    if (deviceDescriptorProcessorTask != 0)
    {
        cancelDelayTask(deviceDescriptorProcessorTask);
        deviceDescriptorProcessorTask = 0;
    }
    pthread_mutex_unlock(&deviceDescriptorProcessorMtx);

    deviceServiceDeviceDescriptorsDestroy();

    shutdownDeviceDriverManager();
    subsystemManagerShutdown();

#ifdef BARTON_CONFIG_ZIGBEE
    // FIXME: obsolete with self-init
    shutDownEventTracker();
#endif

    deviceEventProducerShutdown();

    jsonDatabaseCleanup(true);

    // FIXME: refcount shared objects to cleanly prevent use-after-free

    mutexLock(&discoveryControlMutex);
    hashMapDestroy(activeDiscoveries, standardDoNotFreeHashMapFunc);
    activeDiscoveries = NULL;
    mutexUnlock(&discoveryControlMutex);

    mutexLock(&markedForRemovalMutex);
    hashMapDestroy(markedForRemoval, NULL);
    markedForRemoval = NULL;
    mutexUnlock(&markedForRemovalMutex);

    mutexLock(&rejectedMutex);
    hashMapDestroy(rejected, NULL);
    rejected = NULL;
    mutexUnlock(&rejectedMutex);

    mutexLock(&failedToPairMutex);
    hashMapDestroy(failedToPair, NULL);
    failedToPair = NULL;
    mutexUnlock(&failedToPairMutex);

    stopMainLoop();

    deviceServiceConfigurationShutdown();

    mutexLock(&deviceServiceClientMutex);
    g_clear_object(&client);
    mutexUnlock(&deviceServiceClientMutex);

    icLogDebug(LOG_TAG, "%s: shutdown complete", __FUNCTION__);
}

bool deviceServiceIsShuttingDown(void)
{
    return g_atomic_int_get(&shuttingDown) == TRUE;
}

static bool fetchCommonResourcesInitialValues(icDevice *device,
                                              const char *manufacturer,
                                              const char *model,
                                              const char *hardwareVersion,
                                              const char *firmwareVersion,
                                              icInitialResourceValues *initialResourceValues)
{
    initialResourceValuesPutDeviceValue(initialResourceValues, COMMON_DEVICE_RESOURCE_MANUFACTURER, manufacturer);
    initialResourceValuesPutDeviceValue(initialResourceValues, COMMON_DEVICE_RESOURCE_MODEL, model);
    initialResourceValuesPutDeviceValue(
        initialResourceValues, COMMON_DEVICE_RESOURCE_HARDWARE_VERSION, hardwareVersion);
    initialResourceValuesPutDeviceValue(
        initialResourceValues, COMMON_DEVICE_RESOURCE_FIRMWARE_VERSION, firmwareVersion);
    initialResourceValuesPutDeviceValue(initialResourceValues, COMMON_DEVICE_RESOURCE_FIRMWARE_UPDATE_STATUS, NULL);

    AUTO_CLEAN(free_generic__auto) const char *dateBuf = getCurrentTimestampString();

    initialResourceValuesPutDeviceValue(initialResourceValues, COMMON_DEVICE_RESOURCE_DATE_ADDED, dateBuf);
    initialResourceValuesPutDeviceValue(initialResourceValues, COMMON_DEVICE_RESOURCE_DATE_LAST_CONTACTED, dateBuf);
    initialResourceValuesPutDeviceValue(initialResourceValues, COMMON_DEVICE_RESOURCE_COMM_FAIL, "false");

    return true;
}

static bool addCommonResources(icDevice *device, icInitialResourceValues *initialResourceValues)
{
    bool ok = createDeviceResourceIfAvailable(device,
                                              COMMON_DEVICE_RESOURCE_MANUFACTURER,
                                              initialResourceValues,
                                              RESOURCE_TYPE_STRING,
                                              RESOURCE_MODE_READABLE,
                                              CACHING_POLICY_ALWAYS) != NULL;

    ok &= createDeviceResourceIfAvailable(device,
                                          COMMON_DEVICE_RESOURCE_MODEL,
                                          initialResourceValues,
                                          RESOURCE_TYPE_STRING,
                                          RESOURCE_MODE_READABLE | RESOURCE_MODE_EMIT_EVENTS,
                                          CACHING_POLICY_ALWAYS) != NULL;

    ok &= (createDeviceResourceIfAvailable(device,
                                           COMMON_DEVICE_RESOURCE_HARDWARE_VERSION,
                                           initialResourceValues,
                                           RESOURCE_TYPE_VERSION,
                                           RESOURCE_MODE_READABLE,
                                           CACHING_POLICY_ALWAYS) != NULL);

    ok &= (createDeviceResourceIfAvailable(device,
                                           COMMON_DEVICE_RESOURCE_FIRMWARE_VERSION,
                                           initialResourceValues,
                                           RESOURCE_TYPE_VERSION,
                                           RESOURCE_MODE_READABLE | RESOURCE_MODE_DYNAMIC | RESOURCE_MODE_EMIT_EVENTS,
                                           CACHING_POLICY_ALWAYS) !=
           NULL); // the device driver will update after firmware upgrade

    ok &= (createDeviceResourceIfAvailable(device,
                                           COMMON_DEVICE_RESOURCE_FIRMWARE_UPDATE_STATUS,
                                           initialResourceValues,
                                           RESOURCE_TYPE_FIRMWARE_VERSION_STATUS,
                                           RESOURCE_MODE_READABLE | RESOURCE_MODE_DYNAMIC | RESOURCE_MODE_EMIT_EVENTS,
                                           CACHING_POLICY_ALWAYS) !=
           NULL); // the device driver will update as it detects status about any updates

    ok &= (createDeviceResourceIfAvailable(device,
                                           COMMON_DEVICE_RESOURCE_DATE_ADDED,
                                           initialResourceValues,
                                           RESOURCE_TYPE_DATETIME,
                                           RESOURCE_MODE_READABLE,
                                           CACHING_POLICY_ALWAYS) != NULL);

    ok &=
        (createDeviceResourceIfAvailable(device,
                                         COMMON_DEVICE_RESOURCE_DATE_LAST_CONTACTED,
                                         initialResourceValues,
                                         RESOURCE_TYPE_DATETIME,
                                         RESOURCE_MODE_READABLE | RESOURCE_MODE_DYNAMIC | RESOURCE_MODE_LAZY_SAVE_NEXT,
                                         CACHING_POLICY_ALWAYS) != NULL);

    ok &= (createDeviceResourceIfAvailable(device,
                                           COMMON_DEVICE_RESOURCE_COMM_FAIL,
                                           initialResourceValues,
                                           RESOURCE_TYPE_TROUBLE,
                                           RESOURCE_MODE_READABLE | RESOURCE_MODE_DYNAMIC | RESOURCE_MODE_EMIT_EVENTS,
                                           CACHING_POLICY_ALWAYS) != NULL);

    ok &= (createDeviceResource(device,
                                COMMON_DEVICE_FUNCTION_RESET_TO_FACTORY,
                                NULL,
                                RESOURCE_TYPE_RESET_TO_FACTORY_OPERATION,
                                RESOURCE_MODE_EXECUTABLE,
                                CACHING_POLICY_NEVER) != NULL);

    return ok;
}

/*
 * check the system properties to see if device descriptors are bypassed
 */
static bool isDeviceDescriptorBypassed()
{
    bool retVal = false;

    // get from 'system properties'
    char *flag = NULL;
    if (deviceServiceGetSystemProperty(DEVICE_DESCRIPTOR_BYPASS_SYSTEM_PROP, &flag) == true)
    {
        if (flag != NULL && strcasecmp(flag, "true") == 0)
        {
            retVal = true;
        }
        free(flag);
    }

    return retVal;
}

/*
 * Check the discovery filters with the discovered device values, if it match all the filters then it will proceed for
 * the pairing process.
 */
static bool checkDeviceDiscoveryFilters(icDevice *device, icInitialResourceValues *initialValues)
{
    bool retval = true;

    // FIXME: big lock. ctx should have a refcount.
    LOCK_SCOPE(discoveryControlMutex);

    discoverDeviceClassContext *ctx = (discoverDeviceClassContext *) hashMapGet(
        activeDiscoveries, device->deviceClass, (uint16_t) (strlen(device->deviceClass) + 1));
    if (ctx != NULL && ctx->filters != NULL)
    {
        icLinkedListIterator *deviceFiltersList = linkedListIteratorCreate(ctx->filters);
        while (linkedListIteratorHasNext(deviceFiltersList) == true)
        {
            regex_t uriRegex, valueRegex;
            bool matchFound = false;
            discoveryFilter *filter = (discoveryFilter *) linkedListIteratorGetNext(deviceFiltersList);

            int ret1 = regcomp(&uriRegex, filter->uriPattern, 0);
            int ret2 = regcomp(&valueRegex, filter->valuePattern, 0);
            if ((ret1 == 0) && (ret2 == 0))
            {
                icStringHashMapIterator *deviceResourceList =
                    stringHashMapIteratorCreate((icStringHashMap *) initialValues);
                while (stringHashMapIteratorHasNext(deviceResourceList) == true)
                {
                    char *key;
                    char *value;
                    stringHashMapIteratorGetNext(deviceResourceList, &key, &value);
                    if (key != NULL && value != NULL)
                    {
                        ret1 = regexec(&uriRegex, key, 0, NULL, 0);
                        ret2 = regexec(&valueRegex, value, 0, NULL, 0);
                        if ((ret1 == 0) && (ret2 == 0))
                        {
                            // here we got the matching filter value, so go for the next filter checking.
                            matchFound = true;
                            break;
                        }
                    }
                }
                stringHashMapIteratorDestroy(deviceResourceList);
                if (matchFound == false)
                {
                    retval = false;
                    break;
                }
            }
            else
            {
                icLogDebug(LOG_TAG, "Got invalid regex for searching items %s", filter->uriPattern);

                if (ret1 == 0)
                {
                    regfree(&uriRegex);
                }

                if (ret2 == 0)
                {
                    regfree(&valueRegex);
                }

                retval = false;
                break;
            }
            regfree(&uriRegex);
            regfree(&valueRegex);
        }
        linkedListIteratorDestroy(deviceFiltersList);
    }

    return retval;
}

/*
 * Callback invoked when a device driver finds a device.
 */
bool deviceServiceDeviceFound(DeviceFoundDetails *deviceFoundDetails, bool neverReject)
{
    icLogDebug(LOG_TAG,
               "%s: deviceClass=%s, deviceClassVersion=%u, uuid=%s, manufacturer=%s, model=%s, hardwareVersion=%s, "
               "firmwareVersion=%s",
               __FUNCTION__,
               deviceFoundDetails->deviceClass,
               deviceFoundDetails->deviceClassVersion,
               deviceFoundDetails->deviceUuid,
               deviceFoundDetails->manufacturer,
               deviceFoundDetails->model,
               deviceFoundDetails->hardwareVersion,
               deviceFoundDetails->firmwareVersion);

    char *deviceClass = (char *) deviceFoundDetails->deviceClass;

    bool inRepairMode = false;

    mutexLock(&discoveryControlMutex);

    if (activeDiscoveries != NULL)
    {
        discoverDeviceClassContext *ddcCtx = (discoverDeviceClassContext *) hashMapGet(
            activeDiscoveries, deviceClass, (uint16_t) (strlen(deviceClass) + 1));
        if (ddcCtx != NULL)
        {
            inRepairMode = ddcCtx->findOrphanedDevices;
        }
    }

    mutexUnlock(&discoveryControlMutex);
    if (deviceServiceIsDeviceDenylisted(deviceFoundDetails->deviceUuid) == true)
    {
        icLogWarn(LOG_TAG,
                  "%s: This device's UUID is denylisted!  Rejecting device %s.",
                  __FUNCTION__,
                  deviceFoundDetails->deviceUuid);

        markDeviceRejected(deviceFoundDetails->deviceUuid);
        sendDeviceRejectedEvent(deviceFoundDetails, inRepairMode);

        // tell the device driver that we have rejected this device so it can do any cleanup
        return false;
    }

    bool allowPairing = true;

    // A device has been found.  We now check to see if we will keep or reject it.  If we find a matching device
    //  descriptor, then we keep it.  If we dont find one we will keep it anyway if it is either the XBB battery
    //  backup special device or if device descriptor bypass is enabled (which is used for testing/developement).

    // Attempt to locate the discovered device's descriptor
    AUTO_CLEAN(deviceDescriptorFree__auto)
    DeviceDescriptor *dd = deviceDescriptorsGet(deviceFoundDetails->manufacturer,
                                                deviceFoundDetails->model,
                                                deviceFoundDetails->hardwareVersion,
                                                deviceFoundDetails->firmwareVersion);

    if (dd == NULL)
    {
        if (neverReject)
        {
            icLogDebug(LOG_TAG, "%s: device added with 'neverReject'; allowing device to be paired", __FUNCTION__);
        }
        else if (deviceFoundDetails->deviceMigrator != NULL)
        {
            icLogDebug(LOG_TAG, "%s: device added for migration; allowing device to be paired", __FUNCTION__);
        }
        else if (isDeviceDescriptorBypassed()) // see if the device descriptors are bypassed
        {
            // bypassed, so proceed with the pairing/configuring
            icLogDebug(LOG_TAG, "%s:deviceDescriptorBypass is SET; allowing device to be paired", __FUNCTION__);
        }
        else
        {
            // no device descriptor, no bypass, and not an XBB.  Dont allow pairing
            allowPairing = false;
        }
    }

    if (!allowPairing)
    {
        icLogWarn(LOG_TAG,
                  "%s: No device descriptor found!  Rejecting device %s.",
                  __FUNCTION__,
                  deviceFoundDetails->deviceUuid);

        markDeviceRejected(deviceFoundDetails->deviceUuid);
        sendDeviceRejectedEvent(deviceFoundDetails, inRepairMode);

        // tell the device driver that we have rejected this device so it can do any cleanup
        return false;
    }

    bool pairingSuccessful = true;

    // Create a device instance populated with all required items from the base device class specification
    AUTO_CLEAN(deviceDestroy__auto)
    icDevice *device = createDevice(deviceFoundDetails->deviceUuid,
                                    deviceFoundDetails->deviceClass,
                                    deviceFoundDetails->deviceClassVersion,
                                    deviceFoundDetails->deviceDriver->driverName,
                                    dd);

    ConfigureDeviceFunc configureFunc;
    FetchInitialResourceValuesFunc fetchValuesFunc;
    RegisterResourcesFunc registerFunc;
    DevicePersistedFunc persistedFunc;
    void *ctx;

    bool sendEvents = true;
    if (deviceFoundDetails->deviceMigrator == NULL)
    {
        sendDeviceDiscoveredEvent(deviceFoundDetails, inRepairMode);

        configureFunc = deviceFoundDetails->deviceDriver->configureDevice;
        fetchValuesFunc = deviceFoundDetails->deviceDriver->fetchInitialResourceValues;
        registerFunc = deviceFoundDetails->deviceDriver->registerResources;
        persistedFunc = deviceFoundDetails->deviceDriver->devicePersisted;
        ctx = deviceFoundDetails->deviceDriver->callbackContext;
    }
    else
    {
        configureFunc = deviceFoundDetails->deviceMigrator->configureDevice;
        fetchValuesFunc = deviceFoundDetails->deviceMigrator->fetchInitialResourceValues;
        registerFunc = deviceFoundDetails->deviceMigrator->registerResources;
        persistedFunc = deviceFoundDetails->deviceMigrator->devicePersisted;
        ctx = deviceFoundDetails->deviceMigrator->callbackContext;
        deviceFoundDetails->deviceMigrator->callbackContext->deviceDriver = deviceFoundDetails->deviceDriver;
        sendEvents = false;
    }

    if (sendEvents == true)
    {
        sendDeviceConfigureStartedEvent(deviceFoundDetails->deviceClass, deviceFoundDetails->deviceUuid, inRepairMode);
    }

    uint32_t commFailTimeoutSecs = deviceServiceCommFailGetTimeoutSecs();

    if (dd != NULL)
    {
        const char *commFailTimeoutSecsText =
            deviceDescriptorGetMetadataValue(dd, COMMON_DEVICE_METADATA_COMMFAIL_OVERRIDE_SECS);
        uint64_t tmp;
        g_autoptr(GError) parseError = NULL;

        if (commFailTimeoutSecsText != NULL)
        {
            g_ascii_string_to_unsigned(commFailTimeoutSecsText, 10, 0, UINT32_MAX, &tmp, &parseError);

            if (parseError == NULL)
            {
                commFailTimeoutSecs = tmp;
            }
            else
            {
                icWarn("Unable to parse '%s' metadata for early device '%s' configuration: %s",
                       COMMON_DEVICE_METADATA_COMMFAIL_OVERRIDE_SECS,
                       device->uuid,
                       parseError->message);
            }
        }
    }

    deviceServiceCommFailHintDeviceTimeoutSecs(device, commFailTimeoutSecs);

    // here the device descriptor is used for initial configuration, not necessarily full and normal handling
    if (configureFunc != NULL && configureFunc(ctx, device, dd) == false)
    {
        // Note, parts of the deviceFoundDetails may have be freed by this point. For instance, for cameras, some of the
        // details point to the cameraDevice used in configuration above. If configuration fails, that cameraDevice is
        // cleaned up. So by this point, some of deviceFoundDetails (such as uuid) would have been freed already.
        icLogWarn(LOG_TAG, "%s: %s failed to configure.", __FUNCTION__, device->uuid);

        if (sendEvents == true)
        {
            sendDeviceConfigureFailedEvent(
                deviceFoundDetails->deviceClass, deviceFoundDetails->deviceUuid, inRepairMode);
        }
        pairingSuccessful = false;
    }
    else
    {
        if (sendEvents == true)
        {
            sendDeviceConfigureCompletedEvent(
                deviceFoundDetails->deviceClass, deviceFoundDetails->deviceUuid, inRepairMode);
        }
        icInitialResourceValues *initialValues = initialResourceValuesCreate();

        pairingSuccessful = fetchCommonResourcesInitialValues(device,
                                                              deviceFoundDetails->manufacturer,
                                                              deviceFoundDetails->model,
                                                              deviceFoundDetails->hardwareVersion,
                                                              deviceFoundDetails->firmwareVersion,
                                                              initialValues);

        if (pairingSuccessful && fetchValuesFunc != NULL)
        {
            // populate initial resource values
            pairingSuccessful &= fetchValuesFunc(ctx, device, initialValues);

            if (!pairingSuccessful)
            {
                icLogError(LOG_TAG, "%s: %s failed to fetch common resource values", __FUNCTION__, device->uuid);
            }
        }

        if (pairingSuccessful)
        {
            initialResourcesValuesLogValues(initialValues);

            pairingSuccessful = addCommonResources(device, initialValues);
        }
        else
        {
            icLogError(LOG_TAG, "%s: %s failed to fetch initial resource values", __FUNCTION__, device->uuid);
        }

        if (pairingSuccessful)
        {
            // add driver specific resources
            pairingSuccessful &= registerFunc(ctx, device, initialValues);
        }
        else
        {
            icLogError(LOG_TAG, "%s: %s failed to register common resources", __FUNCTION__, device->uuid);
        }

        if (pairingSuccessful)
        {
            // perform device filters checking operation if provided
            pairingSuccessful = checkDeviceDiscoveryFilters(device, initialValues);
        }
        else
        {
            icLogError(LOG_TAG, "%s: failed to register resources for %s", __FUNCTION__, device->uuid);
        }

        initialResourceValuesDestroy(initialValues);

        // after everything is all ready, let regular device descriptor processing take place
        if (pairingSuccessful)
        {
            if (deviceFoundDetails->deviceDriver->processDeviceDescriptor != NULL && dd != NULL)
            {
                pairingSuccessful &= deviceFoundDetails->deviceDriver->processDeviceDescriptor(
                    deviceFoundDetails->deviceDriver->callbackContext, device, dd);
            }
        }
        else
        {
            icLogError(LOG_TAG, "%s: failed to match device discovery filters for %s", __FUNCTION__, device->uuid);
        }
    }

    if (pairingSuccessful)
    {
        // Before we send the discovery complete event, let's do a final check to see if this device has been marked for
        //  removal
        pthread_mutex_lock(&markedForRemovalMutex);
        bool marked = hashMapDelete(markedForRemoval, device->uuid, (uint16_t) strlen(device->uuid) + 1, NULL);
        pthread_mutex_unlock(&markedForRemovalMutex);

        if (marked == true)
        {
            icLogDebug(LOG_TAG, "Device marked for removal before finishing setup. Not adding...");
            pairingSuccessful = false;
        }
    }

    if (pairingSuccessful)
    {
        // perform any processing to make this device real and accessible now that the device driver is done
        pairingSuccessful = finalizeNewDevice(device, sendEvents, inRepairMode);
    }

    // Finally, if we made it here and are still successful, let everyone know.
    if (pairingSuccessful)
    {
        if (sendEvents)
        {
            // Signal that we finished discovering the device including all its endpoints
            sendDeviceDiscoveryCompletedEvent(device, inRepairMode);
        }

        if (persistedFunc != NULL && inRepairMode == false)
        {
            persistedFunc(ctx, device);
        }

        deviceServiceCommFailSetDeviceTimeoutSecs(device, deviceServiceCommFailGetTimeoutSecs());
    }
    else
    {
        // We need to make sure the managing driver is told to remove any persistent models of the device that they
        // may have (for instance, cameras). Otherwise, they may never be made accessible again in the current process
        // if the driver thinks it already has discovered the device.
        if (deviceFoundDetails->deviceMigrator == NULL && deviceFoundDetails->deviceDriver->deviceRemoved != NULL)
        {
            deviceFoundDetails->deviceDriver->deviceRemoved(deviceFoundDetails->deviceDriver->callbackContext, device);
        }

        if (sendEvents)
        {
            sendDeviceDiscoveryFailedEvent(deviceFoundDetails, inRepairMode);
        }

        markDevicePairingFailed(deviceFoundDetails->deviceUuid);
    }

    return pairingSuccessful;
}

static void setUriOnResource(const char *baseUri, icDeviceResource *resource)
{
    // base uri + "/r/" + id + \0
    free(resource->uri);
    resource->uri = stringBuilder("%s/r/%s", baseUri, resource->id);

    icLogDebug(LOG_TAG, "Created URI: %s", resource->uri);
}

static void setUrisOnResources(const char *baseUri, icLinkedList *resources)
{
    icLinkedListIterator *iterator = linkedListIteratorCreate(resources);
    while (linkedListIteratorHasNext(iterator))
    {
        icDeviceResource *resource = (icDeviceResource *) linkedListIteratorGetNext(iterator);
        setUriOnResource(baseUri, resource);
    }
    linkedListIteratorDestroy(iterator);
}

static void setUris(icDevice *device)
{
    //  "/" + uuid + \0
    device->uri = (char *) malloc(1 + strlen(device->uuid) + 1);
    sprintf(device->uri, "/%s", device->uuid);

    icLogDebug(LOG_TAG, "Created URI: %s", device->uri);

    setUrisOnResources(device->uri, device->resources);

    icLinkedListIterator *iterator = linkedListIteratorCreate(device->endpoints);
    while (linkedListIteratorHasNext(iterator))
    {
        icDeviceEndpoint *endpoint = (icDeviceEndpoint *) linkedListIteratorGetNext(iterator);

        endpoint->uri = endpointUriCreate(device->uuid, endpoint->id);

        icLogDebug(LOG_TAG, "Created URI: %s", endpoint->uri);
        setUrisOnResources(endpoint->uri, endpoint->resources);
    }
    linkedListIteratorDestroy(iterator);
}

static bool finalizeNewDevice(icDevice *device, bool sendEvents, bool inRepairMode)
{
    bool result = true;

    if (device == NULL)
    {
        icLogError(LOG_TAG, "deviceConfigured: NULL device!");
        return false;
    }

    // populate URIs on the device's tree
    setUris(device);

    // if this device has the timezone resource, set it now
    icDeviceResource *tzResource = deviceServiceFindDeviceResourceById(device, COMMON_DEVICE_RESOURCE_TIMEZONE);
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

    if (inRepairMode == true)
    {
        // There can be device data (resources & metadata) which may have changed before device is recovered,
        // let everyone know about it.
        result &= updateDataOfRecoveredDevice(device);
    }
    else
    {
        result &= jsonDatabaseAddDevice(device);
    }

    icLogDebug(LOG_TAG, "device finalized:");
    devicePrint(device, "");

    if (sendEvents == true)
    {
        if (inRepairMode == false)
        {
            sendDeviceAddedEvent(device->uuid);

            icLinkedListIterator *iterator = linkedListIteratorCreate(device->endpoints);
            while (linkedListIteratorHasNext(iterator))
            {
                icDeviceEndpoint *endpoint = (icDeviceEndpoint *) linkedListIteratorGetNext(iterator);
                if (endpoint->enabled == true)
                {
                    sendEndpointAddedEvent(endpoint, device->deviceClass);
                }
            }
            linkedListIteratorDestroy(iterator);
        }
        else
        {
            sendDeviceRecoveredEvent(device->uuid);
        }
    }

    return result;
}

// the endpoint must have already been added to the icDevice
void deviceServiceAddEndpoint(icDevice *device, icDeviceEndpoint *endpoint)
{
    if (device == NULL || endpoint == NULL)
    {
        icLogError(LOG_TAG, "%s: invalid arguments", __FUNCTION__);
        return;
    }

    endpoint->uri = endpointUriCreate(device->uuid, endpoint->id);
    icLogDebug(LOG_TAG, "Created URI: %s", endpoint->uri);
    setUrisOnResources(endpoint->uri, endpoint->resources);
    if (jsonDatabaseAddEndpoint(endpoint) == true)
    {
        if (endpoint->enabled == true)
        {
            sendEndpointAddedEvent(endpoint, device->deviceClass);
        }
    }
}

static bool updateDataOfRecoveredDevice(icDevice *device)
{
    if (device == NULL)
    {
        icLogError(LOG_TAG, "%s: invalid arguments", __FUNCTION__);
        return false;
    }

    // check and update resource values on device
    //
    sbIcLinkedListIterator *dResourceIter = linkedListIteratorCreate(device->resources);
    while (linkedListIteratorHasNext(dResourceIter))
    {
        icDeviceResource *resource = (icDeviceResource *) linkedListIteratorGetNext(dResourceIter);
        updateResource(device->uuid, NULL, resource->id, resource->value, NULL);
    }

    // check and update metadata values on device
    //
    sbIcLinkedListIterator *dMetadataIter = linkedListIteratorCreate(device->metadata);
    while (linkedListIteratorHasNext(dMetadataIter))
    {
        icDeviceMetadata *metadata = (icDeviceMetadata *) linkedListIteratorGetNext(dMetadataIter);
        setMetadata(device->uuid, NULL, metadata->id, metadata->value);
    }

    // check and update resource & metadata values on endpoints
    //
    sbIcLinkedListIterator *dEndpointIter = linkedListIteratorCreate(device->endpoints);
    while (linkedListIteratorHasNext(dEndpointIter))
    {
        icDeviceEndpoint *endpoint = (icDeviceEndpoint *) linkedListIteratorGetNext(dEndpointIter);

        sbIcLinkedListIterator *eResourceIter = linkedListIteratorCreate(endpoint->resources);
        while (linkedListIteratorHasNext(eResourceIter))
        {
            icDeviceResource *resource = (icDeviceResource *) linkedListIteratorGetNext(eResourceIter);
            updateResource(device->uuid, resource->endpointId, resource->id, resource->value, NULL);
        }

        sbIcLinkedListIterator *eMetadataIter = linkedListIteratorCreate(endpoint->metadata);
        while (linkedListIteratorHasNext(eMetadataIter))
        {
            icDeviceMetadata *metadata = (icDeviceMetadata *) linkedListIteratorGetNext(eMetadataIter);
            setMetadata(device->uuid, metadata->endpointId, metadata->id, metadata->value);
        }
    }

    return true;
}

/**
 * Update an endpoint, persist to database and send out events.
 * @param device the device
 * @param endpoint the endpoint
 * @note Currently allows 'enabled' and 'resources' to change
 * FIXME: allow possibly anything to be changed, i.e., just save a valid endpoint
 */
void deviceServiceUpdateEndpoint(icDevice *device, icDeviceEndpoint *endpoint)
{
    if (device == NULL || endpoint == NULL || strcmp(device->uuid, endpoint->deviceUuid) != 0)
    {
        icLogError(LOG_TAG, "%s: invalid arguments", __FUNCTION__);
        return;
    }

    AUTO_CLEAN(endpointDestroy__auto) icDeviceEndpoint *currentEp = jsonDatabaseGetEndpointByUri(endpoint->uri);
    bool wasEnabled = false;

    if (currentEp != NULL)
    {
        wasEnabled = currentEp->enabled;
    }
    else
    {
        icLogError(LOG_TAG, "Device endpoint %s not found!", endpoint->uri);
        return;
    }

    setUrisOnResources(endpoint->uri, endpoint->resources);
    jsonDatabaseSaveEndpoint(endpoint);

    if (wasEnabled == false && endpoint->enabled == true)
    {
        sendEndpointAddedEvent(endpoint, device->deviceClass);
    }
}

// Whether updateResource() stores a reported value of this resource. A value that is never cached but emits events is
// only reported; every other value is stored (including one that is never cached and doesn't emit events).
static bool UpdateResourceStoresValue(const icDeviceResource *resource)
{
    return !(resource->cachingPolicy == CACHING_POLICY_NEVER && (resource->mode & RESOURCE_MODE_EMIT_EVENTS) != 0);
}

// Whether a reconfiguration's change events announce this resource from the stored record: it emits events and its
// stored value is kept current. A value updateResource() only reports isn't, so its events come from the reports.
static bool ResourceGetsChangeEvents(const icDeviceResource *resource)
{
    return (resource->mode & RESOURCE_MODE_EMIT_EVENTS) != 0 && UpdateResourceStoresValue(resource) == true;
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

void updateResource(const char *deviceUuid,
                    const char *endpointId,
                    const char *resourceId,
                    const char *newValue,
                    cJSON *metadata)
{
    RecordResourceUpdateDuringReconfiguration(deviceUuid, endpointId, resourceId, newValue);

    // dont debug print on frequently updated resource ids to preserve log files
    icDeviceResource *resource = deviceServiceGetResourceByIdInternal(deviceUuid, endpointId, resourceId, false);

    if (resource != NULL)
    {
        if (resourceId != NULL && strcmp(COMMON_DEVICE_RESOURCE_DATE_LAST_CONTACTED, resourceId) != 0)
        {
            // Redact the value of sensitive resources (e.g. credentials) so a secret is never logged.
            bool sensitive = (resource->mode & RESOURCE_MODE_SENSITIVE) != 0;
            icLogDebug(LOG_TAG,
                       "%s: deviceUuid=%s, endpointId=%s, resourceId=%s, newValue=%s",
                       __FUNCTION__,
                       deviceUuid,
                       stringCoalesce(endpointId),
                       resourceId,
                       sensitive ? "<redacted>" : stringCoalesce(newValue));
        }

        bool sendEvent = false;

        if (UpdateResourceStoresValue(resource) == false)
        {
            // we cannot compare previous values for non cached resources, so just stuff what we got in it and
            // send the event
            free(resource->value);
            if (newValue != NULL)
            {
                resource->value = strdup(newValue);
            }
            else
            {
                resource->value = NULL;
            }
            sendEvent = true;

            // Writable resources that are never cached have no dateOfLastSync metadata in the devicedb,
            // so we need to manually update the date of last contact.
            updateDeviceDateLastContacted(deviceUuid);
        }
        else
        {
            bool didChange = false;

            if (resource->value != NULL)
            {
                if (newValue == NULL)
                {
                    // from non-null to null
                    didChange = true;
                    free(resource->value);
                    resource->value = NULL;
                }
                else if (strcmp(resource->value, newValue) != 0)
                {
                    didChange = true;
                    free(resource->value);
                    resource->value = strdup(newValue);
                }
            }
            else if (newValue != NULL)
            {
                // changed from null to not null
                didChange = true;

                // TODO: We should only update for resources marked as READABLE
                resource->value = strdup(newValue);
            }

            bool stored = true;

            if (didChange)
            {
                resource->dateOfLastSyncMillis = getCurrentUnixTimeMillis();

                // Only the value and sync time: the stored mode and caching policy are kept, in case a reconfiguration
                // replaced the record since it was read. The database knows how to honor lazy saves.
                stored = jsonDatabaseSaveResourceValue(resource);

                if (stored == false)
                {
                    // Gone since it was read: the device was removed, or a reconfiguration dropped the resource.
                    icLogWarn(
                        LOG_TAG, "%s: %s is no longer stored; not reporting the update", __FUNCTION__, resource->uri);
                }
            }
            else
            {
                // nothing really changed, but we are in sync so let the database deal with that without persisting now
                jsonDatabaseUpdateDateOfLastSyncMillis(resource);
            }

            if (didChange == true && stored == true && (resource->mode & RESOURCE_MODE_EMIT_EVENTS) != 0)
            {
                sendEvent = true;
            }
        }

        if (sendEvent)
        {
            sendResourceUpdatedEvent(resource, metadata);
        }
    }
    else
    {
        icLogError(LOG_TAG,
                   "%s: resource not found for deviceUuid=%s, endpointId=%s, resourceId=%s",
                   __FUNCTION__,
                   stringCoalesce(deviceUuid),
                   stringCoalesce(endpointId),
                   stringCoalesce(resourceId));
    }

    resourceDestroy(resource);
}

void setMetadata(const char *deviceUuid, const char *endpointId, const char *name, const char *value)
{
    icLogDebug(LOG_TAG,
               "%s: deviceUuid=%s, endpointId=%s, name=%s, value=%s",
               __FUNCTION__,
               deviceUuid,
               endpointId,
               name,
               value);

    if (deviceUuid == NULL || name == NULL || value == NULL)
    {
        icLogWarn(LOG_TAG, "%s invalid args", __func__);
        return;
    }

    // first lets get any previous value and compare.  If they are not different, we dont need to do anything.
    //  Note: we cannot store NULL for a metadata item.  A null result from getMetadata means it wasnt set at all.
    AUTO_CLEAN(free_generic__auto) const char *metadataUri = metadataUriCreate(deviceUuid, endpointId, name);
    icDeviceMetadata *metadata = jsonDatabaseGetMetadataByUri(metadataUri);
    bool doSave = false;

    if (metadata != NULL)
    {
        if (strcmp(metadata->value, value) != 0)
        {
            free(metadata->value);
            metadata->value = strdup(value);
            doSave = true;
        }
    }
    else
    {
        metadata = (icDeviceMetadata *) calloc(1, sizeof(icDeviceMetadata));
        metadata->deviceUuid = strdup(deviceUuid);
        if (endpointId != NULL)
        {
            metadata->endpointId = strdup(endpointId);
        }
        metadata->id = strdup(name);
        metadata->value = strdup(value);
        metadata->uri = strdup(metadataUri);

        doSave = true;
    }

    if (doSave)
    {
        jsonDatabaseSaveMetadata(metadata);
        sendMetadataUpdatedEvent(metadata);

        scoped_icDevice *device = jsonDatabaseGetDeviceById(metadata->deviceUuid);

        if (device != NULL)
        {
            DeviceDriver *driver = deviceDriverManagerGetDeviceDriver(device->managingDeviceDriver);

            if (driver != NULL && driver->metadataUpdated != NULL)
            {
                driver->metadataUpdated(driver, device, metadata->id, metadata->value);
            }

            // When commFailOverrideSeconds is written, the running per-device watchdog
            // timer must be reprogrammed immediately — persisting the value alone is not
            // enough. We do this directly here rather than via the metadata-updated GObject
            // signal because subscribing to that signal would require threading BCoreClient
            // through to commFail init and an extra device lookup in the handler, for no
            // behavioral gain: g_signal_emit is synchronous and icDevice* is already in
            // hand here.
            if (strcmp(metadata->id, COMMON_DEVICE_METADATA_COMMFAIL_OVERRIDE_SECS) == 0)
            {
                deviceServiceCommFailSetDeviceTimeoutSecs(device, deviceServiceCommFailGetTimeoutSecs());
            }
        }
    }

    metadataDestroy(metadata);
}

/*
 * Caller frees result
 */
char *getMetadata(const char *deviceUuid, const char *endpointId, const char *name)
{
    char *result = NULL;

    if (deviceUuid == NULL || name == NULL)
    {
        icLogWarn(LOG_TAG, "%s invalid args", __func__);
        return NULL;
    }

    scoped_generic char *uri = metadataUriCreate(deviceUuid, endpointId, name);
    icDeviceMetadata *metadata = jsonDatabaseGetMetadataByUri(uri);

    if (metadata != NULL)
    {
        // we cant return the actual pointer that is stored in our hash map, so we strdup it and the caller must free
        if (metadata->value != NULL)
        {
            result = strdup(metadata->value);
        }

        metadataDestroy(metadata);
    }

    return result;
}

bool deviceServiceRemoveMetadata(const char *deviceUuid, const char *endpointId, const char *name)
{
    bool retVal = false;

    if (deviceUuid == NULL || name == NULL)
    {
        icLogWarn(LOG_TAG, "%s invalid args", __func__);
    }

    scoped_generic char *uri = metadataUriCreate(deviceUuid, endpointId, name);
    retVal = jsonDatabaseRemoveMetadataByUri(uri);
    if (retVal == false)
    {
        icLogDebug(LOG_TAG, "%s failed to remove metadata with uri: %s", __func__, uri);
    }

    return retVal;
}

void setBooleanMetadata(const char *deviceUuid, const char *endpointId, const char *name, bool value)
{
    setMetadata(deviceUuid, endpointId, name, value ? "true" : "false");
}

bool getBooleanMetadata(const char *deviceUuid, const char *endpointId, const char *name)
{
    bool result = false;

    char *value = getMetadata(deviceUuid, endpointId, name);

    if (value != NULL && strcmp(value, "true") == 0)
    {
        result = true;
    }

    free(value);
    return result;
}

void setJsonMetadata(const char *deviceUuid, const char *endpointId, const char *name, cJSON *value)
{
    scoped_generic char *stringvalue = cJSON_Print(value);
    setMetadata(deviceUuid, endpointId, name, (const char *) stringvalue);
}

/*
 * Caller frees result
 */
cJSON *getJsonMetadata(const char *deviceUuid, const char *endpointId, const char *name)
{
    cJSON *result = NULL;

    scoped_generic char *value = getMetadata(deviceUuid, endpointId, name);

    if (value != NULL)
    {
        result = cJSON_Parse((const char *) value);
    }

    return result;
}

icLinkedList *deviceServiceGetDevicesBySubsystem(const char *subsystem)
{
    icLinkedList *result = linkedListCreate();

    icLinkedList *devices = jsonDatabaseGetDevices();
    icLinkedListIterator *iterator = linkedListIteratorCreate(devices);
    while (linkedListIteratorHasNext(iterator))
    {
        icDevice *device = linkedListIteratorGetNext(iterator);
        DeviceDriver *driver = getDeviceDriverForUri(device->uri);
        if (driver != NULL && driver->subsystemName != NULL && strcmp(driver->subsystemName, subsystem) == 0)
        {
            // Take it out of the source list so we can put it in our list
            linkedListIteratorDeleteCurrent(iterator, standardDoNotFreeFunc);
            linkedListAppend(result, device);
        }
    }
    linkedListIteratorDestroy(iterator);
    linkedListDestroy(devices, (linkedListItemFreeFunc) deviceDestroy);

    return result;
}

static DeviceDriver *getDeviceDriverForUri(const char *uri)
{
    DeviceDriver *result = NULL;

    icDevice *device = deviceServiceGetDeviceByUri(uri);
    if (device != NULL)
    {
        result = deviceDriverManagerGetDeviceDriver(device->managingDeviceDriver);
        deviceDestroy(device);
    }
    else
    {
        icLogWarn(LOG_TAG, "getDeviceDriverForUri: did not find device at uri %s", uri);
    }

    return result;
}

bool addNewResource(const char *ownerUri, icDeviceResource *resource)
{
    setUriOnResource(ownerUri, resource);
    return jsonDatabaseAddResource(ownerUri, resource);
}

void deviceServiceSetOtaUpgradeDelay(uint32_t delaySeconds)
{
    icLogDebug(LOG_TAG, "%s", __FUNCTION__);

#ifndef CONFIG_DEBUG_ZITH_CI_TESTS
    subsystemManagerSetOtaUpgradeDelay(delaySeconds);
#endif /* CONFIG_DEBUG_ZITH_CI_TESTS */
}

bool deviceServiceIsReadyForPairing(void)
{
    return deviceDescriptorsListIsReady();
}

bool deviceServiceIsReadyForDeviceOperation(void)
{
    pthread_mutex_lock(&subsystemsAreReadyMutex);
    bool retVal = deviceOperationsReady;
    pthread_mutex_unlock(&subsystemsAreReadyMutex);

    // Shutdown clears deviceOperationsReady only after its first teardown steps; readiness ends when shutdown begins.
    return retVal == true && deviceServiceIsShuttingDown() == false;
}

/****************** PRIVATE INTERNAL FUNCTIONS ***********************/

static bool SubsystemsAreReadyForDevices(void)
{
    pthread_mutex_lock(&subsystemsAreReadyMutex);
    bool retVal = subsystemsReadyForDevices;
    pthread_mutex_unlock(&subsystemsAreReadyMutex);

    return retVal;
}

static bool deviceDescriptorsListIsReady(void)
{
    bool retVal = false;

    // Even if ddl has issues, if system property of "deviceDescriptorBypass" is set to true using "ddl bypass"
    // deviceUtil command, it means to act as if ddl is valid regardless of its state. "ddl bypass" is a
    // dev/debug/troubleshooting mode so that the state of the ddl stuff cannot block discovery/pairing.
    //
    if (isDeviceDescriptorBypassed() == true)
    {
        retVal = true;
    }
    else
    {
        pthread_mutex_lock(&deviceDescriptorsListLatestMutex);
        retVal = isDeviceDescriptorsListReady;
        pthread_mutex_unlock(&deviceDescriptorsListLatestMutex);
    }

    return retVal;
}

static void processDeviceDescriptorsBackgroundTask(void *arg)
{
    icLogDebug(LOG_TAG, "%s", __FUNCTION__);

    pthread_mutex_lock(&deviceDescriptorProcessorMtx);
    deviceDescriptorProcessorTask = 0;
    pthread_mutex_unlock(&deviceDescriptorProcessorMtx);

    deviceServiceProcessDeviceDescriptors();

    icLogDebug(LOG_TAG, "%s done", __FUNCTION__);
}

static void scheduleDeviceDescriptorsProcessingTask(void)
{
    icLogDebug(LOG_TAG, "%s", __func__);
    pthread_mutex_lock(&deviceDescriptorProcessorMtx);
    if (deviceDescriptorProcessorTask == 0)
    {
        delayUnits delayTimeUnits = DELAY_SECS;

        g_autoptr(BCorePropertyProvider) propertyProvider = deviceServiceConfigurationGetPropertyProvider();

        if (b_core_property_provider_get_property_as_bool(propertyProvider, TEST_FASTTIMERS_PROP, false) == true)
        {
            delayTimeUnits = DELAY_MILLIS;
        }

        deviceDescriptorProcessorTask = scheduleDelayTask(
            DEVICE_DESCRIPTOR_PROCESSOR_DELAY_SECS, delayTimeUnits, processDeviceDescriptorsBackgroundTask, NULL);
    }
    pthread_mutex_unlock(&deviceDescriptorProcessorMtx);
}

static void notifyDriversForServiceStatusChange(void)
{
    icLogTrace(LOG_TAG, "%s", __FUNCTION__);

    scoped_DeviceServiceStatus *status = deviceServiceGetStatus();

    scoped_icLinkedListNofree *deviceDrivers = deviceDriverManagerGetDeviceDrivers();
    scoped_icLinkedListIterator *iter = linkedListIteratorCreate(deviceDrivers);

    while (linkedListIteratorHasNext(iter))
    {
        DeviceDriver *driver = (DeviceDriver *) linkedListIteratorGetNext(iter);
        if (driver->serviceStatusChanged != NULL)
        {
            driver->serviceStatusChanged(driver->callbackContext, status);
        }
    }

    icLogTrace(LOG_TAG, "%s done", __FUNCTION__);
}

/*
 * It is called only if device descriptors are ready for pairing devices
 */
static void deviceDescriptorsReadyForPairingCallback(void)
{
    icLogDebug(LOG_TAG, "%s device Descriptors are ready", __FUNCTION__);

    pthread_mutex_lock(&deviceDescriptorsListLatestMutex);
    isDeviceDescriptorsListReady = true;
    pthread_mutex_unlock(&deviceDescriptorsListLatestMutex);

    notifyDriversForServiceStatusChange();
    sendDeviceServiceStatusEvent(DeviceServiceStatusChangedReasonReadyForPairing);
    scheduleDeviceDescriptorsProcessingTask();
}

static void descriptorsUpdatedCallback(void)
{
    icLogDebug(LOG_TAG, "%s", __FUNCTION__);
    scheduleDeviceDescriptorsProcessingTask();
}

static void subsystemManagerReadyForDevicesCallback()
{
    // TODO: Currently, we are handling single subsystem ready case i.e. Zigbee and
    // we are not handling de-initialization case of it. That functionality needs
    // to be extended for multiple subsystems and deviceStatus event is to be adjusted
    // accordingly.
    //

    icLogDebug(LOG_TAG, "Subsystem manager is ready for devices");
    pthread_mutex_lock(&subsystemsAreReadyMutex);
    bool stopping = deviceServiceIsShuttingDown();

    // A subsystem can finish initializing during shutdown; don't undo shutdown's reset of this flag. Otherwise count
    // this callback as in flight, under the same lock shutdown checks it with, so shutdown waits for it.
    if (stopping == false)
    {
        subsystemsReadyForDevices = true;
        readyCallbacksInFlight++;
        readyCallbackDepth++;
    }

    pthread_mutex_unlock(&subsystemsAreReadyMutex);

    if (stopping == true)
    {
        icLogDebug(LOG_TAG, "Shutting down; ignoring subsystems ready for devices");

        return;
    }

    PublishReadinessForDevices();

    pthread_mutex_lock(&subsystemsAreReadyMutex);
    readyCallbacksInFlight--;
    readyCallbackDepth--;
    pthread_cond_broadcast(ReadyCallbacksCond());
    pthread_mutex_unlock(&subsystemsAreReadyMutex);
}

static void PublishReadinessForDevices(void)
{
    // Mark every device needing reconfiguration as pending before readiness is published (to device service status,
    // drivers and the ready event), so their reconfigurations are already pending
    // (deviceServiceIsReconfigurationPending()) by then.
    startDeviceInitialization();

    // Shutdown sets its flag before clearing readiness under this mutex, so readiness is never re-published after it.
    pthread_mutex_lock(&subsystemsAreReadyMutex);
    bool publishReadiness = deviceServiceIsShuttingDown() == false;

    if (publishReadiness == true)
    {
        deviceOperationsReady = true;
    }

    pthread_mutex_unlock(&subsystemsAreReadyMutex);

    if (publishReadiness == false)
    {
        icLogDebug(LOG_TAG, "Shutting down; not publishing readiness for device operation");

        return;
    }

    notifyDriversForServiceStatusChange();
    sendDeviceServiceStatusEvent(DeviceServiceStatusChangedReasonReadyForDeviceOperation);
}

static void InitReadyCallbacksCond(void)
{
    initTimedWaitCond(&readyCallbacksCond);
}

static pthread_cond_t *ReadyCallbacksCond(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;

    pthread_once(&once, InitReadyCallbacksCond);

    return &readyCallbacksCond;
}

// For shutdown, which holds subsystemsAreReadyMutex. Waits for startup passes running on other threads, for up to
// SHUTDOWN_STARTUP_PASS_WAIT_SEC.
static void WaitForStartupPassesLocked(void)
{
    const long timeoutSecs = SHUTDOWN_STARTUP_PASS_WAIT_SEC;
    struct timespec start, now;

    getCurrentTime(&start, supportMonotonic());

    while (IsReadyCallbackRunningElsewhereLocked() == true)
    {
        getCurrentTime(&now, supportMonotonic());

        long elapsedSecs = now.tv_sec - start.tv_sec;

        if (elapsedSecs >= timeoutSecs)
        {
            icWarn("Startup pass still running after %ld seconds; continuing shutdown", timeoutSecs);
            break;
        }

        incrementalCondTimedWait(ReadyCallbacksCond(), &subsystemsAreReadyMutex, (int) (timeoutSecs - elapsedSecs));
    }
}

// Caller holds subsystemsAreReadyMutex.
static bool IsReadyCallbackRunningElsewhereLocked(void)
{
    return readyCallbacksInFlight - readyCallbackDepth > 0;
}

// the time zone changed... notify any devices that have the well-known timezone resource
void timeZoneChanged(const char *timeZone)
{
    icLinkedList *devices = jsonDatabaseGetDevices();
    icLinkedListIterator *iterator = linkedListIteratorCreate(devices);

    while (linkedListIteratorHasNext(iterator))
    {
        icDevice *device = linkedListIteratorGetNext(iterator);
        icDeviceResource *tzResource = deviceServiceFindDeviceResourceById(device, COMMON_DEVICE_RESOURCE_TIMEZONE);

        if (tzResource != NULL)
        {
            deviceServiceWriteResource(tzResource->uri, timeZone);
        }
    }

    linkedListIteratorDestroy(iterator);
    linkedListDestroy(devices, (linkedListItemFreeFunc) deviceDestroy);
}

static void denylistDevice(const char *uuid)
{
    if (stringIsEmpty(uuid) == true)
    {
        icLogError(LOG_TAG, "Uuid is empty ! Nothing to denylist");

        return;
    }

    if (deviceServiceIsDeviceDenylisted(uuid) == true)
    {
        icLogDebug(LOG_TAG, "Device uuid=%s is already in denylist", uuid);
    }
    else
    {
        g_autoptr(BCorePropertyProvider) propertyProvider = deviceServiceConfigurationGetPropertyProvider();
        AUTO_CLEAN(free_generic__auto)
        char *propValue =
            b_core_property_provider_get_property_as_string(propertyProvider, CPE_DENYLISTED_DEVICES_PROPERTY_NAME, "");
        AUTO_CLEAN(cJSON_Delete__auto) cJSON *denylistedDevicesArray = cJSON_Parse(propValue);

        if (cJSON_IsArray(denylistedDevicesArray) == false)
        {
            if (cJSON_IsObject(denylistedDevicesArray) == true)
            {
                cJSON_Delete(denylistedDevicesArray);
            }

            icLogDebug(LOG_TAG, "Invalid denylisted devices array in CPE property, creating new array");
            denylistedDevicesArray = cJSON_CreateArray();
        }

        cJSON_AddItemToArray(denylistedDevicesArray, cJSON_CreateString(uuid));

        AUTO_CLEAN(free_generic__auto) char *newPropValue = cJSON_PrintUnformatted(denylistedDevicesArray);
        b_core_property_provider_set_property_string(
            propertyProvider, CPE_DENYLISTED_DEVICES_PROPERTY_NAME, newPropValue);

        icLogDebug(LOG_TAG, "Device uuid=%s is now added to denylist", uuid);
    }
}

bool deviceServiceIsDeviceDenylisted(const char *uuid)
{
    bool retVal = false;

    g_autoptr(BCorePropertyProvider) propertyProvider = deviceServiceConfigurationGetPropertyProvider();
    AUTO_CLEAN(free_generic__auto)
    char *denylistedDevices =
        b_core_property_provider_get_property_as_string(propertyProvider, CPE_DENYLISTED_DEVICES_PROPERTY_NAME, "");

    if (stringIsEmpty(denylistedDevices) == false)
    {
        AUTO_CLEAN(cJSON_Delete__auto) cJSON *denylistedDevicesArray = cJSON_Parse(denylistedDevices);

        if (cJSON_IsArray(denylistedDevicesArray) == true)
        {
            cJSON *denylistedDeviceElem = NULL;
            cJSON_ArrayForEach(denylistedDeviceElem, denylistedDevicesArray)
            {
                if (cJSON_IsString(denylistedDeviceElem))
                {
                    char *denylistedDevice = cJSON_GetStringValue(denylistedDeviceElem);

                    icLogDebug(LOG_TAG, "Device uuid=%s is denylisted. Matching with uuid=%s", denylistedDevice, uuid);

                    if (stringCompare(uuid, denylistedDevice, true) == 0)
                    {
                        retVal = true;
                        break;
                    }
                }
            }
        }
    }

    return retVal;
}

// the denylisted devices property passed as function arg... remove a device if already paired
void processDenylistedDevices(const char *propValue)
{
    if (stringIsEmpty(propValue) == false)
    {
        AUTO_CLEAN(cJSON_Delete__auto) cJSON *denylistedDevicesArray = cJSON_Parse(propValue);

        if (cJSON_IsArray(denylistedDevicesArray) == true)
        {
            cJSON *denylistedDeviceElem = NULL;
            cJSON_ArrayForEach(denylistedDeviceElem, denylistedDevicesArray)
            {
                if (cJSON_IsString(denylistedDeviceElem))
                {
                    char *denylistedDevice = cJSON_GetStringValue(denylistedDeviceElem);

                    icLogDebug(LOG_TAG, "Deleting device uuid=%s because it is denylisted", denylistedDevice);
                    deviceServiceRemoveDevice(denylistedDevice);
                }
            }
        }
    }
}

static void *discoveryMonitorThreadProc(void *arg)
{
    discoverDeviceClassContext *ctx = (discoverDeviceClassContext *) arg;

    RcDriverList *startedDriversList = ctx->startedDrivers;
    icLinkedList *startedDeviceDrivers = startedDriversList ? startedDriversList->drivers : NULL;
    bool atLeastOneStarted = (startedDeviceDrivers != NULL && linkedListCount(startedDeviceDrivers) > 0);

    if (atLeastOneStarted)
    {
        pthread_mutex_lock(&ctx->mtx);
        if (ctx->timeoutSeconds > 0)
        {
            icLogDebug(LOG_TAG,
                       "discoveryMonitorThreadProc: waiting %d seconds to auto stop discovery/recovery of %s",
                       ctx->timeoutSeconds,
                       ctx->deviceClass);
            incrementalCondTimedWait(&ctx->cond, &ctx->mtx, ctx->timeoutSeconds);
        }
        else
        {
            icLogDebug(LOG_TAG,
                       "discoveryMonitorThreadProc: waiting for explicit stop discovery/recovery of %s",
                       ctx->deviceClass);
            // TODO switch this over to timedWait library
            pthread_cond_wait(&ctx->cond, &ctx->mtx);
        }
        pthread_mutex_unlock(&ctx->mtx);

        icLogInfo(LOG_TAG, "discoveryMonitorThreadProc: stopping discovery/recovery of %s", ctx->deviceClass);

        // stop discovery
        icLinkedListIterator *iterator = linkedListIteratorCreate(startedDeviceDrivers);
        while (linkedListIteratorHasNext(iterator))
        {
            DeviceDriver *driver = (DeviceDriver *) linkedListIteratorGetNext(iterator);
            driver->stopDiscoveringDevices(driver->callbackContext, ctx->deviceClass);
        }
        linkedListIteratorDestroy(iterator);

        clearRejectedDevices();
        clearPairingFailedDevices();
        if (ctx->findOrphanedDevices)
        {
            sendRecoveryStoppedEvent(ctx->deviceClass);
        }
        else
        {
            sendDiscoveryStoppedEvent(ctx->deviceClass);
        }
    }

    mutexLock(&discoveryControlMutex);

    if (activeDiscoveries != NULL)
    {
        hashMapDelete(activeDiscoveries,
                      ctx->deviceClass,
                      (uint16_t) (strlen(ctx->deviceClass) + 1),
                      standardDoNotFreeHashMapFunc);
    }

    mutexUnlock(&discoveryControlMutex);

    rc_driver_list_unref(startedDriversList);
    pthread_mutex_destroy(&ctx->mtx);
    pthread_cond_destroy(&ctx->cond);
    linkedListDestroy(ctx->filters, destroyDiscoveryFilterFromList);
    free(ctx->deviceClass);
    free(ctx);

    return NULL;
}

static discoverDeviceClassContext *startDiscoveryMonitorForDeviceClass(const char *deviceClass,
                                                                       icLinkedList *filters,
                                                                       uint16_t timeoutSeconds,
                                                                       bool findOrphanedDevices,
                                                                       RcDriverList *startedDrivers)
{
    icDebug("%s for %d seconds", deviceClass, timeoutSeconds);

    discoverDeviceClassContext *ctx = (discoverDeviceClassContext *) calloc(1, sizeof(discoverDeviceClassContext));

    ctx->useMonotonic = true;
    initTimedWaitCond(&ctx->cond);

    pthread_mutex_init(&ctx->mtx, NULL);
    ctx->timeoutSeconds = timeoutSeconds;
    ctx->deviceClass = strdup(deviceClass);
    ctx->findOrphanedDevices = findOrphanedDevices;
    ctx->startedDrivers = startedDrivers; // Holds a reference (already +1 from caller)
    if (filters != NULL)
    {
        ctx->filters = linkedListDeepClone(filters, cloneDiscoveryFilterItems, NULL);
    }

    char *name = stringBuilder("discoverDC:%s", deviceClass);
    createDetachedThread(discoveryMonitorThreadProc, ctx, name);
    free(name);

    return ctx;
}

/* return a portion of a URI.  If uri = /3908023984/ep/3/m/test and numSlashes is 3 then
 * we return /3908023984/ep/3
 */
static char *getPartialUri(const char *uri, int numSlashes)
{
    if (uri == NULL)
    {
        return NULL;
    }

    char *result = strdup(uri);
    char *tmp = result;
    int slashCount = 0;
    while (*tmp != '\0')
    {
        if (*tmp == '/')
        {
            if (slashCount++ == numSlashes)
            {
                *tmp = '\0';
                break;
            }
        }

        tmp++;
    }

    return result;
}

static icDeviceEndpoint *FindEndpointInDevice(const icDevice *device, const char *endpointId)
{
    sbIcLinkedListIterator *it = linkedListIteratorCreate(device->endpoints);

    while (linkedListIteratorHasNext(it) == true)
    {
        icDeviceEndpoint *endpoint = linkedListIteratorGetNext(it);

        if (stringCompare(endpoint->id, endpointId, false) == 0)
        {
            return endpoint;
        }
    }

    return NULL;
}

static icDeviceResource *FindResourceInList(icLinkedList *resources, const char *resourceId)
{
    sbIcLinkedListIterator *it = linkedListIteratorCreate(resources);

    while (linkedListIteratorHasNext(it) == true)
    {
        icDeviceResource *resource = linkedListIteratorGetNext(it);

        if (stringCompare(resource->id, resourceId, false) == 0)
        {
            return resource;
        }
    }

    return NULL;
}

// strdupOpt() that aborts if memory runs out, so a copy is never silently NULL (fail-stop, as the reconfiguration's
// other copies are).
static char *StrdupOptOrAbort(const char *value)
{
    char *copy = strdupOpt(value);

    if (value != NULL && copy == NULL)
    {
        icLogError(LOG_TAG, "%s: out of memory", __func__);
        abort();
    }

    return copy;
}

static void SetResourceValue(icDeviceResource *resource, const char *value, uint64_t dateOfLastSyncMillis)
{
    free(resource->value);
    resource->value = StrdupOptOrAbort(value);
    resource->dateOfLastSyncMillis = dateOfLastSyncMillis;
}

// Copies a metadata list, leaving out the item named skipId if it isn't NULL. Running out of memory stops the process
// (metadataClone() and this function abort; BartonCommon's list node allocation is unchecked and crashes instead)
// rather than leaving the copy partial.
static icLinkedList *CopyMetadataList(icLinkedList *metadata, const char *skipId)
{
    icLinkedList *copy = linkedListCreate();

    if (copy == NULL)
    {
        icLogError(LOG_TAG, "%s: out of memory", __func__);
        abort();
    }

    sbIcLinkedListIterator *it = linkedListIteratorCreate(metadata);

    while (linkedListIteratorHasNext(it) == true)
    {
        const icDeviceMetadata *item = linkedListIteratorGetNext(it);

        if (skipId != NULL && stringCompare(item->id, skipId, false) == 0)
        {
            continue;
        }

        linkedListAppend(copy, metadataClone(item));
    }

    return copy;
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

static void reconfigureDeviceTask(void *arg)
{
    g_autoptr(ReconfigureDeviceContext) ctx = arg;
    arg = NULL;

    mutexLock(&reconfigurationControlMutex);
    ctx->runningThread = pthread_self();
    ctx->running = true;
    g_atomic_int_inc(&runningReconfigurations);
    mutexUnlock(&reconfigurationControlMutex);

    RunReconfiguration(ctx);

    mutexLock(&reconfigurationControlMutex);
    ctx->running = false;
    g_atomic_int_add(&runningReconfigurations, -1);
    mutexUnlock(&reconfigurationControlMutex);
}

// The body of reconfigureDeviceTask(); ctx is borrowed from it.
static void RunReconfiguration(ReconfigureDeviceContext *ctx)
{
    bool result = false;

    // holding ctx->mtx only for a short while to avoid dead locks in configureDevice()
    mutexLock(&ctx->mtx);
    scoped_generic char *deviceUuid = strdup(ctx->deviceUuid);
    mutexUnlock(&ctx->mtx);

    // set the metadata if not already set
    setMetadata(deviceUuid, NULL, COMMON_DEVICE_METADATA_RECONFIGURATION_REQUIRED, "true");

    // A handler of the metadata-updated event that setMetadata() sends (on this thread) may have removed the device or
    // stopped the service, neither waiting for this task. Nothing has been rebuilt yet, so finish now as failed,
    // without an event, rather than rely on the lookups below finding nothing after teardown. (This check doesn't see a
    // removal still waiting on another thread.)
    if (IsDeviceGoneOrStopping(deviceUuid) == true)
    {
        icLogInfo(LOG_TAG,
                  "%s: device %s was removed or the service is stopping; not reconfiguring it",
                  __FUNCTION__,
                  deviceUuid);
        FinishReconfiguration(ctx, deviceUuid, NULL, false);

        return;
    }

    DeviceDriver *driver = NULL;
    scoped_icDevice *device = deviceServiceGetDevice(deviceUuid);
    if (device == NULL)
    {
        icError("Failed to get device for uuid: %s", deviceUuid);
    }
    else if ((driver = getDeviceDriverForUri(device->uri)) == NULL)
    {
        icError("Failed to get device driver device uri: %s", device->uri);
    }
    else if (driver->getDeviceClassVersion == NULL)
    {
        icError("device %s needs reconfiguration, but its driver can't report a device class version", deviceUuid);
    }
    else
    {
        // these resources are destroyed when the device is destroyed at the end of this task
        icDeviceResource *manufacturer =
            deviceServiceFindDeviceResourceById(device, COMMON_DEVICE_RESOURCE_MANUFACTURER);
        icDeviceResource *model = deviceServiceFindDeviceResourceById(device, COMMON_DEVICE_RESOURCE_MODEL);
        icDeviceResource *hardwareVersion =
            deviceServiceFindDeviceResourceById(device, COMMON_DEVICE_RESOURCE_HARDWARE_VERSION);
        icDeviceResource *firmwareVersion =
            deviceServiceFindDeviceResourceById(device, COMMON_DEVICE_RESOURCE_FIRMWARE_VERSION);

        if (manufacturer == NULL || model == NULL || firmwareVersion == NULL || hardwareVersion == NULL)
        {
            icError("device %s needs reconfiguration, but its required resources are missing", deviceUuid);
        }
        else
        {
            // Reconfiguration works by creating a new icDevice instance much like how we did when we first
            // discovered it. CommitReconfiguredDevice() then replaces the stored record with it, carrying custom data
            // over from the stored record as it is at that moment.

            uint8_t newDeviceClassVersion = 0;
            if (driver->getDeviceClassVersion(driver->callbackContext, device->deviceClass, &newDeviceClassVersion) ==
                true)
            {
                icInitialResourceValues *initialValues = initialResourceValuesCreate();

                AUTO_CLEAN(deviceDescriptorFree__auto)
                DeviceDescriptor *dd = deviceDescriptorsGet(
                    manufacturer->value, model->value, hardwareVersion->value, firmwareVersion->value);

                // Create a device instance populated with all required items from the base device class specification
                AUTO_CLEAN(deviceDestroy__auto)
                icDevice *newDevice =
                    createDevice(device->uuid, device->deviceClass, newDeviceClassVersion, driver->driverName, dd);

                deviceServiceCommFailHintDeviceTimeoutSecs(newDevice,
                                                           deviceServiceCommFailGetDeviceTimeoutSecs(device));
                // configureDevice() can block for sleepy devices
                if (driver->configureDevice(driver->callbackContext, newDevice, dd) == false)
                {
                    icError("failed to reconfigure device %s", deviceUuid);
                }
                else if (fetchCommonResourcesInitialValues(newDevice,
                                                           manufacturer->value,
                                                           model->value,
                                                           hardwareVersion->value,
                                                           firmwareVersion->value,
                                                           initialValues) == false)
                {
                    icError("failed to fetch common initial resource values for reconfiguration of %s", deviceUuid);
                }
                else if (addCommonResources(newDevice, initialValues) == false)
                {
                    icError("failed to add common resources for reconfiguration of %s", deviceUuid);
                }
                else if (driver->fetchInitialResourceValues != NULL &&
                         driver->fetchInitialResourceValues(driver->callbackContext, newDevice, initialValues) == false)
                {
                    icError("failed to fetch initial resource values for reconfiguration of %s", deviceUuid);
                }
                else if (driver->registerResources(driver->callbackContext, newDevice, initialValues) == false)
                {
                    icError("failed to register resources for reconfiguration of %s", deviceUuid);
                }
                else if (IsDeviceGoneOrStopping(deviceUuid) == true)
                {
                    // Don't replace a record during shutdown, nor try to for a device whose record is gone (removed
                    // from a handler on this thread, or by a removal that gave up waiting for this task). A record
                    // removed after this check is not brought back either: the replace below fails without one.
                    icWarn("device %s was removed or the service is stopping; not persisting its reconfiguration",
                           deviceUuid);
                }
                else
                {
                    icInfo("device %s reconfigured -- persisting.", deviceUuid);

                    // Replace the stored record in one step, carrying custom data over from it and replaying updates
                    // made while this task ran, then tell clients what changed. On failure the stored record is left as
                    // it is.
                    result = CommitReconfiguredDevice(ctx, newDevice);

                    if (result == false)
                    {
                        icError("reconfigured device %s was not committed (see the database log above for why)",
                                deviceUuid);
                    }
                }

                initialResourceValuesDestroy(initialValues);
            }
            else
            {
                icError("failed to get device class version for %s; skipping reconfiguration", deviceUuid);
            }
        }
    }

    FinishReconfiguration(ctx, deviceUuid, device != NULL ? device->deviceClass : NULL, result);
}

/*
 * Completion order matters: the callback runs while the device is still pending, the device then stops being pending
 * (so a listener can query it as soon as it hears the event, and a new reconfiguration can be requested), clients are
 * notified, and only then does the task stop counting as finishing.
 * Removal and shutdown wait for finishing tasks, so they can't emit device-removed or tear down the event producer
 * before the event is sent. Nothing is sent once shutdown has begun, except an event whose sending was already decided
 * when a stop began on another thread (shutdown waits for it), nor for a device whose record no longer exists.
 */
static void
FinishReconfiguration(ReconfigureDeviceContext *ctx, const char *deviceUuid, const char *deviceClass, bool result)
{
    mutexLock(&ctx->mtx);
    ctx->taskHandle = 0;
    mutexUnlock(&ctx->mtx);

    if (ctx->reconfigurationCompleted != NULL)
    {
        ctx->reconfigurationCompleted(result, ctx->deviceUuid);
    }

    BeginFinishingReconfiguration(ctx);

    if (deviceClass != NULL && IsDeviceGoneOrStopping(deviceUuid) == false)
    {
        if (result == true)
        {
            sendDeviceReconfigurationCompletedEvent(deviceClass, deviceUuid);
        }
        else
        {
            sendDeviceReconfigurationFailedEvent(deviceClass, deviceUuid);
        }
    }

    EndFinishingReconfiguration(ctx);
}

bool deviceServiceDeviceNeedsReconfiguring(const char *deviceUuid)
{
    scoped_icDevice *device = deviceServiceGetDevice(deviceUuid);
    if (device == NULL)
    {
        icError("Failed to get device for uuid: %s", deviceUuid);

        return false;
    }

    return DeviceNeedsReconfiguring(device);
}

static bool DeviceNeedsReconfiguring(const icDevice *device)
{
    bool retVal = false;

    DeviceDriver *driver = deviceDriverManagerGetDeviceDriver(device->managingDeviceDriver);

    if (driver == NULL)
    {
        icError("Failed to get device driver for device %s", device->uuid);

        return false;
    }

    // Compare device class versions first
    uint8_t newDeviceClassVersion = 0;
    if (driver->getDeviceClassVersion != NULL &&
        driver->getDeviceClassVersion(driver->callbackContext, device->deviceClass, &newDeviceClassVersion) == true)
    {
        if (device->deviceClassVersion != newDeviceClassVersion)
        {
            icInfo("device %s has different class version than expected (%" PRIu8 " vs %" PRIu8
                   ").  Reconfiguration needed",
                   device->uuid,
                   device->deviceClassVersion,
                   newDeviceClassVersion);
            retVal = true;
        }
    }
    else
    {
        icError("Failed to get device class version for device %s!", device->uuid);
    }

    // If the driver has defined endpoint profile versions, then we have something to check against.
    if (retVal == false && driver->endpointProfileVersions != NULL)
    {
        sbIcLinkedListIterator *endpointsIt = linkedListIteratorCreate(device->endpoints);
        while (linkedListIteratorHasNext(endpointsIt) == true)
        {
            const icDeviceEndpoint *endpoint = linkedListIteratorGetNext(endpointsIt);
            const uint8_t *expectedEndpointProfileVersion =
                hashMapGet(driver->endpointProfileVersions, endpoint->profile, strlen(endpoint->profile) + 1);

            if (expectedEndpointProfileVersion != NULL && endpoint->profileVersion != *expectedEndpointProfileVersion)
            {
                icInfo("device %s has an endpoint with differing %s profile version (%" PRIu8 " vs %" PRIu8 "). "
                       "Reconfiguration needed",
                       device->uuid,
                       endpoint->profile,
                       endpoint->profileVersion,
                       *expectedEndpointProfileVersion);
                retVal = true;
                break;
            }
        }
    }

    if (retVal == false)
    {
        // check the meta data to see if reconfiguration is requied for this device or not
        scoped_generic char *reconfRequired =
            getMetadata(device->uuid, NULL, COMMON_DEVICE_METADATA_RECONFIGURATION_REQUIRED);
        if (stringToBool(reconfRequired))
        {
            icInfo("device has %s metadata set. Reconfiguration needed",
                   COMMON_DEVICE_METADATA_RECONFIGURATION_REQUIRED);
            retVal = true;
        }
    }

    return retVal;
}

static void reconfigurationCompletedCallback(bool result, const char *deviceUuid)
{
    // A failed startup reconfiguration falls back to synchronization. Run here, on the reconfiguration's thread while
    // the device is still pending, so a removal or shutdown waits for it as for the reconfiguration itself rather than
    // overlapping it.
    if (result == false && SubsystemsAreReadyForDevices() == true)
    {
        if (IsDeviceGoneOrStopping(deviceUuid) == true)
        {
            icDebug("device %s was removed or the service is stopping; not synchronizing it", deviceUuid);
        }
        else
        {
            icInfo("startup reconfiguration of device %s failed; synchronizing it instead", deviceUuid);
            g_autofree char *uuid = g_strdup(deviceUuid);
            DeviceSynchronizationTask(uuid);
        }
    }
}

// Shutdown destroys the pool once the service is shutting down, so nothing is queued after that.
static bool QueueDeviceSynchronization(const char *deviceUuid)
{
    bool result = false;

    mutexLock(&deviceInitializerThreadPoolMutex);

    if (deviceInitializerThreadPool != NULL && deviceServiceIsShuttingDown() == false)
    {
        result = threadPoolAddTask(deviceInitializerThreadPool, DeviceSynchronizationTask, strdup(deviceUuid), NULL);
    }

    mutexUnlock(&deviceInitializerThreadPoolMutex);

    return result;
}

// Also the fallback for a failed startup reconfiguration (reconfigurationCompletedCallback()), run inline there.
static void DeviceSynchronizationTask(void *arg)
{
    char *uuid = (char *) arg;

    if (deviceServiceIsShuttingDown())
    {
        icDebug("synchronization cancelled");
        return;
    }

    scoped_icDevice *device = deviceServiceGetDevice(uuid);
    if (device != NULL)
    {
        DeviceDriver *driver = getDeviceDriverForUri(device->uri);
        if (driver != NULL)
        {
            if (driver->synchronizeDevice != NULL)
            {
                driver->synchronizeDevice(driver->callbackContext, device);
            }
        }
        else
        {
            icError("driver for device %s not found", uuid);
        }
    }
    else
    {
        icError("device %s not found", uuid);
    }
}

static void startDeviceInitialization(void)
{
    icLinkedList *devices = jsonDatabaseGetDevices();
    icLinkedListIterator *iterator = linkedListIteratorCreate(devices);

    while (linkedListIteratorHasNext(iterator) && deviceServiceIsShuttingDown() == false)
    {
        icDevice *device = linkedListIteratorGetNext(iterator);

        // Scheduled synchronously so the device is already pending when readiness is published.
        if (DeviceNeedsReconfiguring(device) == true)
        {
            // Skip a device whose reconfiguration is already pending (from an earlier pass or any other request); it
            // covers synchronization.
            if (deviceServiceIsReconfigurationPending(device->uuid) == true)
            {
                continue;
            }

            // Re-check the stored record, which may be newer than this snapshot: schedule only a device that still
            // needs reconfiguring. One whose reconfiguration has finished since is synchronized below.
            if (deviceServiceDeviceNeedsReconfiguring(device->uuid) == true)
            {
                deviceServiceReconfigureDevice(device->uuid, 0, reconfigurationCompletedCallback, false);

                continue;
            }
        }

        if (QueueDeviceSynchronization(device->uuid) == false)
        {
            icLogError(LOG_TAG, "%s: failed to add DeviceSynchronizationTask to thread pool", __FUNCTION__);
        }
    }
    linkedListIteratorDestroy(iterator);
    linkedListDestroy(devices, (linkedListItemFreeFunc) deviceDestroy);
}

static void *shutdownDeviceDriverManagerThreadProc(void *arg)
{
    deviceDriverManagerShutdown();

    pthread_mutex_lock(&deviceDriverManagerShutdownMtx);
    pthread_cond_signal(&deviceDriverManagerShutdownCond);
    pthread_mutex_unlock(&deviceDriverManagerShutdownMtx);

    return NULL;
}

/*
 * Give the device driver manager a maximum amount of time to shut down the device drivers.  Some may be in the
 * middle of a firmware upgrade and we need to give them ample time to finish.
 */
static void shutdownDeviceDriverManager()
{
    icLogDebug(LOG_TAG, "%s: shutting down", __FUNCTION__);

    initTimedWaitCond(&deviceDriverManagerShutdownCond);
    pthread_mutex_lock(&deviceDriverManagerShutdownMtx);

    createDetachedThread(shutdownDeviceDriverManagerThreadProc, NULL, "driverMgrShutdown");

    if (incrementalCondTimedWait(
            &deviceDriverManagerShutdownCond, &deviceDriverManagerShutdownMtx, MAX_DRIVERS_SHUTDOWN_SECS) != 0)
    {
        icLogWarn(LOG_TAG, "%s: timed out waiting for drivers to shut down.", __FUNCTION__);
    }

    pthread_mutex_unlock(&deviceDriverManagerShutdownMtx);

    icLogDebug(LOG_TAG, "%s: finished shutting down", __FUNCTION__);
}

/****************** Simple Data Accessor Functions ***********************/
icLinkedList *deviceServiceGetDevicesByProfile(const char *profileId)
{
    // just pass through to database
    return jsonDatabaseGetDevicesByEndpointProfile(profileId);
}

icLinkedList *deviceServiceGetDevicesByDeviceClass(const char *deviceClass)
{
    // just pass through to database
    return jsonDatabaseGetDevicesByDeviceClass(deviceClass);
}

icLinkedList *deviceServiceGetDevicesByDeviceDriver(const char *deviceDriver)
{
    // just pass through to database
    return jsonDatabaseGetDevicesByDeviceDriver(deviceDriver);
}

icLinkedList *deviceServiceGetAllDevices()
{
    // just pass through to database
    return jsonDatabaseGetDevices();
}

icLinkedList *deviceServiceGetEndpointsByProfile(const char *profileId)
{
    icLinkedList *retval = NULL;

    icLinkedList *endpoints = jsonDatabaseGetEndpointsByProfile(profileId);
    if (endpoints != NULL)
    {
        retval = linkedListCreate();
        icLinkedListIterator *listIter = linkedListIteratorCreate(endpoints);
        while (linkedListIteratorHasNext(listIter) == true)
        {
            icDeviceEndpoint *endpoint = (icDeviceEndpoint *) linkedListIteratorGetNext(listIter);
            if (endpoint != NULL && deviceServiceIsUriAccessible(endpoint->uri) == true)
            {
                linkedListAppend(retval, endpointClone(endpoint));
            }
        }
        linkedListIteratorDestroy(listIter);
        linkedListDestroy(endpoints, (linkedListItemFreeFunc) endpointDestroy);
    }

    return retval;
}

icDevice *deviceServiceGetDevice(const char *uuid)
{
    // just pass through to database
    return jsonDatabaseGetDeviceById(uuid);
}

bool deviceServiceIsDeviceKnown(const char *uuid)
{
    // just pass through to database
    return jsonDatabaseIsDeviceKnown(uuid);
}

icDevice *deviceServiceGetDeviceByUri(const char *uri)
{
    if (uri == NULL)
    {
        icLogError(LOG_TAG, "%s: invalid argument", __FUNCTION__);
        return NULL;
    }

    if (deviceServiceIsUriAccessible(uri) == false)
    {
        icLogWarn(LOG_TAG, "%s: uri %s is not accessible", __FUNCTION__, uri);
        return NULL;
    }

    icDevice *device = jsonDatabaseGetDeviceByUri(uri);
    return device;
}

icDeviceEndpoint *deviceServiceGetEndpointByUri(const char *uri)
{
    icLogDebug(LOG_TAG, "%s: uri=%s", __FUNCTION__, uri);

    icDeviceEndpoint *endpoint = NULL;
    if (deviceServiceIsUriAccessible(uri) == true)
    {
        endpoint = jsonDatabaseGetEndpointByUri(uri);
    }

    return endpoint;
}

icDeviceEndpoint *deviceServiceGetEndpointById(const char *deviceUuid, const char *endpointId)
{
    icDeviceEndpoint *endpoint = jsonDatabaseGetEndpointById(deviceUuid, endpointId);
    if (endpoint != NULL && deviceServiceIsUriAccessible(endpoint->uri) == false)
    {
        endpointDestroy(endpoint);
        endpoint = NULL;
    }

    return endpoint;
}

/*
 * if endpointId is NULL, we are after an resource on the root device
 */
static icDeviceResource *deviceServiceGetResourceByIdInternal(const char *deviceUuid,
                                                              const char *endpointId,
                                                              const char *resourceId,
                                                              bool logDebug)
{
    icDeviceResource *result = NULL;

    // dont debug print on frequently fetched resource ids to preserve log files
    if (logDebug == true && resourceId != NULL && strcmp(COMMON_DEVICE_RESOURCE_DATE_LAST_CONTACTED, resourceId) != 0)
    {
        icLogDebug(LOG_TAG,
                   "deviceServiceGetResource: deviceUuid=%s, endpointId=%s, resourceId=%s",
                   deviceUuid,
                   stringCoalesce(endpointId),
                   resourceId);
    }

    if (deviceUuid != NULL && resourceId != NULL)
    {
        scoped_generic char *uri = resourceUriCreate(deviceUuid, endpointId, resourceId);
        result = jsonDatabaseGetResourceByUri(uri);
    }

    if (logDebug == true && result == NULL)
    {
        icLogDebug(LOG_TAG, "did not find the resource");
    }

    return result;
}

/*
 * Get the age (in milliseconds) since the provided resource was last updated/sync'd with the device.
 */
bool deviceServiceGetResourceAgeMillis(const char *deviceUuid,
                                       const char *endpointId,
                                       const char *resourceId,
                                       uint64_t *ageMillis)
{
    bool result = true;

    if (deviceUuid == NULL || resourceId == NULL || ageMillis == NULL)
    {
        return false;
    }

    AUTO_CLEAN(resourceDestroy__auto)
    icDeviceResource *resource = deviceServiceGetResourceByIdInternal(deviceUuid, endpointId, resourceId, true);

    if (resource != NULL)
    {
        *ageMillis = getCurrentUnixTimeMillis();
        *ageMillis -= resource->dateOfLastSyncMillis;
        result = true;
    }
    else
    {
        *ageMillis = 0;
        result = false;
    }

    return result;
}

/*
 * if endpointId is NULL, we are after an resource on the root device
 */
icDeviceResource *deviceServiceGetResourceById(const char *deviceUuid, const char *endpointId, const char *resourceId)
{
    return deviceServiceGetResourceByIdInternal(deviceUuid, endpointId, resourceId, true);
}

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
icDeviceResource *deviceServiceFindDeviceResourceById(icDevice *device, const char *resourceId)
{
    icDeviceResource *retval = NULL;
    if (device == NULL)
    {
        icLogDebug(LOG_TAG, "%s: NULL device passed", __FUNCTION__);
        return NULL;
    }
    icLinkedListIterator *iter = linkedListIteratorCreate(device->resources);
    while (linkedListIteratorHasNext(iter))
    {
        icDeviceResource *resource = (icDeviceResource *) linkedListIteratorGetNext(iter);
        if (strcmp(resource->id, resourceId) == 0)
        {
            retval = resource;
            break;
        }
    }
    linkedListIteratorDestroy(iter);

    return retval;
}

bool deviceServiceGetSystemProperty(const char *name, char **value)
{
    return jsonDatabaseGetSystemProperty(name, value);
}

bool deviceServiceGetAllSystemProperties(icStringHashMap *map)
{
    return jsonDatabaseGetAllSystemProperties(map);
}

bool deviceServiceSetSystemProperty(const char *name, const char *value)
{
    return jsonDatabaseSetSystemProperty(name, value);
}

bool deviceServiceGetMetadata(const char *uri, char **value)
{
    bool result = false;

    if (uri == NULL)
    {
        icLogError(LOG_TAG, "%s: invalid argument", __FUNCTION__);
        return false;
    }

    if (deviceServiceIsUriAccessible(uri) == false)
    {
        icLogWarn(LOG_TAG, "%s: uri %s is not accessible", __FUNCTION__, uri);
        return false;
    }

    if (value != NULL)
    {
        icDeviceMetadata *metadata = jsonDatabaseGetMetadataByUri(uri);

        if (metadata != NULL && metadata->value != NULL)
        {
            *value = strdup(metadata->value);
        }
        else
        {
            *value = NULL;
        }

        metadataDestroy(metadata);
        result = true;
    }

    return result;
}

bool deviceServiceSetMetadata(const char *uri, const char *value)
{
    bool result = false;
    bool saveDb = false;

    if (uri == NULL)
    {
        icLogError(LOG_TAG, "%s: invalid argument", __FUNCTION__);
        return false;
    }

    if (deviceServiceIsUriAccessible(uri) == false)
    {
        icLogWarn(LOG_TAG, "%s: resource %s is not accessible", __FUNCTION__, uri);
        return false;
    }

    g_autofree char *deviceId = (char *) calloc(strlen(uri), 1);   // allocate worst case
    g_autofree char *name = (char *) calloc(strlen(uri), 1);       // allocate worst case
    g_autofree char *endpointId = (char *) calloc(strlen(uri), 1); // allocate worst case

    if (parseMetadataUri(uri, endpointId, deviceId, name) == true)
    {
        if (stringIsEmpty(endpointId))
        {
            // metadata is on device
            //
            free(endpointId);
            endpointId = NULL;
        }
        setMetadata(deviceId, endpointId, name, value);
        result = true;
    }

    return result;
}

/*
 * Retrieve a list of devices that contains the metadataId or
 * contains the metadataId value that is equal to valueToCompare
 *
 * If valueToCompare is NULL, will only look if the metadata exists.
 * Otherwise will only add devices that equal the metadata Id and it's value.
 *
 * Caller is responsible for calling deviceDestroy() on each returned device.
 *
 * @return - linked list of icDevices with found metadata, or NULL error occurred
 */
icLinkedList *deviceServiceGetDevicesByMetadata(const char *metadataId, const char *valueToCompare)
{
    // sanity check
    if (metadataId == NULL)
    {
        icLogWarn(LOG_TAG, "%s: unable to use metadataId ... bailing", __FUNCTION__);
        return NULL;
    }

    // get the list of devices
    //
    icLinkedList *deviceList = deviceServiceGetAllDevices();

    // sanity check
    if (deviceList == NULL)
    {
        icLogError(LOG_TAG, "%s: unable to get list of all devices ... bailing", __FUNCTION__);
        return NULL;
    }

    // create the found list
    //
    icLinkedList *devicesFound = linkedListCreate();

    // iterate though each device
    //
    icLinkedListIterator *listIter = linkedListIteratorCreate(deviceList);
    while (linkedListIteratorHasNext(listIter))
    {
        icDevice *device = (icDevice *) linkedListIteratorGetNext(listIter);

        // need to create the metadata deviceUri
        //
        char *deviceMetadataUri = createDeviceMetadataUri(device->uuid, metadataId);
        if (deviceMetadataUri != NULL)
        {
            // now get the metadata value from device
            //
            char *deviceMetadataValue = NULL;
            if (deviceServiceGetMetadata(deviceMetadataUri, &deviceMetadataValue) == true &&
                deviceMetadataValue != NULL)
            {
                bool addDevice = false;

                // determine if device should be added to list
                //
                if (valueToCompare == NULL)
                {
                    addDevice = true;
                }
                else if (strcasecmp(deviceMetadataValue, valueToCompare) == 0)
                {
                    addDevice = true;
                }

                // remove from device list and add to found list
                //
                if (addDevice)
                {
                    linkedListIteratorDeleteCurrent(listIter, standardDoNotFreeFunc);
                    linkedListAppend(devicesFound, device);
                }

                // cleanup value
                free(deviceMetadataValue);
            }

            // cleanup uri
            free(deviceMetadataUri);
        }
        else
        {
            icLogWarn(LOG_TAG, "%s: unable to create device Metadata Uri for device %s", __FUNCTION__, device->uuid);
        }
    }

    // cleanup
    linkedListIteratorDestroy(listIter);
    linkedListDestroy(deviceList, (linkedListItemFreeFunc) deviceDestroy);

    return devicesFound;
}

bool deviceServiceReloadDatabase()
{
    return jsonDatabaseReload();
}

icLinkedList *deviceServiceGetMetadataByUriPattern(char *uriPattern)
{
    icLinkedList *retval = NULL;
    if (uriPattern == NULL)
    {
        icLogWarn(LOG_TAG, "%s: uriPattern is NULL", __FUNCTION__);
        return NULL;
    }

    if (isUriPattern(uriPattern) == true)
    {
        retval = linkedListCreate();
        scoped_generic char *regex = createRegexFromPattern(uriPattern);

        icLinkedList *metadataList = jsonDatabaseGetMetadataByUriRegex(regex);
        icLinkedListIterator *listIter = linkedListIteratorCreate(metadataList);
        while (linkedListIteratorHasNext(listIter) == true)
        {
            icDeviceMetadata *metadata = (icDeviceMetadata *) linkedListIteratorGetNext(listIter);
            if (metadata != NULL && deviceServiceIsUriAccessible(metadata->uri) == true)
            {
                linkedListAppend(retval, metadataClone(metadata));
            }
        }
        linkedListIteratorDestroy(listIter);
        linkedListDestroy(metadataList, (linkedListItemFreeFunc) metadataDestroy);
    }
    else
    {
        retval = linkedListCreate();
        icDeviceMetadata *metadata = jsonDatabaseGetMetadataByUri(uriPattern);
        if (metadata != NULL && deviceServiceIsUriAccessible(metadata->uri) == true)
        {
            linkedListAppend(retval, metadata);
        }
        else
        {
            metadataDestroy(metadata);
        }
    }

    return retval;
}

/*
 * Query for resources based on a uri pattern, currently only supported matching is with wildcards, e.g. *
 *
 * @param uriPattern the uri pattern to search with
 * @return the list of matching resources
 */
icLinkedList *deviceServiceGetResourcesByUriPatternInternal(const char *uriPattern)
{
    icLinkedList *retval = NULL;

    if (uriPattern == NULL)
    {
        icLogError(LOG_TAG, "%s: URI pattern is NULL", __FUNCTION__);
        return NULL;
    }

    if (isUriPattern(uriPattern) == true)
    {
        scoped_generic char *regex = createRegexFromPattern(uriPattern);
        retval = jsonDatabaseGetResourcesByUriRegex(regex);
    }
    else
    {
        retval = linkedListCreate();
        icDeviceResource *resource = jsonDatabaseGetResourceByUri(uriPattern);
        if (resource != NULL)
        {
            linkedListAppend(retval, resource);
        }
    }

    return retval;
}

icLinkedList *deviceServiceGetResourcesByUriPattern(char *uriPattern)
{
    if (uriPattern == NULL)
    {
        icLogError(LOG_TAG, "%s: URI pattern is NULL", __FUNCTION__);
        return NULL;
    }

    icLinkedList *retval = NULL;

    icLinkedList *resourceList = deviceServiceGetResourcesByUriPatternInternal(uriPattern);
    if (resourceList != NULL)
    {
        retval = linkedListCreate();
        icLinkedListIterator *listIter = linkedListIteratorCreate(resourceList);
        while (linkedListIteratorHasNext(listIter) == true)
        {
            icDeviceResource *resource = (icDeviceResource *) linkedListIteratorGetNext(listIter);
            if (resource != NULL && deviceServiceIsUriAccessible(resource->uri) == true)
            {
                linkedListAppend(retval, resourceClone(resource));
            }
        }
        linkedListIteratorDestroy(listIter);
        linkedListDestroy(resourceList, (linkedListItemFreeFunc) resourceDestroy);
    }

    return retval;
}

void deviceServiceNotifySystemPowerEvent(DeviceServiceSystemPowerEventType powerEvent)
{
    icLogDebug(LOG_TAG, "%s: state=%s", __FUNCTION__, DeviceServiceSystemPowerEventTypeLabels[powerEvent]);

    // Let any drivers do anything they need to do
    icLinkedList *deviceDrivers = deviceDriverManagerGetDeviceDrivers();
    icLinkedListIterator *iter = linkedListIteratorCreate(deviceDrivers);

    while (linkedListIteratorHasNext(iter))
    {
        DeviceDriver *driver = (DeviceDriver *) linkedListIteratorGetNext(iter);
        if (driver->systemPowerEvent != NULL)
        {
            driver->systemPowerEvent(driver->callbackContext, powerEvent);
        }
    }
    linkedListIteratorDestroy(iter);
    linkedListDestroy(deviceDrivers, standardDoNotFreeFunc);
}

void deviceServiceNotifyPropertyChange(const char *propKey, const char *propValue)
{
    icLinkedList *deviceDrivers = deviceDriverManagerGetDeviceDrivers();
    icLinkedListIterator *iter = linkedListIteratorCreate(deviceDrivers);

    while (linkedListIteratorHasNext(iter))
    {
        DeviceDriver *driver = (DeviceDriver *) linkedListIteratorGetNext(iter);
        if (driver->propertyChanged != NULL)
        {
            driver->propertyChanged(driver->callbackContext, propKey, propValue);
        }
    }
    linkedListIteratorDestroy(iter);
    linkedListDestroy(deviceDrivers, standardDoNotFreeFunc);
}

static icLinkedList *getSupportedDeviceClasses(void)
{
    icLinkedList *result = linkedListCreate();

    icLinkedList *deviceDrivers = deviceDriverManagerGetDeviceDrivers();
    sbIcLinkedListIterator *drivers = linkedListIteratorCreate(deviceDrivers);
    while (linkedListIteratorHasNext(drivers))
    {
        DeviceDriver *driver = (DeviceDriver *) linkedListIteratorGetNext(drivers);
        sbIcLinkedListIterator *deviceClassesIter = linkedListIteratorCreate(driver->supportedDeviceClasses);
        while (linkedListIteratorHasNext(deviceClassesIter))
        {
            char *deviceClass = linkedListIteratorGetNext(deviceClassesIter);

            // a hash set would be more efficient, but probably not worth the complexity given that this
            // is expected to be very infrequently invoked.
            if (linkedListFind(result, deviceClass, linkedListStringCompareFunc) == false)
            {
                linkedListAppend(result, strdup(deviceClass));
            }
        }
    }
    // This is a shallow clone, so free function doesn't really matter
    linkedListDestroy(deviceDrivers, standardDoNotFreeFunc);

    return result;
}

DeviceServiceStatus *deviceServiceGetStatus(void)
{
    DeviceServiceStatus *result = calloc(1, sizeof(DeviceServiceStatus));
    result->supportedDeviceClasses = getSupportedDeviceClasses();
    result->discoveryRunning = deviceServiceIsDiscoveryActive();
    result->discoveringDeviceClasses = linkedListCreate();
    result->findingOrphanedDevices = false;

    // ready once subsystems are ready and devices needing startup reconfiguration are flagged as pending.
    //
    result->isReadyForDeviceOperation = deviceServiceIsReadyForDeviceOperation();
    // we cannot pair unless all subsystems are ready
    //
    result->isReadyForPairing = deviceDescriptorsListIsReady() && result->isReadyForDeviceOperation;

    if (result->discoveryRunning == true)
    {
        mutexLock(&discoveryControlMutex);

        result->discoveryTimeoutSeconds = discoveryTimeoutSeconds;

        icHashMapIterator *iterator = hashMapIteratorCreate(activeDiscoveries);
        while (hashMapIteratorHasNext(iterator))
        {
            char *class;
            uint16_t classLen;
            discoverDeviceClassContext *ctx;
            if (hashMapIteratorGetNext(iterator, (void **) &class, &classLen, (void **) &ctx))
            {
                if (linkedListFind(result->discoveringDeviceClasses, class, linkedListStringCompareFunc) == false)
                {
                    linkedListAppend(result->discoveringDeviceClasses, strdup(class));
                }
                result->findingOrphanedDevices = result->findingOrphanedDevices || ctx->findOrphanedDevices;
            }
        }
        hashMapIteratorDestroy(iterator);

        mutexUnlock(&discoveryControlMutex);
    }

    result->subsystemsJsonStatus = hashMapCreate();

    g_autoptr(GPtrArray) subsystems = subsystemManagerGetRegisteredSubsystems();

    for (guint i = 0; i < subsystems->len; i++)
    {
        gchar *subsystemName = g_ptr_array_index(subsystems, i);
        hashMapPut(result->subsystemsJsonStatus,
                   strdup(subsystemName),
                   strlen(subsystemName),
                   subsystemManagerGetSubsystemStatusJson(subsystemName));
    }

    return result;
}

bool deviceServiceIsDeviceInCommFail(const char *deviceUuid)
{
    if (deviceUuid == NULL)
    {
        return false;
    }

    bool retVal = false;

    AUTO_CLEAN(resourceDestroy__auto)
    icDeviceResource *commFailResource =
        deviceServiceGetResourceById(deviceUuid, NULL, COMMON_DEVICE_RESOURCE_COMM_FAIL);

    if (commFailResource != NULL)
    {
        retVal = stringToBool(commFailResource->value);
    }

    return retVal;
}

char *deviceServiceGetDeviceFirmwareVersion(const char *deviceUuid)
{
    char *retVal = NULL;

    if (deviceUuid == NULL)
    {
        return NULL;
    }

    AUTO_CLEAN(resourceDestroy__auto)
    icDeviceResource *fwResource =
        deviceServiceGetResourceById(deviceUuid, NULL, COMMON_DEVICE_RESOURCE_FIRMWARE_VERSION);

    if (fwResource != NULL)
    {
        retVal = fwResource->value;
        fwResource->value = NULL;
    }

    return retVal;
}

static void markDeviceRejected(const char *deviceUuid)
{
    icLogDebug(LOG_TAG, "%s: %s", __FUNCTION__, deviceUuid);

    mutexLock(&rejectedMutex);

    char *key = strdup(deviceUuid);
    uint16_t keyLen = (uint16_t) strlen(key) + 1;

    // Delete previous entry if one exists
    hashMapDelete(rejected, key, keyLen, NULL);

    // Add the new entry
    if (hashMapPut(rejected, key, keyLen, NULL) == false)
    {
        icLogWarn(LOG_TAG, "%s: failed to mark device rejected: %s", __FUNCTION__, deviceUuid);
        free(key);
    }

    mutexUnlock(&rejectedMutex);
}

bool deviceServiceWasDeviceRejected(const char *deviceUuid)
{
    pthread_mutex_lock(&rejectedMutex);
    bool wasRejected = hashMapContains(rejected, (void *) deviceUuid, strlen(deviceUuid) + 1);
    pthread_mutex_unlock(&rejectedMutex);

    return wasRejected;
}

static void clearRejectedDevices()
{
    icLogDebug(LOG_TAG, "%s", __FUNCTION__);

    pthread_mutex_lock(&rejectedMutex);
    hashMapClear(rejected, NULL);
    pthread_mutex_unlock(&rejectedMutex);
}

static void markDevicePairingFailed(const char *deviceUuid)
{
    icDebug("%s", deviceUuid);

    mutexLock(&failedToPairMutex);

    char *key = strdup(deviceUuid);
    uint16_t keyLen = (uint16_t) strlen(key) + 1;

    // Delete previous entry if one exists
    hashMapDelete(failedToPair, key, keyLen, NULL);

    // Add the new entry
    if (hashMapPut(failedToPair, key, keyLen, NULL) == false)
    {
        icWarn("failed to mark device for pairing failure: %s", deviceUuid);
        free(key);
    }

    mutexUnlock(&failedToPairMutex);
}

bool deviceServiceDidDeviceFailToPair(const char *deviceUuid)
{
    mutexLock(&failedToPairMutex);
    bool failed = hashMapContains(failedToPair, (void *) deviceUuid, strlen(deviceUuid) + 1);
    mutexUnlock(&failedToPairMutex);

    return failed;
}

static void clearPairingFailedDevices()
{
    icDebug();

    mutexLock(&failedToPairMutex);
    hashMapClear(failedToPair, NULL);
    mutexUnlock(&failedToPairMutex);
}

static ReconfigureDeviceContext *acquireReconfigureDeviceContext(ReconfigureDeviceContext *ctx)
{
    ReconfigureDeviceContext *out = NULL;

    if (ctx != NULL)
    {
        out = g_atomic_rc_box_acquire(ctx);
    }

    return out;
}

static inline void releaseReconfigureDeviceContext(ReconfigureDeviceContext *ctx)
{
    if (ctx != NULL)
    {
        g_atomic_rc_box_release_full(ctx, (GDestroyNotify) destroyReconfigureDeviceContext);
    }
}

static void destroyReconfigureDeviceContext(ReconfigureDeviceContext *ctx)
{
    if (ctx != NULL)
    {
        free(ctx->deviceUuid);
        pthread_mutex_destroy(&ctx->mtx);
        pthread_cond_destroy(&ctx->cond);
        g_clear_pointer(&ctx->recordedUpdates, g_hash_table_destroy);
        pthread_mutex_destroy(&ctx->recordedUpdatesMtx);
    }
}

/*
 * Cancels the device's pending reconfiguration, or asks a running one to terminate and waits for it, including for its
 * completion event. New requests are refused while the device is being removed (see BeginDeviceRemoval()); the loop
 * re-checks anyway, so a reconfiguration that is pending for any other reason doesn't outlive the removal. A removal
 * made on a reconfiguration task's own thread (from a handler of an event it sends, such as its completion event or a
 * metadata-updated event, including one a driver sends during a driver call the task is making) doesn't wait for that
 * task; in the last case it goes ahead underneath that driver call.
 */
static void waitForOrCancelPendingReconfiguration(const char *uuid)
{
    struct timespec start, now;
    bool again = true;

    getCurrentTime(&start, supportMonotonic());

    while (again == true)
    {
        g_autoptr(ReconfigureDeviceContext) ctx = deviceServiceGetReconfigureDeviceContext(uuid);

        if (ctx != NULL)
        {
            ReconfigureDeviceContext *taskRef = CancelReconfigurationTask(ctx);

            if (taskRef != NULL)
            {
                releaseReconfigureDeviceContext(taskRef);

                deviceServiceRemoveReconfigureDeviceContext(ctx);

                continue;
            }

            sendReconfigurationSignal(ctx, true);
        }

        mutexLock(&reconfigurationControlMutex);

        // Check before every wait: the task may finish (and broadcast) before this thread starts waiting.
        while ((ctx != NULL && IsReconfigurationContextPendingLocked(ctx) == true &&
                IsRunningOnThisThreadLocked(ctx) == false) ||
               IsFinishingElsewhereLocked(uuid) == true)
        {
            getCurrentTime(&now, supportMonotonic());

            long elapsedSecs = now.tv_sec - start.tv_sec;

            if (elapsedSecs >= PENDING_RECONFIGURATION_TIMEOUT_SEC)
            {
                icError("Pending reconfiguration of device %s is taking too long to cancel", uuid);
                break;
            }

            incrementalCondTimedWait(ReconfigurationControlCond(),
                                     &reconfigurationControlMutex,
                                     (int) (PENDING_RECONFIGURATION_TIMEOUT_SEC - elapsedSecs));
        }

        getCurrentTime(&now, supportMonotonic());

        // A reconfiguration running on this thread (this removal is made from its handler) is left to stop itself.
        ReconfigureDeviceContext *stillPending =
            pendingReconfiguration != NULL
                ? hashMapGet(pendingReconfiguration, (void *) uuid, (uint16_t) (strlen(uuid) + 1))
                : NULL;
        again = now.tv_sec - start.tv_sec < PENDING_RECONFIGURATION_TIMEOUT_SEC && stillPending != NULL &&
                IsRunningOnThisThreadLocked(stillPending) == false;

        mutexUnlock(&reconfigurationControlMutex);
    }
}

static void cancelPendingReconfigurationTasks()
{
    // Snapshot under the control lock; the scheduler nests ctx->mtx -> control, so never take ctx->mtx under it.
    g_autoptr(GPtrArray) contexts = g_ptr_array_new_with_free_func((GDestroyNotify) releaseReconfigureDeviceContext);

    mutexLock(&reconfigurationControlMutex);
    icHashMapIterator *pendingIt = hashMapIteratorCreate(pendingReconfiguration);
    while (hashMapIteratorHasNext(pendingIt))
    {
        void *deviceUuid;
        uint16_t keyLen;
        ReconfigureDeviceContext *ctx;
        hashMapIteratorGetNext(pendingIt, &deviceUuid, &keyLen, (void **) &ctx);
        g_ptr_array_add(contexts, acquireReconfigureDeviceContext(ctx));
    }

    hashMapIteratorDestroy(pendingIt);
    mutexUnlock(&reconfigurationControlMutex);

    for (guint i = 0; i < contexts->len; i++)
    {
        ReconfigureDeviceContext *ctx = g_ptr_array_index(contexts, i);
        ReconfigureDeviceContext *taskRef = CancelReconfigurationTask(ctx);

        if (taskRef != NULL)
        {
            releaseReconfigureDeviceContext(taskRef);
            deviceServiceRemoveReconfigureDeviceContext(ctx);
        }
        else
        {
            sendReconfigurationSignal(ctx, true);
        }
    }
}

/*
 * Cancels a reconfiguration task that has not started. Returns the task's context reference (which the caller must
 * release) on success, or NULL if the task has started or finished. Runs under ctx->mtx, which the finishing task takes
 * to clear its handle, because bartoncommon may reuse a finished task's handle.
 */
static ReconfigureDeviceContext *CancelReconfigurationTask(ReconfigureDeviceContext *ctx)
{
    ReconfigureDeviceContext *taskRef = NULL;

    mutexLock(&ctx->mtx);

    if (ctx->taskHandle != 0)
    {
        taskRef = (ReconfigureDeviceContext *) cancelDelayTask(ctx->taskHandle);

        // The cancelled task's record is freed and its handle may be reused, so no later canceller may use it.
        if (taskRef != NULL)
        {
            ctx->taskHandle = 0;
        }
    }

    mutexUnlock(&ctx->mtx);

    return taskRef;
}

static void waitForPendingReconfigurationsToComplete()
{
    // A deadline rather than a wake-up count: unrelated completions also broadcast.
    const long timeoutSecs = SHUTDOWN_RECONFIGURATION_WAIT_SEC;
    struct timespec start, now;

    getCurrentTime(&start, supportMonotonic());

    LOCK_SCOPE(reconfigurationControlMutex);

    uint16_t blocking = 0;

    while (pendingReconfiguration != NULL && (blocking = CountBlockingReconfigurationsLocked()) > 0)
    {
        getCurrentTime(&now, supportMonotonic());

        long elapsedSecs = now.tv_sec - start.tv_sec;

        if (elapsedSecs >= timeoutSecs)
        {
            icWarn("%" PRIu16 " reconfiguration tasks still running after %ld seconds; continuing shutdown",
                   blocking,
                   timeoutSecs);

            icHashMapIterator *iterator = hashMapIteratorCreate(pendingReconfiguration);

            while (hashMapIteratorHasNext(iterator))
            {
                void *deviceUuid;
                uint16_t keyLen;
                void *ctx;
                hashMapIteratorGetNext(iterator, &deviceUuid, &keyLen, &ctx);
                icWarn("still reconfiguring device %s", (const char *) deviceUuid);
            }

            hashMapIteratorDestroy(iterator);

            for (guint i = 0; finishingReconfigurations != NULL && i < finishingReconfigurations->len; i++)
            {
                ReconfigureDeviceContext *ctx = g_ptr_array_index(finishingReconfigurations, i);

                if (pthread_equal(ctx->finishingThread, pthread_self()) == 0)
                {
                    icWarn("still notifying clients that device %s finished reconfiguring", ctx->deviceUuid);
                }
            }

            break;
        }

        icDebug("%" PRIu16 " reconfiguration tasks are blocking", blocking);
        incrementalCondTimedWait(
            ReconfigurationControlCond(), &reconfigurationControlMutex, (int) (timeoutSecs - elapsedSecs));
    }
}

static void InitReconfigurationControlCond(void)
{
    initTimedWaitCond(&reconfigurationControlCond);
}

static pthread_cond_t *ReconfigurationControlCond(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;

    pthread_once(&once, InitReconfigurationControlCond);

    return &reconfigurationControlCond;
}

// Caller holds reconfigurationControlMutex.
static bool IsReconfigurationContextPendingLocked(const ReconfigureDeviceContext *ctx)
{
    return pendingReconfiguration != NULL &&
           hashMapGet(pendingReconfiguration, ctx->deviceUuid, (uint16_t) (strlen(ctx->deviceUuid) + 1)) == ctx;
}

// Caller holds reconfigurationControlMutex. Whether ctx's task is running on this thread, so this thread (in a handler
// of an event that task, or a driver call it is making, sends) must not wait for it: the task resumes only once this
// thread returns to it.
static bool IsRunningOnThisThreadLocked(const ReconfigureDeviceContext *ctx)
{
    return ctx != NULL && ctx->running == true && pthread_equal(ctx->runningThread, pthread_self()) != 0;
}

// For a running reconfiguration: whether its device's record is gone (removed from a handler of an event it sent on
// its own thread, which didn't wait for it, or by a removal that gave up waiting for it) or shutdown has begun, so it
// must not go on to save the device back or use services shutdown tears down. A removal on another thread that is still
// waiting doesn't stop it: the reconfiguration finishes, and the removal then deletes the device.
static bool IsDeviceGoneOrStopping(const char *deviceUuid)
{
    return deviceServiceIsShuttingDown() == true || jsonDatabaseIsDeviceKnown(deviceUuid) == false;
}

// Whether a reconfiguration of the device, other than one the calling thread is finishing, is still sending its
// completion event. Caller holds reconfigurationControlMutex.
static bool IsFinishingElsewhereLocked(const char *deviceUuid)
{
    for (guint i = 0; finishingReconfigurations != NULL && i < finishingReconfigurations->len; i++)
    {
        ReconfigureDeviceContext *ctx = g_ptr_array_index(finishingReconfigurations, i);

        if (pthread_equal(ctx->finishingThread, pthread_self()) == 0 &&
            (deviceUuid == NULL || strcmp(ctx->deviceUuid, deviceUuid) == 0))
        {
            return true;
        }
    }

    return false;
}

// What shutdown waits for: every pending reconfiguration except one whose task is running on the calling thread, plus
// every finishing one except any the calling thread is finishing (in both cases, a handler of an event that task sends
// stopping the service). Caller holds reconfigurationControlMutex.
static uint16_t CountBlockingReconfigurationsLocked(void)
{
    uint16_t count = 0;

    // Not one running on this thread: shutdown is then made from a handler of an event that task (or a driver call it
    // is making) sends, and the task stops itself once this thread returns to it (see RunReconfiguration()); a driver
    // call in progress carries on underneath shutdown.
    icHashMapIterator *pendingIt = hashMapIteratorCreate(pendingReconfiguration);

    while (hashMapIteratorHasNext(pendingIt))
    {
        void *deviceUuid;
        uint16_t keyLen;
        ReconfigureDeviceContext *pending;
        hashMapIteratorGetNext(pendingIt, &deviceUuid, &keyLen, (void **) &pending);

        if (IsRunningOnThisThreadLocked(pending) == false)
        {
            count++;
        }
    }

    hashMapIteratorDestroy(pendingIt);

    for (guint i = 0; finishingReconfigurations != NULL && i < finishingReconfigurations->len; i++)
    {
        ReconfigureDeviceContext *ctx = g_ptr_array_index(finishingReconfigurations, i);

        if (pthread_equal(ctx->finishingThread, pthread_self()) == 0)
        {
            count++;
        }
    }

    return count;
}

// Moves the context from the pending map to the finishing list in one step, so removal and shutdown never see it in
// neither.
static void BeginFinishingReconfiguration(ReconfigureDeviceContext *ctx)
{
    mutexLock(&reconfigurationControlMutex);

    if (finishingReconfigurations != NULL)
    {
        ctx->finishingThread = pthread_self();
        g_ptr_array_add(finishingReconfigurations, acquireReconfigureDeviceContext(ctx));
    }

    RemoveReconfigureDeviceContextLocked(ctx);
    mutexUnlock(&reconfigurationControlMutex);
}

static void BeginDeviceRemoval(const char *deviceUuid)
{
    mutexLock(&reconfigurationControlMutex);

    if (devicesBeingRemoved != NULL)
    {
        DeviceRemoval *removal = g_hash_table_lookup(devicesBeingRemoved, deviceUuid);

        if (removal == NULL)
        {
            removal = g_new0(DeviceRemoval, 1);
            g_hash_table_insert(devicesBeingRemoved, g_strdup(deviceUuid), removal);
        }

        removal->removals++;
    }

    mutexUnlock(&reconfigurationControlMutex);
}

static void EndDeviceRemoval(const char *deviceUuid, bool removed)
{
    DeviceRemoval refused = {0};

    mutexLock(&reconfigurationControlMutex);

    DeviceRemoval *removal = devicesBeingRemoved != NULL ? g_hash_table_lookup(devicesBeingRemoved, deviceUuid) : NULL;

    if (removal != NULL)
    {
        removal->anyRemovalSucceeded |= removed;

        if (--removal->removals == 0)
        {
            refused = *removal;
            g_hash_table_remove(devicesBeingRemoved, deviceUuid);
        }
    }

    mutexUnlock(&reconfigurationControlMutex);

    if (refused.hasRefusedRequest == true && refused.anyRemovalSucceeded == false)
    {
        if (deviceServiceIsReconfigurationPending(deviceUuid) == true)
        {
            // Usually a reconfiguration still running (one the removal gave up waiting for, or one on whose thread the
            // removal was made); possibly a newer request that got in first. Either way the deferred request would
            // only be dropped as a duplicate of it.
            icWarn("Removal of device %s failed while a reconfiguration of it is pending; dropping the reconfiguration "
                   "requested during the removal",
                   deviceUuid);
        }
        else
        {
            icInfo("Removal of device %s failed; requesting the reconfiguration refused during it", deviceUuid);
            deviceServiceReconfigureDevice(
                deviceUuid, refused.refusedDelaySeconds, refused.refusedCompleted, refused.refusedAllowAsap);
        }
    }
}

/*
 * If the device is being removed, record the request with any others refused during the removal and return true. They
 * are merged, so the request that is re-issued if the removal fails covers all of them: the longest delay (e.g. a
 * device restarting after a firmware upgrade), a completion callback if any was given, and as-soon-as-possible if any
 * asked. Caller holds reconfigurationControlMutex.
 */
static bool DeferIfBeingRemovedLocked(const char *deviceUuid,
                                      uint32_t delaySeconds,
                                      reconfigurationCompleteCallback reconfigurationCompleted,
                                      bool allowAsap)
{
    DeviceRemoval *removal = devicesBeingRemoved != NULL ? g_hash_table_lookup(devicesBeingRemoved, deviceUuid) : NULL;

    if (removal == NULL)
    {
        return false;
    }

    if (removal->hasRefusedRequest == false)
    {
        removal->hasRefusedRequest = true;
        removal->refusedDelaySeconds = delaySeconds;
        removal->refusedCompleted = reconfigurationCompleted;
        removal->refusedAllowAsap = allowAsap;
    }
    else
    {
        removal->refusedDelaySeconds = MAX(removal->refusedDelaySeconds, delaySeconds);
        removal->refusedAllowAsap |= allowAsap;

        if (removal->refusedCompleted == NULL)
        {
            removal->refusedCompleted = reconfigurationCompleted;
        }
    }

    return true;
}

static void EndFinishingReconfiguration(ReconfigureDeviceContext *ctx)
{
    mutexLock(&reconfigurationControlMutex);

    if (finishingReconfigurations != NULL)
    {
        g_ptr_array_remove(finishingReconfigurations, ctx);
    }

    pthread_cond_broadcast(ReconfigurationControlCond());
    mutexUnlock(&reconfigurationControlMutex);
}

static void pendingReconfigurationFreeFunc(void *key, void *value)
{
    /* key is owned by value, do not free */

    if (value != NULL)
    {
        releaseReconfigureDeviceContext((ReconfigureDeviceContext *) value);
    }
}

/*
 * Refused while shutting down (shutdown sets its flag before snapshotting this map, so no context escapes
 * cancellation) and for a device being removed. A request refused during a removal is kept and re-requested if the
 * removal fails. Checked under the control lock, which removal also takes, so neither can change between the check and
 * the insert. Whether the device has a stored record is checked by the caller, without this lock, both before and after
 * the insert (see deviceServiceReconfigureDevice()).
 */
static ReconfigurationInsertResult deviceServiceSetReconfigureDeviceContext(ReconfigureDeviceContext *ctx,
                                                                            uint32_t delaySeconds)
{
    LOCK_SCOPE(reconfigurationControlMutex);

    if (pendingReconfiguration == NULL || deviceServiceIsShuttingDown() == true)
    {
        return RECONFIGURATION_SHUTTING_DOWN;
    }

    if (DeferIfBeingRemovedLocked(ctx->deviceUuid, delaySeconds, ctx->reconfigurationCompleted, ctx->isAllowedAsap) ==
        true)
    {
        return RECONFIGURATION_DEFERRED_FOR_REMOVAL;
    }

    ReconfigurationInsertResult result = RECONFIGURATION_INSERTED;
    ReconfigureDeviceContext *mapRef = acquireReconfigureDeviceContext(ctx);

    if (hashMapPut(pendingReconfiguration, ctx->deviceUuid, (uint16_t) (strlen(ctx->deviceUuid) + 1), mapRef) == false)
    {
        releaseReconfigureDeviceContext(mapRef);
        result = RECONFIGURATION_ALREADY_PENDING;
    }

    observabilityGaugeRecord(pendingReconfigurationGauge, hashMapCount(pendingReconfiguration));

    return result;
}

// context acquired from calling this function should be released with releaseReconfigureDeviceContext()
// unless g_autoptr is used, as it calls releaseReconfigureDeviceContext() automatically
static ReconfigureDeviceContext *deviceServiceGetReconfigureDeviceContext(const char *deviceUuid)
{
    ReconfigureDeviceContext *ctx = NULL;
    mutexLock(&reconfigurationControlMutex);
    if (deviceUuid != NULL && pendingReconfiguration != NULL)
    {
        ctx = acquireReconfigureDeviceContext(
            hashMapGet(pendingReconfiguration, (char *) deviceUuid, (uint16_t) (strlen(deviceUuid) + 1)));
    }
    mutexUnlock(&reconfigurationControlMutex);
    return ctx;
}

bool deviceServiceWaitForReconfigure(const char *deviceUuid)
{
    bool result = false;

    g_autoptr(ReconfigureDeviceContext) ctx = deviceServiceGetReconfigureDeviceContext(deviceUuid);
    if (ctx != NULL)
    {
        result = true;
        icDebug("reconfiguration pending for device uuid: %s. Waiting on reconfiguration condition", deviceUuid);
        mutexLock(&ctx->mtx);

        struct timespec start;
        struct timespec now;
        uint32_t timeoutSeconds = ctx->timeoutSeconds;
        getCurrentTime(&start, supportMonotonic());
        while (timeoutSeconds > 0 && ctx->isSignaled == false)
        {
            incrementalCondTimedWait(&ctx->cond, &ctx->mtx, timeoutSeconds);
            if (ctx->isSignaled == false)
            {
                getCurrentTime(&now, supportMonotonic());
                if (ctx->timeoutSeconds > (now.tv_sec - start.tv_sec))
                {
                    timeoutSeconds = ctx->timeoutSeconds - (now.tv_sec - start.tv_sec);
                }
                else
                {
                    timeoutSeconds = 0;
                    result = false;
                    icError("Timed out while waiting reconfiguration condition");
                }
            }
        }

        if (result && ctx->shouldTerminate)
        {
            icInfo("Asked to terminate, so abandoning reconfiguration for device uuid: %s", deviceUuid);
            result = false;
        }
        mutexUnlock(&ctx->mtx);
    }
    return result;
}

bool deviceServiceIsReconfigurationPending(const char *deviceUuid)
{
    bool result = false;

    mutexLock(&reconfigurationControlMutex);

    if (deviceUuid != NULL && pendingReconfiguration != NULL)
    {
        ReconfigureDeviceContext *ctx =
            hashMapGet(pendingReconfiguration, (char *) deviceUuid, (uint16_t) (strlen(deviceUuid) + 1));

        result = ctx != NULL;
    }

    mutexUnlock(&reconfigurationControlMutex);

    return result;
}

bool deviceServiceIsReconfigurationAllowedAsap(const char *deviceUuid)
{
    bool result = false;

    g_autoptr(ReconfigureDeviceContext) ctx = deviceServiceGetReconfigureDeviceContext(deviceUuid);
    if (ctx != NULL && ctx->isAllowedAsap == true)
    {
        result = true;
    }

    return result;
}

static bool sendReconfigurationSignal(ReconfigureDeviceContext *ctx, bool shouldTerminate)
{
    bool result = false;

    if (ctx != NULL)
    {
        mutexLock(&ctx->mtx);
        ctx->isSignaled = true;
        ctx->shouldTerminate = shouldTerminate;
        pthread_cond_signal(&ctx->cond);
        mutexUnlock(&ctx->mtx);
        result = true;
    }

    return result;
}

bool deviceServiceSendReconfigurationSignal(const char *deviceUuid, bool shouldTerminate)
{
    g_autoptr(ReconfigureDeviceContext) ctx = deviceServiceGetReconfigureDeviceContext(deviceUuid);
    return sendReconfigurationSignal(ctx, shouldTerminate);
}

static bool deviceServiceRemoveReconfigureDeviceContext(ReconfigureDeviceContext *ctx)
{
    mutexLock(&reconfigurationControlMutex);
    bool result = RemoveReconfigureDeviceContextLocked(ctx);
    mutexUnlock(&reconfigurationControlMutex);

    return result;
}

// Caller holds reconfigurationControlMutex.
static bool RemoveReconfigureDeviceContextLocked(ReconfigureDeviceContext *ctx)
{
    bool result = false;

    if (ctx != NULL && pendingReconfiguration != NULL)
    {
        uint16_t keyLen = (uint16_t) (strlen(ctx->deviceUuid) + 1);

        // Only remove this context; a newer reconfiguration of the same device may have replaced it.
        if (hashMapGet(pendingReconfiguration, ctx->deviceUuid, keyLen) == ctx)
        {
            result = hashMapDelete(pendingReconfiguration, ctx->deviceUuid, keyLen, pendingReconfigurationFreeFunc);
        }

        observabilityGaugeRecord(pendingReconfigurationGauge, hashMapCount(pendingReconfiguration));

        // Wake waiters to re-check pending state.
        pthread_cond_broadcast(ReconfigurationControlCond());
    }

    return result;
}

void deviceServiceReconfigureDevice(const char *deviceUuid,
                                    uint32_t delaySeconds,
                                    reconfigurationCompleteCallback reconfigurationCompleted,
                                    bool allowAsap)
{
    if (deviceUuid == NULL)
    {
        icError("Cannot reconfigure a device without a uuid");

        return;
    }

    // A cheap check first, so the ordinary case of an unknown device never shows as pending. For a device with a
    // record, duplicates, shutdown and a removal in progress are checked by the insert below, under the control lock;
    // for one without, CheckDeviceWithoutRecord() checks shutdown and removal itself.
    if (jsonDatabaseIsDeviceKnown(deviceUuid) == false)
    {
        ReconfigurationInsertResult decision =
            CheckDeviceWithoutRecord(deviceUuid, delaySeconds, reconfigurationCompleted, allowAsap);

        if (decision != RECONFIGURATION_PROCEED)
        {
            LogReconfigurationNotScheduled(deviceUuid, decision);

            return;
        }
    }

    icDebug("Scheduling reconfiguration for device %s after %d seconds", deviceUuid, delaySeconds);
    ReconfigureDeviceContext *taskRef = g_atomic_rc_box_new0(ReconfigureDeviceContext);
    taskRef->deviceUuid = strdup(deviceUuid);
    mutexInitWithType(&taskRef->mtx, PTHREAD_MUTEX_ERRORCHECK);
    initTimedWaitCond(&taskRef->cond);
    taskRef->reconfigurationCompleted = reconfigurationCompleted;
    taskRef->shouldTerminate = false;
    taskRef->isSignaled = false;
    taskRef->isAllowedAsap = allowAsap;
    pthread_mutex_init(&taskRef->recordedUpdatesMtx, NULL);
    taskRef->recordedUpdates = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, DestroyRecordedResourceUpdate);

    // The RECONFIGURATION_TIMEOUT_SEC limits how long we should wait before we give up
    // trying to reconfigure a sleepy device.
    taskRef->timeoutSeconds = RECONFIGURATION_TIMEOUT_SEC;

    // Hold a local reference and the context mutex from before the device becomes pending until the handle is
    // stored, so a fast zero-delay task cannot free the context first and a removal never reads an unset handle.
    g_autoptr(ReconfigureDeviceContext) localRef = acquireReconfigureDeviceContext(taskRef);
    mutexLock(&localRef->mtx);

    ReconfigurationInsertResult inserted = deviceServiceSetReconfigureDeviceContext(localRef, delaySeconds);

    if (inserted != RECONFIGURATION_INSERTED)
    {
        mutexUnlock(&localRef->mtx);
        LogReconfigurationNotScheduled(deviceUuid, inserted);
        releaseReconfigureDeviceContext(taskRef);

        return;
    }

    // The device may have been deleted since the check above. Checked again after the insert so a removal can't
    // complete in between unnoticed (one that began after the insert finds this context and cancels it); a device
    // deleted in that window shows as pending only until the insert is backed out here. Checked without the control
    // lock: the database sends device-database-failure while holding its own lock, so taking it under the control lock
    // could deadlock against a handler of that signal.
    if (jsonDatabaseIsDeviceKnown(deviceUuid) == false)
    {
        deviceServiceRemoveReconfigureDeviceContext(localRef);
        mutexUnlock(&localRef->mtx);
        LogReconfigurationNotScheduled(deviceUuid, RECONFIGURATION_UNKNOWN_DEVICE);
        releaseReconfigureDeviceContext(taskRef);

        return;
    }

    // On success the scheduled task owns taskRef.
    localRef->taskHandle = scheduleDelayTask(delaySeconds, DELAY_SECS, reconfigureDeviceTask, taskRef);
    uint32_t taskHandle = localRef->taskHandle;
    mutexUnlock(&localRef->mtx);

    if (taskHandle == 0)
    {
        // The task will never run, so nothing else would clear the pending state for this device.
        icError("Failed to schedule reconfiguration task for device %s", deviceUuid);
        deviceServiceRemoveReconfigureDeviceContext(localRef);
        releaseReconfigureDeviceContext(taskRef);
    }
}

/*
 * For a request whose device had no stored record. Under the control lock: refused while shutting down, and deferred
 * like any other request made during a removal if the device is being removed (the removal may already have deleted
 * its record). Otherwise the record is read again, outside the lock, in case it appeared meanwhile (for example the
 * device was paired again, or a configuration restore brought it back). Returns RECONFIGURATION_PROCEED if the request
 * should go on to the insert.
 */
static ReconfigurationInsertResult CheckDeviceWithoutRecord(const char *deviceUuid,
                                                            uint32_t delaySeconds,
                                                            reconfigurationCompleteCallback reconfigurationCompleted,
                                                            bool allowAsap)
{
    ReconfigurationInsertResult result = RECONFIGURATION_PROCEED;

    mutexLock(&reconfigurationControlMutex);

    if (pendingReconfiguration == NULL || deviceServiceIsShuttingDown() == true)
    {
        result = RECONFIGURATION_SHUTTING_DOWN;
    }
    else if (DeferIfBeingRemovedLocked(deviceUuid, delaySeconds, reconfigurationCompleted, allowAsap) == true)
    {
        result = RECONFIGURATION_DEFERRED_FOR_REMOVAL;
    }

    mutexUnlock(&reconfigurationControlMutex);

    if (result == RECONFIGURATION_PROCEED && jsonDatabaseIsDeviceKnown(deviceUuid) == false)
    {
        result = RECONFIGURATION_UNKNOWN_DEVICE;
    }

    return result;
}

static void LogReconfigurationNotScheduled(const char *deviceUuid, ReconfigurationInsertResult reason)
{
    switch (reason)
    {
        case RECONFIGURATION_ALREADY_PENDING:
            icDebug("Not scheduling reconfiguration for device %s: one is already pending", deviceUuid);
            break;
        case RECONFIGURATION_DEFERRED_FOR_REMOVAL:
            icInfo("Not scheduling reconfiguration for device %s while it is being removed; it is requested again if "
                   "the removal fails, unless a reconfiguration of the device is still pending then",
                   deviceUuid);
            break;
        case RECONFIGURATION_SHUTTING_DOWN:
            icDebug("Not scheduling reconfiguration for device %s: the service is shutting down", deviceUuid);
            break;
        case RECONFIGURATION_UNKNOWN_DEVICE:
            icInfo("Not scheduling reconfiguration for device %s: it has no stored record", deviceUuid);
            break;
        default:
            break;
    }
}

PostUpgradeAction deviceServiceGetPostUpgradeAction(const char *deviceUuid)
{
    PostUpgradeAction retVal = POST_UPGRADE_ACTION_NONE;

    icDebug("device uuid: %s", deviceUuid);

    if (deviceUuid != NULL)
    {
        scoped_icDevice *device = deviceServiceGetDevice(deviceUuid);
        scoped_DeviceDescriptor *dd = deviceServiceGetDeviceDescriptorForDevice(device);

        if (dd != NULL && dd->latestFirmware != NULL)
        {
            // get the post upgrade action from latest firmware
            retVal = dd->latestFirmware->upgradeAction;
        }
    }

    return retVal;
}
