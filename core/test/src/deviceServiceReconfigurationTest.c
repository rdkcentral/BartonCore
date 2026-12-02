//------------------------------ tabstop = 4 ----------------------------------
//
// If not stated otherwise in this file or this component's LICENSE file the
// following copyright and licenses apply:
//
// Copyright 2026 Comcast Cable Communications Management, LLC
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

/*
 * Drives the real deviceService startup pass, reconfiguration scheduling, completion and cancellation with every
 * collaborator outside deviceService.c faked through linker --wrap. Devices live in the real JSON database in a
 * temporary directory; scheduled reconfiguration tasks are captured instead of run, so each test decides when they run.
 */

#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include <cmocka.h>

#include <ftw.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>

#include "barton-core-client.h"
#include "barton-core-initialize-params-container.h"
#include "commonDeviceDefs.h"
#include "database/jsonDatabase.h"
#include "device-driver/device-driver.h"
#include "device/deviceModelHelper.h"
#include "deviceService.h"
#include "deviceService/resourceModes.h"
#include "deviceServicePrivate.h"
#include "event/deviceEventProducer.h"
#include "icConcurrent/delayedTask.h"
#include "icConcurrent/threadPool.h"
#include "icTypes/icLinkedList.h"
#include "icUtil/stringUtils.h"
#include "observability/observabilityMetrics.h"
#include "resourceTypes.h"
#include "subsystemManager.h"

#define FAKE_DRIVER_NAME      "fakeDriver"
#define FAKE_DEVICE_CLASS     "fakeClass"
#define CURRENT_CLASS_VERSION 2
#define STALE_CLASS_VERSION   1
#define MAX_SCHEDULED_TASKS   8
#define WAIT_TIMEOUT_SECS     5

// How long a test gives a thread that should stay blocked to get past the point it is blocked at. Only a regression can
// get past it, so a slow host can at worst miss one, never fail a correct build.
#define BLOCKED_PROBE_USECS   (500 * G_TIME_SPAN_MILLISECOND)

typedef struct
{
    taskCallbackFunc func;
    void *arg;
    uint32_t handle;
    uint64_t delay;
    bool consumed; // run or cancelled; the task's context reference is no longer ours to hand out
} ScheduledTask;

typedef struct
{
    BCoreClient *client;
    gchar *storageDir;
    bool stopped;
} Fixture;

static GMutex fakeLock;
static GCond fakeCond;

static subsystemManagerReadyForDevicesFunc readyForDevices;
static DeviceDriver fakeDriver;

static ScheduledTask scheduledTasks[MAX_SCHEDULED_TASKS];
static int scheduledCount;
static uint32_t nextHandle;
static bool failScheduling;
static bool readyWhenScheduled;
static bool startTaskWhenScheduled;
static GThread *startedTaskThread;
static int64_t lastPendingGaugeValue;
static ObservabilityGauge *pendingGauge;
static bool scheduleOverflowed;
static gint64 taskStartedAt;

static bool cancelSucceeds;
static int cancelCount;

static int readyEventCount;
static bool readyWhenReadyEventSent;
static bool pendingWhenReadyEventSent;
static const char *watchedUuid;

static int finishedEventCount;
static bool finishedEventSucceeded;
static bool pendingWhenFinishedEventSent;
static gchar *finishedEventUuid;
static void (*finishedEventHook)(const char *uuid);

static int removedEventCount;
static int finishedEventsWhenRemoved;
static void (*removedEventHook)(const char *uuid);
static bool failDeviceRemoval;

static GHashTable *syncCounts; // uuid -> number of synchronizeDevice() calls

static void (*classVersionHook)(void);

static bool dropPoolTasks;           // accept pool tasks but never run them
static bool pendingWhenSynchronized; // whether the device was pending reconfiguration when last synchronized

static bool pauseShutdown; // pause shutdown just after it sets its shutting-down flag, until shutdownReleased
static bool shutdownReleased;
static bool shutdownBegan;
static bool commFailShutdownCalled; // shutdown got past waiting for reconfigurations
static bool passReachedDevice;
static bool passReleased;
static void (*metadataHook)(const char *uuid); // run once from the next metadata-updated event, as a client handler
static bool removedFromMetadataHandler;
static gint64 actFromMetadataHandlerUsecs;
static bool failDeviceSave;            // saving a device record fails, as a storage failure would
static int configureCount;             // calls of the fake driver's configureDevice()
static void (*configureHook)(void);    // run once from the next configureDevice()
static int deviceSaveCount;            // calls of jsonDatabaseReplaceDevice() since the last reset
static bool removeRecordBeforeReplace; // delete the record just before a reconfiguration replaces it
static bool fakeLabelEndpoint;         // the fake driver gives the rebuilt endpoint a label resource
static int resourceUpdatedEventCount;
static gchar *lastUpdatedResourceUri;
static gchar *lastUpdatedResourceValue;
static uint8_t lastUpdatedResourceMode;
static GPtrArray *updatedResourceUris;                // the URI of every resource-updated event sent, in order
static GPtrArray *updatedResourceValues;              // and its value (NULL if none), at the same index
static void (*resourceUpdatedHook)(const char *uuid); // run once from the next resource-updated event, as a handler
static void (*replacedHook)(void);                    // run once just after the next successful record replacement
static int reconfigurationFlagAfterReplace;           // RecordFlagAfterReplace(): -1 not run, 0 absent, 1 present
static bool fakeExtraResource;    // the fake driver gives the rebuilt device a resource the stored one doesn't have
static bool fakeVolatileResource; // the fake driver gives the rebuilt device a never-cached, event-only resource
static bool fakeQuietResource;    // the fake driver gives the rebuilt device a new resource that doesn't emit events
static bool
    fakeSwitchResource; // the fake driver gives the rebuilt device a never-cached resource that doesn't emit events
static bool fakeLabelDynamic;     // the fake driver's rebuilt label also has RESOURCE_MODE_DYNAMIC
static bool fakeSecondEndpoint;   // the fake driver also gives the rebuilt endpoint FAKE_SECOND_ENDPOINT_ID a label
static bool fakeExtraValueIsNull; // the fake driver's rebuilt extra resource has no value
static bool labelSilenced;        // a pre-hook stopped the label emitting events
static void (*afterLabelSilenced)(void); // run once, just before the label's next event after it was silenced
static bool lastRemovalResult;           // what the last RemoveDevice() thread's removal returned
// Run before each resource-updated event is recorded, except from within itself, as a driver report on another thread
// that is saved and announced just before that event reaches clients.
static void (*resourceUpdatedPreHook)(const icDeviceResource *resource);
static bool inResourceUpdatedPreHook;
static int churnCount;
// Run on another thread at the next record replacement: started just before it, and held just after its read of
// straddleUri until the replacement is done, as an update that reads the resource before a commit and saves it after.
static void (*straddleAction)(void);
static const char *straddleUri;
static bool straddleReadHeld;
static bool straddleReleased;
static bool straddleActionResult;
static __thread bool holdReadsOnThisThread; // set on the thread running a straddling action
static int completionCount;                 // calls of RecordCompletion()
static bool completionResult;
static bool readyDuringStart; // deliver readiness from within start, as the subsystem manager can
static int commFailShutdownCount;
static void (*readyEventHook)(void);

static bool probeShutdownWait;
static const char *requestWhileCancelling; // device to request a reconfiguration of once a cancel was attempted
static bool requestWhileRecordMissing;     // make that request while its record is briefly missing
// The missingRecordOnCheck'th record check (from 1) for this device reports none, as if briefly missing or deleted.
static const char *missingRecordUuid;
static int missingRecordOnCheck;
static int recordChecks;
static bool shutdownContinuedBeforeTaskRan;

static GThread *removalThread;
static bool removalFinishedDuringEvent;

static BCoreClient *testClient;
static GThread *requestThread;
static GThread *eventStopThread; // started by StopFromOtherThreadDuringEvent()
static bool shutdownPassedDuringEvent;
static bool requestReturned;
static bool requestReturnedDuringEvent;
static bool requestScheduledDuringEvent;
static bool pendingAfterRequestDuringEvent;
static bool mergedCallbackCalled;
static bool stopCalledFromHandler;   // a handler started stopping the client, so teardown must not stop it again
static bool stopReturnedFromHandler; // ...and that stop returned

/* ---------------------------------------------------------------------------------------------------------------- */
/* Waiting                                                                                                          */
/* ---------------------------------------------------------------------------------------------------------------- */

// Wait (holding fakeLock) until predicate() holds or timeoutUsecs pass, and return predicate(). Bounded so a regression
// fails the test rather than hanging it.
static bool WaitLocked(bool (*predicate)(void), gint64 timeoutUsecs)
{
    gint64 deadline = g_get_monotonic_time() + timeoutUsecs;

    while (predicate() == false)
    {
        if (g_cond_wait_until(&fakeCond, &fakeLock, deadline) == FALSE)
        {
            break;
        }
    }

    return predicate();
}

static bool IsCancelAttempted(void)
{
    return cancelCount > 0;
}

static bool IsShutdownBegun(void)
{
    return shutdownBegan;
}

static bool IsShutdownReleased(void)
{
    return shutdownReleased;
}

static bool IsCommFailShutdownCalled(void)
{
    return commFailShutdownCalled;
}

static bool IsPassAtDevice(void)
{
    return passReachedDevice;
}

static bool IsDeviceRemovedEventSent(void)
{
    return removedEventCount > 0;
}

static bool IsRequestReturned(void)
{
    return requestReturned;
}

static bool IsPassReleased(void)
{
    return passReleased;
}

static bool IsStopReturnedFromHandler(void)
{
    return stopReturnedFromHandler;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* Fake driver                                                                                                      */
/* ---------------------------------------------------------------------------------------------------------------- */

static bool FakeGetDeviceClassVersion(void *ctx, const char *deviceClass, uint8_t *version)
{
    (void) ctx;
    (void) deviceClass;

    // One-shot, so the hook runs for the first (snapshot) check only.
    void (*hook)(void) = classVersionHook;
    classVersionHook = NULL;

    if (hook != NULL)
    {
        hook();
    }

    *version = CURRENT_CLASS_VERSION;

    return true;
}

// The configuration steps of a reconfiguration; they succeed, so a device with the common resources (see
// AddCompleteDevice()) is rebuilt and saved.
static bool FakeConfigureDevice(void *ctx, icDevice *device, DeviceDescriptor *descriptor)
{
    (void) ctx;
    (void) device;
    (void) descriptor;

    g_mutex_lock(&fakeLock);
    configureCount++;
    void (*hook)(void) = configureHook;
    configureHook = NULL;
    g_mutex_unlock(&fakeLock);

    if (hook != NULL)
    {
        hook();
    }

    return true;
}

static bool FakeFetchInitialResourceValues(void *ctx, icDevice *device, icInitialResourceValues *initialResourceValues)
{
    (void) ctx;
    (void) device;
    (void) initialResourceValues;

    return true;
}

#define FAKE_ENDPOINT_ID              "1"
#define FAKE_DEFAULT_LABEL            "default label"
#define FAKE_ENDPOINT_LABEL_URI(uuid) "/" uuid "/ep/" FAKE_ENDPOINT_ID "/r/" COMMON_ENDPOINT_RESOURCE_LABEL
#define FAKE_SECOND_ENDPOINT_ID       "2"
#define FAKE_SECOND_LABEL_URI(uuid)   "/" uuid "/ep/" FAKE_SECOND_ENDPOINT_ID "/r/" COMMON_ENDPOINT_RESOURCE_LABEL
#define FAKE_EXTRA_RESOURCE_ID        "extra"
#define FAKE_EXTRA_VALUE              "extra value"
#define FAKE_EXTRA_URI(uuid)          "/" uuid "/r/" FAKE_EXTRA_RESOURCE_ID
#define STORED_EXTRA_VALUE            "stored extra value"
#define FAKE_VOLATILE_RESOURCE_ID     "volatile"
#define FAKE_VOLATILE_DEFAULT         "idle"
#define FAKE_VOLATILE_URI(uuid)       "/" uuid "/r/" FAKE_VOLATILE_RESOURCE_ID
#define FAKE_QUIET_RESOURCE_ID        "quiet"
#define FAKE_SWITCH_RESOURCE_ID       "switch"
#define FAKE_SWITCH_DEFAULT           "off"
#define FAKE_SWITCH_URI(uuid)         "/" uuid "/r/" FAKE_SWITCH_RESOURCE_ID

// With fakeLabelEndpoint, the rebuilt device's endpoint FAKE_ENDPOINT_ID has a label resource the stored endpoint
// doesn't have, as when a new profile version adds one. With fakeExtraResource, the rebuilt device has a resource the
// stored one doesn't; with fakeVolatileResource, a never-cached resource that only emits events, with a default value
// the stored one doesn't have (see AddVolatileResource()).
static bool FakeRegisterResources(void *ctx, icDevice *device, icInitialResourceValues *initialResourceValues)
{
    (void) ctx;
    (void) initialResourceValues;

    if (fakeLabelEndpoint == true)
    {
        icDeviceEndpoint *endpoint = createEndpoint(device, FAKE_ENDPOINT_ID, "fakeProfile", true);
        createEndpointResource(endpoint,
                               COMMON_ENDPOINT_RESOURCE_LABEL,
                               FAKE_DEFAULT_LABEL,
                               RESOURCE_TYPE_LABEL,
                               RESOURCE_MODE_READWRITEABLE | RESOURCE_MODE_EMIT_EVENTS |
                                   (fakeLabelDynamic == true ? RESOURCE_MODE_DYNAMIC : 0),
                               CACHING_POLICY_ALWAYS);
    }

    if (fakeSecondEndpoint == true)
    {
        icDeviceEndpoint *endpoint = createEndpoint(device, FAKE_SECOND_ENDPOINT_ID, "fakeProfile", true);
        createEndpointResource(endpoint,
                               COMMON_ENDPOINT_RESOURCE_LABEL,
                               FAKE_DEFAULT_LABEL,
                               RESOURCE_TYPE_LABEL,
                               RESOURCE_MODE_READWRITEABLE | RESOURCE_MODE_EMIT_EVENTS,
                               CACHING_POLICY_ALWAYS);
    }

    if (fakeExtraResource == true)
    {
        createDeviceResource(device,
                             FAKE_EXTRA_RESOURCE_ID,
                             fakeExtraValueIsNull == true ? NULL : FAKE_EXTRA_VALUE,
                             RESOURCE_TYPE_STRING,
                             RESOURCE_MODE_READABLE | RESOURCE_MODE_EMIT_EVENTS,
                             CACHING_POLICY_ALWAYS);
    }

    if (fakeQuietResource == true)
    {
        createDeviceResource(device,
                             FAKE_QUIET_RESOURCE_ID,
                             "quiet value",
                             RESOURCE_TYPE_STRING,
                             RESOURCE_MODE_READABLE,
                             CACHING_POLICY_ALWAYS);
    }

    if (fakeSwitchResource == true)
    {
        createDeviceResource(device,
                             FAKE_SWITCH_RESOURCE_ID,
                             FAKE_SWITCH_DEFAULT,
                             RESOURCE_TYPE_STRING,
                             RESOURCE_MODE_READWRITEABLE,
                             CACHING_POLICY_NEVER);
    }

    if (fakeVolatileResource == true)
    {
        createDeviceResource(device,
                             FAKE_VOLATILE_RESOURCE_ID,
                             FAKE_VOLATILE_DEFAULT,
                             RESOURCE_TYPE_STRING,
                             RESOURCE_MODE_EMIT_EVENTS,
                             CACHING_POLICY_NEVER);
    }

    return true;
}

static void FakeSynchronizeDevice(void *ctx, icDevice *device)
{
    (void) ctx;

    // Before taking fakeLock: the gauge wrapper takes fakeLock under the reconfiguration lock this check takes.
    bool pending = deviceServiceIsReconfigurationPending(device->uuid);

    g_mutex_lock(&fakeLock);
    pendingWhenSynchronized = pending;
    gpointer count = g_hash_table_lookup(syncCounts, device->uuid);
    g_hash_table_insert(syncCounts, g_strdup(device->uuid), GINT_TO_POINTER(GPOINTER_TO_INT(count) + 1));
    g_cond_broadcast(&fakeCond);
    g_mutex_unlock(&fakeLock);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* Wrapped collaborators                                                                                            */
/* ---------------------------------------------------------------------------------------------------------------- */

void __wrap_subsystemManagerInitialize(subsystemManagerReadyForDevicesFunc readyForDevicesCallback)
{
    readyForDevices = readyForDevicesCallback;
}

void __wrap_subsystemManagerAllDriversStarted(void)
{
    if (readyDuringStart == true && readyForDevices != NULL)
    {
        readyForDevices();
    }
}

void __wrap_subsystemManagerShutdown(void) {}

GPtrArray *__wrap_subsystemManagerGetRegisteredSubsystems(void)
{
    return g_ptr_array_new();
}

void __wrap_deviceEventProducerStartup(BCoreClient *service)
{
    (void) service;
}

void __wrap_deviceEventProducerShutdown(void) {}

void __wrap_deviceEventHandlerStartup(void) {}

// The first thing shutdown does after setting its shutting-down flag, so tests can pause shutdown there.
void __wrap_deviceEventHandlerShutdown(void)
{
    g_mutex_lock(&fakeLock);
    shutdownBegan = true;
    g_cond_broadcast(&fakeCond);

    if (pauseShutdown == true)
    {
        WaitLocked(IsShutdownReleased, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    }

    g_mutex_unlock(&fakeLock);
}

void __wrap_deviceServiceCommFailInit(void) {}

// Shutdown's next step after waiting for reconfigurations.
void __wrap_deviceServiceCommFailShutdown(void)
{
    g_mutex_lock(&fakeLock);
    commFailShutdownCalled = true;
    commFailShutdownCount++;
    g_cond_broadcast(&fakeCond);
    g_mutex_unlock(&fakeLock);
}

void __wrap_deviceServiceCommFailSetTimeoutSecs(uint32_t commFailTimeoutSecs)
{
    (void) commFailTimeoutSecs;
}

void __wrap_deviceStorageMonitorStart(void) {}

void __wrap_deviceStorageMonitorStop(void) {}

void __wrap_deviceDescriptorsInit(const char *allowListPath, const char *denyListPath)
{
    (void) allowListPath;
    (void) denyListPath;
}

void __wrap_deviceServiceDeviceDescriptorsDestroy(void) {}

bool __wrap_deviceDriverManagerInitialize(void)
{
    return true;
}

bool __wrap_deviceDriverManagerStartDeviceDrivers(void)
{
    return true;
}

bool __wrap_deviceDriverManagerShutdown(void)
{
    return true;
}

DeviceDriver *__wrap_deviceDriverManagerGetDeviceDriver(const char *driverName)
{
    return g_strcmp0(driverName, FAKE_DRIVER_NAME) == 0 ? &fakeDriver : NULL;
}

icLinkedList *__wrap_deviceDriverManagerGetDeviceDrivers(void)
{
    return linkedListCreate();
}

void __wrap_initEventTracker(void) {}

void __wrap_shutDownEventTracker(void) {}

static gpointer RunTask(gpointer data)
{
    ScheduledTask *task = data;

    task->func(task->arg);
    g_free(task);

    return NULL;
}

uint32_t __wrap_scheduleDelayTask(uint64_t delayAmount, delayUnits units, taskCallbackFunc func, void *arg)
{
    (void) units;

    g_mutex_lock(&fakeLock);
    uint32_t handle = 0;

    if (failScheduling == false && scheduledCount >= MAX_SCHEDULED_TASKS)
    {
        scheduleOverflowed = true;
    }

    if (failScheduling == false && scheduledCount < MAX_SCHEDULED_TASKS)
    {
        handle = nextHandle++;
        scheduledTasks[scheduledCount++] =
            (ScheduledTask) {.func = func, .arg = arg, .handle = handle, .delay = delayAmount};

        // Like a real zero-delay task: it starts at once, possibly before this call returns.
        if (startTaskWhenScheduled == true)
        {
            scheduledTasks[scheduledCount - 1].consumed = true;
            ScheduledTask *task = g_new(ScheduledTask, 1);
            *task = scheduledTasks[scheduledCount - 1];
            startedTaskThread = g_thread_new("task", RunTask, task);
        }
    }

    readyWhenScheduled = deviceServiceIsReadyForDeviceOperation();
    g_cond_broadcast(&fakeCond);
    g_mutex_unlock(&fakeLock);

    return handle;
}

// Run inline, so every synchronization a startup pass queues has finished when the pass returns. With dropPoolTasks,
// accept the task but never run it.
bool __wrap_threadPoolAddTask(icThreadPool *pool, threadPoolTask task, void *arg, threadPoolTaskArgFreeFunc argFreeFunc)
{
    (void) pool;

    if (dropPoolTasks == false)
    {
        task(arg);
    }

    if (argFreeFunc != NULL)
    {
        argFreeFunc(arg);
    }
    else
    {
        free(arg);
    }

    return true;
}

ObservabilityGauge *__real_observabilityGaugeCreate(const char *name, const char *description, const char *unit);
void __real_observabilityGaugeRecord(ObservabilityGauge *gauge, int64_t value);

ObservabilityGauge *__wrap_observabilityGaugeCreate(const char *name, const char *description, const char *unit)
{
    ObservabilityGauge *gauge = __real_observabilityGaugeCreate(name, description, unit);

    if (g_strcmp0(name, "device.reconfiguration.pending") == 0)
    {
        g_mutex_lock(&fakeLock);
        pendingGauge = gauge;
        g_mutex_unlock(&fakeLock);
    }

    return gauge;
}

void __wrap_observabilityGaugeRecord(ObservabilityGauge *gauge, int64_t value)
{
    g_mutex_lock(&fakeLock);

    if (gauge != NULL && gauge == pendingGauge)
    {
        lastPendingGaugeValue = value;
    }

    g_mutex_unlock(&fakeLock);

    __real_observabilityGaugeRecord(gauge, value);
}

void *__wrap_cancelDelayTask(uint32_t task)
{
    void *arg = NULL;

    g_mutex_lock(&fakeLock);
    cancelCount++;
    g_cond_broadcast(&fakeCond);

    for (int i = 0; i < scheduledCount; i++)
    {
        if (scheduledTasks[i].handle == task && scheduledTasks[i].consumed == false && cancelSucceeds == true)
        {
            scheduledTasks[i].consumed = true;
            arg = scheduledTasks[i].arg;
        }
    }

    g_mutex_unlock(&fakeLock);

    return arg;
}

void __wrap_sendDeviceServiceStatusEvent(DeviceServiceStatusChangedReason reason)
{
    if (reason != DeviceServiceStatusChangedReasonReadyForDeviceOperation)
    {
        return;
    }

    bool ready = deviceServiceIsReadyForDeviceOperation();
    bool pending = watchedUuid != NULL && deviceServiceIsReconfigurationPending(watchedUuid);

    g_mutex_lock(&fakeLock);
    readyEventCount++;
    readyWhenReadyEventSent = ready;
    pendingWhenReadyEventSent = pending;
    void (*hook)(void) = readyEventHook;
    g_mutex_unlock(&fakeLock);

    // Runs as a client's status-changed handler would: on the thread publishing readiness.
    if (hook != NULL)
    {
        hook();
    }
}

// What both reconfiguration event wrappers record.
static void RecordReconfigurationFinishedEvent(const char *uuid, bool succeeded)
{
    // Before taking fakeLock: the gauge wrapper takes fakeLock under the reconfiguration lock this check takes.
    bool pending = deviceServiceIsReconfigurationPending(uuid);

    g_mutex_lock(&fakeLock);
    finishedEventCount++;
    finishedEventSucceeded = succeeded;
    pendingWhenFinishedEventSent = pending;
    g_free(finishedEventUuid);
    finishedEventUuid = g_strdup(uuid);
    void (*hook)(const char *) = finishedEventHook;
    g_cond_broadcast(&fakeCond);
    g_mutex_unlock(&fakeLock);

    // Runs as a client's signal handler would: on the reconfiguration task's thread, while the event is being sent.
    if (hook != NULL)
    {
        hook(uuid);
    }
}

void __wrap_sendDeviceReconfigurationCompletedEvent(const char *deviceClass, const char *uuid)
{
    (void) deviceClass;

    RecordReconfigurationFinishedEvent(uuid, true);
}

void __wrap_sendDeviceReconfigurationFailedEvent(const char *deviceClass, const char *uuid)
{
    (void) deviceClass;

    RecordReconfigurationFinishedEvent(uuid, false);
}

void __wrap_sendDeviceRemovedEvent(const char *uuid, const char *deviceClass)
{
    (void) deviceClass;

    g_mutex_lock(&fakeLock);
    removedEventCount++;
    finishedEventsWhenRemoved = finishedEventCount;
    g_cond_broadcast(&fakeCond);
    void (*hook)(const char *) = removedEventHook;
    g_mutex_unlock(&fakeLock);

    // Runs as a client's device-removed handler would: during the removal, after the record is deleted.
    if (hook != NULL)
    {
        hook(uuid);
    }
}

bool __real_jsonDatabaseIsDeviceKnown(const char *uuid);

bool __wrap_jsonDatabaseIsDeviceKnown(const char *uuid)
{
    g_mutex_lock(&fakeLock);
    bool missing = false;

    if (missingRecordUuid != NULL && g_strcmp0(uuid, missingRecordUuid) == 0)
    {
        missing = ++recordChecks == missingRecordOnCheck;
    }

    g_mutex_unlock(&fakeLock);

    return missing == true ? false : __real_jsonDatabaseIsDeviceKnown(uuid);
}

bool __real_jsonDatabaseRemoveDeviceById(const char *uuid);

// With failDeviceRemoval, deleting a device's record fails, as a storage failure would.
bool __wrap_jsonDatabaseRemoveDeviceById(const char *uuid)
{
    if (failDeviceRemoval == true)
    {
        return false;
    }

    return __real_jsonDatabaseRemoveDeviceById(uuid);
}

void __wrap_sendEndpointRemovedEvent(icDeviceEndpoint *endpoint, const char *deviceClass, bool deviceRemoved)
{
    (void) endpoint;
    (void) deviceClass;
    (void) deviceRemoved;
}

void __wrap_sendMetadataUpdatedEvent(icDeviceMetadata *metadata)
{
    g_mutex_lock(&fakeLock);
    void (*hook)(const char *) = metadataHook;
    metadataHook = NULL;
    g_mutex_unlock(&fakeLock);

    // Runs as a client's metadata-updated handler would: on the thread that set the metadata.
    if (hook != NULL)
    {
        hook(metadata->deviceUuid);
    }
}

bool __real_jsonDatabaseReplaceDevice(icDevice *device,
                                      jsonDatabaseReplaceMergeFunc merge,
                                      void *mergeContext,
                                      icDevice **previous);

static bool IsStraddleReadHeld(void)
{
    return straddleReadHeld;
}

static bool IsStraddleReleased(void)
{
    return straddleReleased;
}

static gpointer RunStraddleAction(gpointer data)
{
    void (*action)(void) = (void (*)(void)) data;

    holdReadsOnThisThread = true;
    action();

    return NULL;
}

icDeviceResource *__real_jsonDatabaseGetResourceByUri(const char *uri);

// On the thread running a straddling action, the first read of straddleUri is held, once it has its copy, until
// released: anything done meanwhile (a commit, or another update) lands between the action's read and its save.
icDeviceResource *__wrap_jsonDatabaseGetResourceByUri(const char *uri)
{
    icDeviceResource *resource = __real_jsonDatabaseGetResourceByUri(uri);

    if (holdReadsOnThisThread == true)
    {
        g_mutex_lock(&fakeLock);

        if (straddleUri != NULL && g_strcmp0(uri, straddleUri) == 0 && straddleReadHeld == false)
        {
            straddleReadHeld = true;
            g_cond_broadcast(&fakeCond);
            WaitLocked(IsStraddleReleased, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
        }

        g_mutex_unlock(&fakeLock);
    }

    return resource;
}

// Counts reconfiguration commits. With failDeviceSave, the replacement fails as a storage failure would (the stored
// record is kept); with removeRecordBeforeReplace, the record is deleted just before, as by a removal racing the
// commit. After a successful replacement, runs replacedHook once.
bool __wrap_jsonDatabaseReplaceDevice(icDevice *device,
                                      jsonDatabaseReplaceMergeFunc merge,
                                      void *mergeContext,
                                      icDevice **previous)
{
    g_mutex_lock(&fakeLock);
    deviceSaveCount++;
    bool removeFirst = removeRecordBeforeReplace;
    g_mutex_unlock(&fakeLock);

    if (failDeviceSave == true)
    {
        return false;
    }

    if (removeFirst == true)
    {
        __real_jsonDatabaseRemoveDeviceById(device->uuid);
    }

    void (*straddle)(void) = straddleAction;
    straddleAction = NULL;
    GThread *straddleThread = NULL;

    if (straddle != NULL)
    {
        straddleThread = g_thread_new("straddle", RunStraddleAction, (gpointer) straddle);

        g_mutex_lock(&fakeLock);
        WaitLocked(IsStraddleReadHeld, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
        g_mutex_unlock(&fakeLock);
    }

    bool replaced = __real_jsonDatabaseReplaceDevice(device, merge, mergeContext, previous);

    if (straddleThread != NULL)
    {
        g_mutex_lock(&fakeLock);
        straddleReleased = true;
        g_cond_broadcast(&fakeCond);
        g_mutex_unlock(&fakeLock);

        g_thread_join(straddleThread);
    }

    void (*hook)(void) = replacedHook;
    replacedHook = NULL;

    if (replaced == true && hook != NULL)
    {
        hook();
    }

    return replaced;
}

void __wrap_sendResourceUpdatedEvent(icDeviceResource *resource, cJSON *metadata)
{
    (void) metadata;

    g_mutex_lock(&fakeLock);
    void (*preHook)(const icDeviceResource *) = inResourceUpdatedPreHook == false ? resourceUpdatedPreHook : NULL;
    inResourceUpdatedPreHook = preHook != NULL;
    g_mutex_unlock(&fakeLock);

    if (preHook != NULL)
    {
        preHook(resource);

        g_mutex_lock(&fakeLock);
        inResourceUpdatedPreHook = false;
        g_mutex_unlock(&fakeLock);
    }

    g_mutex_lock(&fakeLock);
    resourceUpdatedEventCount++;
    g_free(lastUpdatedResourceUri);
    lastUpdatedResourceUri = g_strdup(resource->uri);
    g_free(lastUpdatedResourceValue);
    lastUpdatedResourceValue = g_strdup(resource->value);
    lastUpdatedResourceMode = resource->mode;
    g_ptr_array_add(updatedResourceUris, g_strdup(resource->uri));
    g_ptr_array_add(updatedResourceValues, g_strdup(resource->value));
    void (*hook)(const char *) = resourceUpdatedHook;
    resourceUpdatedHook = NULL;
    g_mutex_unlock(&fakeLock);

    // Runs as a client's resource-updated handler would: on the thread sending the event.
    if (hook != NULL)
    {
        hook(resource->deviceUuid);
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* Helpers                                                                                                          */
/* ---------------------------------------------------------------------------------------------------------------- */

static int RemovePath(const char *path, const struct stat *sb, int typeflag, struct FTW *ftwbuf)
{
    (void) sb;
    (void) typeflag;
    (void) ftwbuf;

    return remove(path);
}

static void AddDevice(const char *uuid, uint8_t classVersion)
{
    // No manufacturer/model/version resources: a reconfiguration of this device fails early, before any driver
    // configuration, which is all these tests need to drive its completion.
    icDevice *device = createDevice(uuid, FAKE_DEVICE_CLASS, classVersion, FAKE_DRIVER_NAME, NULL);
    device->uri = stringBuilder("/%s", uuid);

    assert_true(jsonDatabaseAddDevice(device));
    deviceDestroy(device);
}

// With the manufacturer/model/version resources, so a reconfiguration of it goes through driver configuration and
// replaces its record.
static void AddCompleteDevice(const char *uuid, uint8_t classVersion)
{
    icDevice *device = createDevice(uuid, FAKE_DEVICE_CLASS, classVersion, FAKE_DRIVER_NAME, NULL);
    device->uri = stringBuilder("/%s", uuid);

    const char *resources[][2] = {
        {    COMMON_DEVICE_RESOURCE_MANUFACTURER, "maker"},
        {           COMMON_DEVICE_RESOURCE_MODEL, "model"},
        {COMMON_DEVICE_RESOURCE_HARDWARE_VERSION,     "1"},
        {COMMON_DEVICE_RESOURCE_FIRMWARE_VERSION,     "1"}
    };

    for (size_t i = 0; i < G_N_ELEMENTS(resources); i++)
    {
        icDeviceResource *resource = createDeviceResource(device,
                                                          resources[i][0],
                                                          resources[i][1],
                                                          RESOURCE_TYPE_STRING,
                                                          RESOURCE_MODE_READABLE,
                                                          CACHING_POLICY_ALWAYS);
        resource->uri = stringBuilder("%s/r/%s", device->uri, resources[i][0]);
    }

    assert_true(jsonDatabaseAddDevice(device));
    deviceDestroy(device);
}

static uint8_t GetStoredClassVersion(const char *uuid)
{
    icDevice *device = jsonDatabaseGetDeviceById(uuid);
    assert_non_null(device);
    uint8_t version = device->deviceClassVersion;
    deviceDestroy(device);

    return version;
}

static int GetSyncCount(const char *uuid)
{
    g_mutex_lock(&fakeLock);
    int count = GPOINTER_TO_INT(g_hash_table_lookup(syncCounts, uuid));
    g_mutex_unlock(&fakeLock);

    return count;
}

#ifdef OBSERVABILITY_BACKEND_RECORDS_GAUGES
static int64_t GetPendingGaugeValue(void)
{
    g_mutex_lock(&fakeLock);
    int64_t value = lastPendingGaugeValue;
    g_mutex_unlock(&fakeLock);

    return value;
}
#endif

static int GetScheduledCount(void)
{
    g_mutex_lock(&fakeLock);
    int count = scheduledCount;
    g_mutex_unlock(&fakeLock);

    return count;
}

// Run a captured reconfiguration task as the delayed-task thread would.
static void RunScheduledTask(int index)
{
    g_mutex_lock(&fakeLock);
    ScheduledTask task = scheduledTasks[index];
    scheduledTasks[index].consumed = true;
    g_mutex_unlock(&fakeLock);

    assert_false(task.consumed);
    task.func(task.arg);
}

// Runs the captured task only after a canceller has tried (and, with cancelSucceeds false, failed) to cancel it, so
// that canceller is known to be waiting for this task rather than racing it. With probeShutdownWait, the task first
// gives a shutdown that is (correctly) blocked on it time to get past its wait anyway.
static gpointer RunFirstScheduledTaskOnceCancelAttempted(gpointer data)
{
    (void) data;

    g_mutex_lock(&fakeLock);

    bool attempted = WaitLocked(IsCancelAttempted, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);

    if (attempted == true && probeShutdownWait == true)
    {
        shutdownContinuedBeforeTaskRan = WaitLocked(IsCommFailShutdownCalled, BLOCKED_PROBE_USECS);
    }

    const char *requestUuid = requestWhileCancelling;
    bool whileRecordMissing = requestWhileRecordMissing;
    g_mutex_unlock(&fakeLock);

    // While the canceller waits for this (still pending) reconfiguration, as a driver's post-upgrade request might.
    if (attempted == true && requestUuid != NULL)
    {
        icDevice *saved = whileRecordMissing ? jsonDatabaseGetDeviceById(requestUuid) : NULL;

        if (saved != NULL)
        {
            __real_jsonDatabaseRemoveDeviceById(requestUuid);
        }

        deviceServiceReconfigureDevice(requestUuid, 60, NULL, false);

        if (saved != NULL)
        {
            jsonDatabaseAddDevice(saved);
            deviceDestroy(saved);
        }
    }

    g_mutex_lock(&fakeLock);
    ScheduledTask task = scheduledTasks[0];
    scheduledTasks[0].consumed = true;
    taskStartedAt = g_get_monotonic_time();
    g_mutex_unlock(&fakeLock);

    task.func(task.arg);

    return NULL;
}

static gpointer RunReadyCallback(gpointer data)
{
    (void) data;

    readyForDevices();

    return NULL;
}

static gpointer StopClient(gpointer data)
{
    b_core_client_stop(data);

    return NULL;
}

static gpointer RemoveDevice(gpointer data)
{
    bool removed = deviceServiceRemoveDevice(data);

    g_mutex_lock(&fakeLock);
    lastRemovalResult = removed;
    g_mutex_unlock(&fakeLock);

    return NULL;
}

// Finished-event hook: a removal that starts while the completion event is being sent must wait until it has been sent.
static void StartRemovalDuringEvent(const char *uuid)
{
    removalThread = g_thread_new("remove", RemoveDevice, (gpointer) g_intern_string(uuid));

    g_mutex_lock(&fakeLock);
    removalFinishedDuringEvent = WaitLocked(IsDeviceRemovedEventSent, BLOCKED_PROBE_USECS);
    g_mutex_unlock(&fakeLock);
}

static gpointer RequestReconfiguration(gpointer data)
{
    deviceServiceReconfigureDevice(data, 0, NULL, false);

    g_mutex_lock(&fakeLock);
    requestReturned = true;
    g_cond_broadcast(&fakeCond);
    g_mutex_unlock(&fakeLock);

    return NULL;
}

// Finished-event hook: a reconfiguration requested from another thread while this one is finishing must return without
// waiting (the requester may be a thread this handler depends on) and be scheduled straight away.
static void RequestReconfigurationFromOtherThreadDuringEvent(const char *uuid)
{
    requestThread = g_thread_new("request", RequestReconfiguration, (gpointer) g_intern_string(uuid));

    g_mutex_lock(&fakeLock);
    requestReturnedDuringEvent = WaitLocked(IsRequestReturned, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    requestScheduledDuringEvent = scheduledCount >= 2;
    g_mutex_unlock(&fakeLock);

    // Outside fakeLock: the gauge wrapper takes fakeLock under the reconfiguration lock this check takes.
    pendingAfterRequestDuringEvent = deviceServiceIsReconfigurationPending(uuid);
}

// Finished-event hook: a client that requests another reconfiguration from its completion handler.
static void RequestReconfigurationFromHandler(const char *uuid)
{
    deviceServiceReconfigureDevice(uuid, 0, NULL, false);
}

static void RecordMergedCallback(bool result, const char *uuid)
{
    (void) result;
    (void) uuid;

    mergedCallbackCalled = true;
}

// Finished-event hook: two different requests, made while the device is being removed.
static void RequestTwoReconfigurationsFromHandler(const char *uuid)
{
    g_mutex_lock(&fakeLock);
    cancelSucceeds = true; // so teardown can cancel the re-requested one
    g_mutex_unlock(&fakeLock);

    deviceServiceReconfigureDevice(uuid, 0, NULL, false);
    deviceServiceReconfigureDevice(uuid, 60, RecordMergedCallback, false);
}

// Finished-event hook: as above, with the new reconfiguration cancellable (it hasn't started).
static void RequestCancellableReconfigurationFromHandler(const char *uuid)
{
    g_mutex_lock(&fakeLock);
    cancelSucceeds = true;
    g_mutex_unlock(&fakeLock);

    deviceServiceReconfigureDevice(uuid, 0, NULL, false);
}

// Finished-event hook: another thread stops the service while this completion event is being sent. Shutdown must wait
// for the event rather than tear down the event producer under it.
static void StopFromOtherThreadDuringEvent(const char *uuid)
{
    (void) uuid;

    eventStopThread = g_thread_new("stop", StopClient, testClient);

    g_mutex_lock(&fakeLock);
    shutdownPassedDuringEvent = WaitLocked(IsCommFailShutdownCalled, BLOCKED_PROBE_USECS);
    g_mutex_unlock(&fakeLock);
}

// Stops the client as a handler would, recording that it did so (and returned) for the test and its teardown.
static void StopClientAsHandler(void)
{
    g_mutex_lock(&fakeLock);
    stopCalledFromHandler = true;
    g_mutex_unlock(&fakeLock);

    b_core_client_stop(testClient);

    g_mutex_lock(&fakeLock);
    stopReturnedFromHandler = true;
    g_cond_broadcast(&fakeCond);
    g_mutex_unlock(&fakeLock);
}

// Finished-event hook: a client that stops the service from its completion handler.
static void StopClientFromHandler(const char *uuid)
{
    (void) uuid;

    StopClientAsHandler();
}

// A callback on the default main context, dispatched on the service's event thread: stops the client from there.
static gboolean StopClientFromEventLoop(gpointer data)
{
    (void) data;

    StopClientAsHandler();

    return G_SOURCE_REMOVE;
}

// Finished-event hook: a client that removes the device from its completion handler.
static void RemoveDeviceFromHandler(const char *uuid)
{
    assert_true(deviceServiceRemoveDevice(uuid));
}

// Completion callback that leaves no record of the device, as a failed save of the rebuilt device does.
static void RemoveRecordOnCompletion(bool result, const char *uuid)
{
    (void) result;

    assert_true(jsonDatabaseRemoveDeviceById(uuid));
}

// An earlier pass's reconfiguration of this device swapped in its rebuilt record after this pass took its snapshot.
static void ReplaceStaleDeviceWithCurrent(void)
{
    assert_true(jsonDatabaseRemoveDeviceById("stale"));
    AddDevice("stale", CURRENT_CLASS_VERSION);
}

static void ResetFakes(void)
{
    readyForDevices = NULL;
    memset(scheduledTasks, 0, sizeof(scheduledTasks));
    scheduledCount = 0;
    nextHandle = 100;
    failScheduling = false;
    readyWhenScheduled = false;
    startTaskWhenScheduled = false;
    startedTaskThread = NULL;
    lastPendingGaugeValue = -1;
    scheduleOverflowed = false;
    taskStartedAt = 0;
    cancelSucceeds = true;
    cancelCount = 0;
    readyEventCount = 0;
    readyWhenReadyEventSent = false;
    pendingWhenReadyEventSent = false;
    watchedUuid = NULL;
    finishedEventCount = 0;
    finishedEventSucceeded = true;
    pendingWhenFinishedEventSent = true;
    g_clear_pointer(&finishedEventUuid, g_free);
    finishedEventHook = NULL;
    removedEventCount = 0;
    removedEventHook = NULL;
    failDeviceRemoval = false;
    finishedEventsWhenRemoved = -1;
    g_hash_table_remove_all(syncCounts);
    classVersionHook = NULL;
    dropPoolTasks = false;
    pendingWhenSynchronized = false;
    pauseShutdown = false;
    shutdownReleased = false;
    shutdownBegan = false;
    commFailShutdownCalled = false;
    passReachedDevice = false;
    passReleased = false;
    metadataHook = NULL;
    removedFromMetadataHandler = false;
    actFromMetadataHandlerUsecs = 0;
    failDeviceSave = false;
    removeRecordBeforeReplace = false;
    fakeLabelEndpoint = false;
    resourceUpdatedEventCount = 0;
    g_clear_pointer(&lastUpdatedResourceUri, g_free);
    g_clear_pointer(&lastUpdatedResourceValue, g_free);
    lastUpdatedResourceMode = 0;
    g_ptr_array_set_size(updatedResourceUris, 0);
    g_ptr_array_set_size(updatedResourceValues, 0);
    resourceUpdatedHook = NULL;
    replacedHook = NULL;
    reconfigurationFlagAfterReplace = -1;
    fakeExtraResource = false;
    fakeVolatileResource = false;
    fakeQuietResource = false;
    fakeSwitchResource = false;
    fakeLabelDynamic = false;
    fakeSecondEndpoint = false;
    fakeExtraValueIsNull = false;
    labelSilenced = false;
    afterLabelSilenced = NULL;
    lastRemovalResult = false;
    resourceUpdatedPreHook = NULL;
    inResourceUpdatedPreHook = false;
    churnCount = 0;
    straddleAction = NULL;
    straddleUri = NULL;
    straddleReadHeld = false;
    straddleActionResult = false;
    straddleReleased = false;
    completionCount = 0;
    configureCount = 0;
    configureHook = NULL;
    completionResult = false;
    readyDuringStart = false;
    commFailShutdownCount = 0;
    readyEventHook = NULL;
    stopCalledFromHandler = false;
    stopReturnedFromHandler = false;
    probeShutdownWait = false;
    requestWhileCancelling = NULL;
    requestWhileRecordMissing = false;
    missingRecordUuid = NULL;
    missingRecordOnCheck = 0;
    recordChecks = 0;
    shutdownContinuedBeforeTaskRan = false;
    removalThread = NULL;
    removalFinishedDuringEvent = false;
    requestThread = NULL;
    eventStopThread = NULL;
    shutdownPassedDuringEvent = false;
    requestReturned = false;
    requestReturnedDuringEvent = false;
    requestScheduledDuringEvent = false;
    pendingAfterRequestDuringEvent = false;
    mergedCallbackCalled = false;
}

// Creates the fixture's client on its storage directory, as the one under test.
static void CreateClient(Fixture *fixture)
{
    g_autoptr(BCoreInitializeParamsContainer) params = b_core_initialize_params_container_new();
    b_core_initialize_params_container_set_storage_dir(params, fixture->storageDir);

    fixture->client = b_core_client_new(params);
    testClient = fixture->client;
}

static int SetupClient(void **state, bool start)
{
    ResetFakes();

    memset(&fakeDriver, 0, sizeof(fakeDriver));
    fakeDriver.driverName = FAKE_DRIVER_NAME;
    fakeDriver.getDeviceClassVersion = FakeGetDeviceClassVersion;
    fakeDriver.synchronizeDevice = FakeSynchronizeDevice;
    fakeDriver.configureDevice = FakeConfigureDevice;
    fakeDriver.fetchInitialResourceValues = FakeFetchInitialResourceValues;
    fakeDriver.registerResources = FakeRegisterResources;

    Fixture *fixture = g_new0(Fixture, 1);
    fixture->storageDir = g_dir_make_tmp("deviceServiceReconfigurationTestXXXXXX", NULL);
    assert_non_null(fixture->storageDir);

    CreateClient(fixture);

    if (start == true)
    {
        assert_true(b_core_client_start(fixture->client));
        assert_non_null(readyForDevices);
    }

    *state = fixture;

    return 0;
}

static int SetupService(void **state)
{
    return SetupClient(state, true);
}

// The client is created but not started; the test starts it.
static int SetupServiceUnstarted(void **state)
{
    return SetupClient(state, false);
}

static int TeardownService(void **state)
{
    Fixture *fixture = *state;

    if (fixture->stopped == false)
    {
        b_core_client_stop(fixture->client);
    }

    g_object_unref(fixture->client);
    nftw(fixture->storageDir, RemovePath, 16, FTW_DEPTH | FTW_PHYS);
    g_free(fixture->storageDir);
    g_free(fixture);

    // Exceeding the fake's capacity would silently look like a scheduling failure.
    if (scheduleOverflowed == true)
    {
        print_error("more than %d reconfigurations were scheduled\n", MAX_SCHEDULED_TASKS);

        return -1;
    }

    return 0;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* Tests                                                                                                            */
/* ---------------------------------------------------------------------------------------------------------------- */

// A device needing reconfiguration is pending before readiness is observable, and the startup failure fallback
// synchronizes it once its reconfiguration fails.
static void test_startupPassFlagsDevicesBeforePublishingReadiness(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    AddDevice("current", CURRENT_CLASS_VERSION);
    watchedUuid = "stale";

    assert_false(deviceServiceIsReadyForDeviceOperation());

    readyForDevices();

    assert_true(deviceServiceIsReadyForDeviceOperation());
    assert_int_equal(GetScheduledCount(), 1);
    assert_false(readyWhenScheduled);
    assert_int_equal(readyEventCount, 1);
    assert_true(readyWhenReadyEventSent);
    assert_true(pendingWhenReadyEventSent);
    assert_true(deviceServiceIsReconfigurationPending("stale"));
    assert_false(deviceServiceIsReconfigurationPending("current"));

    // Only the up-to-date device is synchronized by the pass; reconfiguration covers the other.
    assert_int_equal(GetSyncCount("current"), 1);
    assert_int_equal(GetSyncCount("stale"), 0);

    RunScheduledTask(0);

    assert_int_equal(finishedEventCount, 1);
    assert_string_equal(finishedEventUuid, "stale");
    assert_false(finishedEventSucceeded);
    assert_false(pendingWhenFinishedEventSent);
    assert_false(deviceServiceIsReconfigurationPending("stale"));
    assert_int_equal(GetSyncCount("stale"), 1);
}

static void BlockUntilShutdownBegins(void)
{
    g_mutex_lock(&fakeLock);
    passReachedDevice = true;
    g_cond_broadcast(&fakeCond);
    WaitLocked(IsShutdownBegun, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    g_mutex_unlock(&fakeLock);
}

// Class version hook: holds the startup pass at its first device until the test releases it.
static void HoldPassUntilReleased(void)
{
    g_mutex_lock(&fakeLock);
    passReachedDevice = true;
    g_cond_broadcast(&fakeCond);
    WaitLocked(IsPassReleased, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    g_mutex_unlock(&fakeLock);
}

// Ready-event hook: a client that stops the service from its status-changed handler.
static void StopClientFromReadyHandler(void)
{
    StopClientAsHandler();
}

// Shutdown waits for a startup pass in progress before tearing down the drivers and thread pool it uses.
static void test_shutdownWaitsForStartupPassInProgress(void **state)
{
    Fixture *fixture = *state;

    AddDevice("stale", STALE_CLASS_VERSION);
    classVersionHook = HoldPassUntilReleased;

    GThread *passThread = g_thread_new("readyPass", RunReadyCallback, NULL);

    g_mutex_lock(&fakeLock);
    bool passAtDevice = WaitLocked(IsPassAtDevice, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    g_mutex_unlock(&fakeLock);

    GThread *stopThread = g_thread_new("stop", StopClient, fixture->client);

    g_mutex_lock(&fakeLock);
    bool shutdownPassedDuringPass = WaitLocked(IsCommFailShutdownCalled, BLOCKED_PROBE_USECS);
    passReleased = true;
    g_cond_broadcast(&fakeCond);
    g_mutex_unlock(&fakeLock);

    g_thread_join(passThread);
    g_thread_join(stopThread);
    fixture->stopped = true;

    assert_true(passAtDevice);
    assert_false(shutdownPassedDuringPass);
    assert_int_equal(GetScheduledCount(), 0);
    assert_int_equal(readyEventCount, 0);
}

// A client may stop the service from its ready-event handler; shutdown must not wait for the pass it is in.
static void test_stopFromReadyEventHandlerDoesNotWaitForItself(void **state)
{
    Fixture *fixture = *state;

    AddDevice("current", CURRENT_CLASS_VERSION);
    readyEventHook = StopClientFromReadyHandler;
    gint64 start = g_get_monotonic_time();

    readyForDevices();
    fixture->stopped = stopCalledFromHandler;

    assert_true(stopReturnedFromHandler);
    assert_true(g_get_monotonic_time() - start < WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    assert_int_equal(readyEventCount, 1);
}

// A client may stop the service from a callback the service's event loop dispatches (for example a signal handler, or
// an idle callback when the client runs no loop of its own); stopping must not wait for that loop to return.
static void test_stopFromEventLoopCallbackReturns(void **state)
{
    Fixture *fixture = *state;

    g_idle_add(StopClientFromEventLoop, NULL);

    g_mutex_lock(&fakeLock);
    bool returned = WaitLocked(IsStopReturnedFromHandler, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    fixture->stopped = stopCalledFromHandler;
    g_mutex_unlock(&fakeLock);

    assert_true(returned);
}

// Stopping again after the client was stopped from its event loop (as a host might at exit) is harmless.
static void test_stopAgainAfterStopFromEventLoop(void **state)
{
    Fixture *fixture = *state;

    g_idle_add(StopClientFromEventLoop, NULL);

    g_mutex_lock(&fakeLock);
    bool returned = WaitLocked(IsStopReturnedFromHandler, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    fixture->stopped = stopCalledFromHandler;
    g_mutex_unlock(&fakeLock);

    assert_true(returned);

    b_core_client_stop(fixture->client);
}

// Stopping a stopped client does nothing: teardown isn't repeated.
static void test_secondStopDoesNothing(void **state)
{
    Fixture *fixture = *state;

    b_core_client_stop(fixture->client);
    fixture->stopped = true;
    b_core_client_stop(fixture->client);

    assert_int_equal(commFailShutdownCount, 1);
}

// A ready-event handler may stop the client while readiness is delivered from within start; start then reports failure
// rather than carrying on with a stopped service.
static void test_stopFromReadyHandlerDuringStart(void **state)
{
    Fixture *fixture = *state;

    readyDuringStart = true;
    readyEventHook = StopClientFromReadyHandler;

    gboolean started = b_core_client_start(fixture->client);
    fixture->stopped = stopCalledFromHandler;

    assert_true(stopReturnedFromHandler);
    assert_false(started);
    assert_int_equal(readyEventCount, 1);
}

// Metadata-updated hooks: remove the device, or stop the client, from the handler of the metadata-updated event a
// running reconfiguration sends (on its own thread), timing how long that takes.
static void RemoveDeviceFromMetadataHandler(const char *uuid)
{
    gint64 start = g_get_monotonic_time();
    bool removed = deviceServiceRemoveDevice(uuid);

    g_mutex_lock(&fakeLock);
    removedFromMetadataHandler = removed;
    actFromMetadataHandlerUsecs = g_get_monotonic_time() - start;
    g_mutex_unlock(&fakeLock);
}

static void StopClientFromMetadataHandler(const char *uuid)
{
    (void) uuid;

    gint64 start = g_get_monotonic_time();
    StopClientAsHandler();

    g_mutex_lock(&fakeLock);
    actFromMetadataHandlerUsecs = g_get_monotonic_time() - start;
    g_mutex_unlock(&fakeLock);
}

// A reconfiguration completion callback that records its result.
static void RecordCompletion(bool result, const char *deviceUuid)
{
    (void) deviceUuid;

    g_mutex_lock(&fakeLock);
    completionCount++;
    completionResult = result;
    g_mutex_unlock(&fakeLock);
}

// Replaced hook: records whether the reconfiguration-required flag is stored right after the replacement.
static void RecordFlagAfterReplace(void)
{
    g_autofree char *flag = NULL;
    deviceServiceGetMetadata("/complete/m/" COMMON_DEVICE_METADATA_RECONFIGURATION_REQUIRED, &flag);
    reconfigurationFlagAfterReplace = flag != NULL ? 1 : 0;
}

// A successful reconfiguration replaces the device's record, clearing its reconfiguration-required flag in the same
// write, and reports success once it is no longer pending.
static void test_reconfigurationReplacesDeviceAndReportsSuccess(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    assert_int_equal(GetScheduledCount(), 1);
    replacedHook = RecordFlagAfterReplace;

    RunScheduledTask(0);

    assert_int_equal(reconfigurationFlagAfterReplace, 0);
    g_autofree char *flag = NULL;
    deviceServiceGetMetadata("/complete/m/" COMMON_DEVICE_METADATA_RECONFIGURATION_REQUIRED, &flag);
    assert_null(flag);
    assert_int_equal(deviceSaveCount, 1);

    assert_int_equal(completionCount, 1);
    assert_true(completionResult);
    assert_int_equal(finishedEventCount, 1);
    assert_true(finishedEventSucceeded);
    assert_false(pendingWhenFinishedEventSent);
    assert_false(deviceServiceIsReconfigurationPending("complete"));
    assert_int_equal(GetStoredClassVersion("complete"), CURRENT_CLASS_VERSION);
    assert_int_equal(GetSyncCount("complete"), 0);
}

// A reconfiguration whose rebuilt device can't be saved is reported as a failure, keeps the stored record, and doesn't
// leave the device pending.
static void test_reconfigurationSaveFailureNotReportedAsSuccess(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    failDeviceSave = true;

    RunScheduledTask(0);

    assert_int_equal(completionCount, 1);
    assert_false(completionResult);
    assert_int_equal(finishedEventCount, 1);
    assert_false(finishedEventSucceeded);
    assert_true(jsonDatabaseIsDeviceKnown("complete"));
    assert_int_equal(GetStoredClassVersion("complete"), STALE_CLASS_VERSION);
    assert_false(deviceServiceIsReconfigurationPending("complete"));
}

// A removal made from a handler of the metadata-updated event a running reconfiguration sends doesn't wait for that
// reconfiguration (it can't finish until the handler returns), and the reconfiguration then stops without saving the
// removed device back or sending a configuration event, reporting failure to its caller.
static void test_removalFromRunningReconfigurationsMetadataHandler(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    metadataHook = RemoveDeviceFromMetadataHandler;

    RunScheduledTask(0);

    assert_int_equal(completionCount, 1);
    assert_false(completionResult);
    assert_true(removedFromMetadataHandler);
    assert_true(actFromMetadataHandlerUsecs < WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    assert_int_equal(removedEventCount, 1);
    assert_int_equal(finishedEventCount, 0);
    assert_int_equal(configureCount, 0);
    assert_false(deviceServiceIsReconfigurationPending("complete"));
    assert_false(jsonDatabaseIsDeviceKnown("complete"));
}

// Likewise a stop made from that handler: it doesn't wait for the reconfiguration, which then stops without going on,
// reporting failure to its caller.
static void test_stopFromRunningReconfigurationsMetadataHandler(void **state)
{
    Fixture *fixture = *state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    metadataHook = StopClientFromMetadataHandler;

    RunScheduledTask(0);
    fixture->stopped = stopCalledFromHandler;

    assert_int_equal(completionCount, 1);
    assert_false(completionResult);
    assert_true(stopReturnedFromHandler);
    assert_true(actFromMetadataHandlerUsecs < WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    assert_int_equal(finishedEventCount, 0);
    assert_int_equal(configureCount, 0);
}

static GThread *configureRemoveThread;

// Configure hooks, each run while the driver is configuring the device:
// - a removal of the device begins on another thread and, unable to cancel the running task, waits for it;
static void RemoveCompleteDeviceElsewhereDuringConfigure(void)
{
    configureRemoveThread = g_thread_new("remove", RemoveDevice, "complete");

    g_mutex_lock(&fakeLock);
    WaitLocked(IsCancelAttempted, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    g_mutex_unlock(&fakeLock);
}

// - the client is stopped on the task's own thread (as from a handler of an event the driver sends while configuring);
static void StopClientDuringConfigure(void)
{
    StopClientAsHandler();
}

// - shutdown begins on another thread and is held just after it has begun (before it asks reconfigurations to stop or
//   cleans up the database);
static GThread *configureStopThread;

static void BeginStopElsewhereDuringConfigure(void)
{
    g_mutex_lock(&fakeLock);
    pauseShutdown = true;
    g_mutex_unlock(&fakeLock);

    configureStopThread = g_thread_new("stop", StopClient, testClient);

    g_mutex_lock(&fakeLock);
    WaitLocked(IsShutdownBegun, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    g_mutex_unlock(&fakeLock);
}

// - the device's record is deleted, as by a removal that gave up waiting for this reconfiguration.
static void DeleteRecordDuringConfigure(void)
{
    __real_jsonDatabaseRemoveDeviceById("complete");
}

// Sets up a reconfiguration of a complete device that will reach driver configuration, with the given configure hook.
static void PrepareReconfigurationReachingConfigure(void (*hook)(void))
{
    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    configureHook = hook;

    g_mutex_lock(&fakeLock);
    deviceSaveCount = 0;
    g_mutex_unlock(&fakeLock);
}

// Gives the stored device an endpoint (with no resources).
static void AddStoredEndpoint(const char *uuid, const char *endpointId)
{
    icDevice *device = jsonDatabaseGetDeviceById(uuid);
    assert_non_null(device);
    icDeviceEndpoint *endpoint = createEndpoint(device, endpointId, "fakeProfile", true);
    endpoint->uri = stringBuilder("%s/ep/%s", device->uri, endpointId);
    assert_true(jsonDatabaseRemoveDeviceById(uuid));
    assert_true(jsonDatabaseAddDevice(device));
    deviceDestroy(device);
}

// A stored device with endpoint FAKE_ENDPOINT_ID but no label resource, as before a profile version that adds one.
static void AddCompleteDeviceWithEndpoint(const char *uuid, uint8_t classVersion)
{
    AddCompleteDevice(uuid, classVersion);
    AddStoredEndpoint(uuid, FAKE_ENDPOINT_ID);
}

static gchar *GetStoredResourceValue(const char *uri)
{
    icDeviceResource *resource = deviceServiceGetResourceByUri(uri);
    gchar *value = resource != NULL ? g_strdup(resource->value) : NULL;
    resourceDestroy(resource);

    return value;
}

// Asserts the values of the resource-updated events sent for uri, in order: expectedCount of them, from the arguments.
static void AssertUpdatedValues(const char *uri, int expectedCount, ...)
{
    g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func(g_free);

    // Copied under the lock and checked after it, so a failed assertion doesn't leave the lock held.
    g_mutex_lock(&fakeLock);

    for (guint i = 0; i < updatedResourceUris->len; i++)
    {
        if (g_strcmp0(g_ptr_array_index(updatedResourceUris, i), uri) == 0)
        {
            g_ptr_array_add(values, g_strdup(g_ptr_array_index(updatedResourceValues, i)));
        }
    }

    g_mutex_unlock(&fakeLock);

    assert_int_equal(values->len, expectedCount);

    va_list expected;
    va_start(expected, expectedCount);

    for (guint i = 0; i < values->len; i++)
    {
        const char *expectedValue = va_arg(expected, const char *);

        if (g_strcmp0(g_ptr_array_index(values, i), expectedValue) != 0)
        {
            va_end(expected);
            fail_msg("event %u for %s: expected %s, got %s",
                     i,
                     uri,
                     stringCoalesce(expectedValue),
                     stringCoalesce(g_ptr_array_index(values, i)));
        }
    }

    va_end(expected);
}

static int CountUpdatedEvents(const char *uri)
{
    int count = 0;

    g_mutex_lock(&fakeLock);

    for (guint i = 0; i < updatedResourceUris->len; i++)
    {
        if (g_strcmp0(g_ptr_array_index(updatedResourceUris, i), uri) == 0)
        {
            count++;
        }
    }

    g_mutex_unlock(&fakeLock);

    return count;
}

static void UpdateLabelDuringConfigure(void)
{
    // As a driver reporting the device's name while it is being reconfigured: the stored record has no label yet.
    updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, "Hallway", NULL);
}

static void WriteMetadataDuringConfigure(void)
{
    assert_true(deviceServiceSetMetadata("/complete/m/custom", "written during reconfiguration"));
}

// An update made while the reconfiguration runs, to a resource only the rebuilt device has, is replayed onto the
// rebuilt record and reported with resource-updated.
static void test_reconfigurationReplaysUpdateMadeWhileItRuns(void **state)
{
    (void) state;

    AddCompleteDeviceWithEndpoint("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    configureHook = UpdateLabelDuringConfigure;

    RunScheduledTask(0);

    assert_true(completionResult);
    g_autofree gchar *label = GetStoredResourceValue(FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_string_equal(label, "Hallway");
    assert_int_equal(CountUpdatedEvents(FAKE_ENDPOINT_LABEL_URI("complete")), 1);
    assert_string_equal(lastUpdatedResourceUri, FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_string_equal(lastUpdatedResourceValue, "Hallway");
}

// Updates are recorded only while the reconfiguration runs: one made while it is merely scheduled is not replayed.
static void test_reconfigurationIgnoresUpdatesMadeBeforeItRuns(void **state)
{
    (void) state;

    AddCompleteDeviceWithEndpoint("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    UpdateLabelDuringConfigure();

    RunScheduledTask(0);

    assert_true(completionResult);
    g_autofree gchar *label = GetStoredResourceValue(FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_string_equal(label, FAKE_DEFAULT_LABEL);
}

static void UpdateLabelFromMetadataHandler(const char *uuid)
{
    updateResource(uuid, FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, "Hallway", NULL);
}

// An update made once the task runs but before it takes its snapshot (here from a handler of the metadata-updated event
// the task sends first) is replayed like any other made while it runs.
static void test_reconfigurationReplaysUpdateMadeBeforeItsSnapshot(void **state)
{
    (void) state;

    AddCompleteDeviceWithEndpoint("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    metadataHook = UpdateLabelFromMetadataHandler;

    RunScheduledTask(0);

    assert_true(completionResult);
    g_autofree gchar *label = GetStoredResourceValue(FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_string_equal(label, "Hallway");
}

static void UpdateLabelRepeatedlyDuringConfigure(void)
{
    for (int i = 0; i < 100; i++)
    {
        updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, i % 2 == 0 ? "Even" : "Odd", NULL);
    }

    updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, "Final", NULL);
}

// Of many updates of one resource made while the reconfiguration runs, the latest is replayed and reported, once.
static void test_reconfigurationReplaysLatestOfRepeatedUpdates(void **state)
{
    (void) state;

    AddCompleteDeviceWithEndpoint("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    configureHook = UpdateLabelRepeatedlyDuringConfigure;

    RunScheduledTask(0);

    assert_true(completionResult);
    g_autofree gchar *label = GetStoredResourceValue(FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_string_equal(label, "Final");
    assert_int_equal(CountUpdatedEvents(FAKE_ENDPOINT_LABEL_URI("complete")), 1);
    assert_string_equal(lastUpdatedResourceValue, "Final");
}

// Gives the stored device a device-level resource.
static void AddStoredResource(const char *uuid,
                              const char *resourceId,
                              const char *value,
                              uint8_t mode,
                              ResourceCachingPolicy cachingPolicy)
{
    icDevice *device = jsonDatabaseGetDeviceById(uuid);
    assert_non_null(device);
    icDeviceResource *resource =
        createDeviceResource(device, resourceId, value, RESOURCE_TYPE_STRING, mode, cachingPolicy);
    resource->uri = stringBuilder("%s/r/%s", device->uri, resourceId);
    assert_true(jsonDatabaseRemoveDeviceById(uuid));
    assert_true(jsonDatabaseAddDevice(device));
    deviceDestroy(device);
}

// Gives the stored device the never-cached, event-only resource the fake driver adds with fakeVolatileResource.
static void AddVolatileResource(const char *uuid)
{
    AddStoredResource(uuid, FAKE_VOLATILE_RESOURCE_ID, NULL, RESOURCE_MODE_EMIT_EVENTS, CACHING_POLICY_NEVER);
}

static void ReportVolatileValueDuringConfigure(void)
{
    // As a driver reporting an event-only value (a button press, say) while the device is being reconfigured.
    updateResource("complete", NULL, FAKE_VOLATILE_RESOURCE_ID, "pressed", NULL);
}

// A never-cached value reported while the reconfiguration runs is reported once, by updateResource(), and is neither
// stored by the replay nor reported again after the commit; nor is the rebuilt device's default for it reported.
static void test_reconfigurationDoesNotReplayOrReportNeverCachedValues(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    AddVolatileResource("complete");
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeVolatileResource = true;
    configureHook = ReportVolatileValueDuringConfigure;

    RunScheduledTask(0);

    assert_true(completionResult);
    assert_int_equal(CountUpdatedEvents(FAKE_VOLATILE_URI("complete")), 1);
    icDeviceResource *stored = jsonDatabaseGetResourceByUri(FAKE_VOLATILE_URI("complete"));
    assert_non_null(stored);
    assert_string_equal(stored->value, FAKE_VOLATILE_DEFAULT);
    resourceDestroy(stored);
}

static void AddCustomizedCompleteDevice(const char *uuid, uint8_t classVersion);

static void ReportSwitchOnDuringConfigure(void)
{
    // As a driver reporting a never-cached value that doesn't emit events (an on/off state, say); updateResource()
    // stores it.
    updateResource("complete", NULL, FAKE_SWITCH_RESOURCE_ID, "on", NULL);
}

// A never-cached value that doesn't emit events, reported while the reconfiguration runs, is stored by updateResource()
// and so is replayed onto the rebuilt record, without an event.
static void test_reconfigurationReplaysStoredNeverCachedValue(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    AddStoredResource(
        "complete", FAKE_SWITCH_RESOURCE_ID, FAKE_SWITCH_DEFAULT, RESOURCE_MODE_READWRITEABLE, CACHING_POLICY_NEVER);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeSwitchResource = true;
    configureHook = ReportSwitchOnDuringConfigure;

    RunScheduledTask(0);

    assert_true(completionResult);
    icDeviceResource *stored = jsonDatabaseGetResourceByUri(FAKE_SWITCH_URI("complete"));
    assert_non_null(stored);
    assert_string_equal(stored->value, "on");
    resourceDestroy(stored);
    assert_int_equal(CountUpdatedEvents(FAKE_SWITCH_URI("complete")), 0);
}

// The device service's private RECONFIGURATION_EVENT_RESEND_LIMIT: how many times its change events re-send a value
// that changes again before each re-send. CHURN_LIMIT must stay above it, so the churn outlasts the re-sends.
#define EXPECTED_RESEND_LIMIT 8
#define CHURN_LIMIT           50

// Resource-updated pre-hook: the label changes again just before each of its events reaches clients.
static void ChurnLabelBeforeEachEvent(const icDeviceResource *resource)
{
    if (g_strcmp0(resource->uri, FAKE_ENDPOINT_LABEL_URI("complete")) != 0 || churnCount >= CHURN_LIMIT)
    {
        return;
    }

    g_autofree gchar *value = g_strdup_printf("v%d", ++churnCount);
    updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, value, NULL);
}

// When the value keeps changing faster than the change events can re-send it, they stop after a bounded number of
// re-sends, leaving the last event older than the stored value, and the reconfiguration completes. Nothing more is sent
// for the resource until its value next changes: an unchanged report sends nothing, a changed one sends its value.
static void test_reconfigurationStopsResendingValueThatKeepsChanging(void **state)
{
    (void) state;

    AddCompleteDeviceWithEndpoint("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    resourceUpdatedPreHook = ChurnLabelBeforeEachEvent;

    RunScheduledTask(0);
    resourceUpdatedPreHook = NULL;

    assert_true(completionResult);
    assert_int_equal(finishedEventCount, 1);
    // The first send and each re-send are preceded by a churn, whose report sends its own event.
    assert_int_equal(churnCount, EXPECTED_RESEND_LIMIT + 1);
    assert_int_equal(CountUpdatedEvents(FAKE_ENDPOINT_LABEL_URI("complete")), 2 * churnCount);
    g_autofree gchar *stored = GetStoredResourceValue(FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_non_null(stored);
    assert_string_equal(lastUpdatedResourceUri, FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_string_not_equal(lastUpdatedResourceValue, stored);
    int events = resourceUpdatedEventCount;

    updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, stored, NULL);
    assert_int_equal(resourceUpdatedEventCount, events);

    updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, "Changed", NULL);
    assert_int_equal(resourceUpdatedEventCount, events + 1);
    assert_string_equal(lastUpdatedResourceValue, "Changed");
}

// Resource-updated pre-hook, once: just before the label's first event reaches clients (after the change events read
// it), a client stops it emitting events, which sends the label's value as read by the mode change.
static void SilenceLabel(const icDeviceResource *resource)
{
    if (g_strcmp0(resource->uri, FAKE_ENDPOINT_LABEL_URI("complete")) != 0 || labelSilenced == true)
    {
        return;
    }

    labelSilenced = true;
    assert_true(deviceServiceChangeResourceMode(FAKE_ENDPOINT_LABEL_URI("complete"), RESOURCE_MODE_READWRITEABLE));
}

// As SilenceLabel(), and the device then reports a new value, which is stored without an event.
static void SilenceLabelThenChangeIt(const icDeviceResource *resource)
{
    bool silenced = labelSilenced;

    SilenceLabel(resource);

    if (silenced == false && labelSilenced == true)
    {
        updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, "Porch", NULL);
    }
}

// Runs the scheduled reconfiguration of a device whose rebuild adds the label, with preHook before each event.
static void ReconfigureAddingLabel(void (*preHook)(const icDeviceResource *resource))
{
    AddCompleteDeviceWithEndpoint("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    resourceUpdatedPreHook = preHook;

    RunScheduledTask(0);
    resourceUpdatedPreHook = NULL;

    assert_true(completionResult);
    assert_true(labelSilenced);
}

// A resource silenced after the change events read it, whose value then changes, gets the stored resource once more:
// the event sent from that read follows the mode change's own, and would otherwise be the last.
static void test_reconfigurationEndsWithStoredValueOnceResourceNoLongerEmitsEvents(void **state)
{
    (void) state;

    ReconfigureAddingLabel(SilenceLabelThenChangeIt);

    g_autofree gchar *stored = GetStoredResourceValue(FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_string_equal(stored, "Porch");
    // The mode change's own event, the event sent from the read before it, and the stored resource.
    AssertUpdatedValues(FAKE_ENDPOINT_LABEL_URI("complete"), 3, FAKE_DEFAULT_LABEL, FAKE_DEFAULT_LABEL, "Porch");
    assert_string_equal(lastUpdatedResourceUri, FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_int_equal(lastUpdatedResourceMode & RESOURCE_MODE_EMIT_EVENTS, 0);
}

// A resource silenced after the change events read it, whose value doesn't change, gets the stored resource once more
// too: the event sent from that read, which still says the resource emits events, would otherwise be the last.
static void test_reconfigurationEndsWithStoredModeForSilencedUnchangedResource(void **state)
{
    (void) state;

    ReconfigureAddingLabel(SilenceLabel);

    // The mode change's own event, the event sent from the read before it, and the stored resource.
    AssertUpdatedValues(
        FAKE_ENDPOINT_LABEL_URI("complete"), 3, FAKE_DEFAULT_LABEL, FAKE_DEFAULT_LABEL, FAKE_DEFAULT_LABEL);
    assert_string_equal(lastUpdatedResourceUri, FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_int_equal(lastUpdatedResourceMode & RESOURCE_MODE_EMIT_EVENTS, 0);
}

// Resource-updated pre-hook: SilenceLabelThenChangeIt(), then, just before the label's next event (the one sent from a
// read of the silenced label), afterLabelSilenced once.
static void SilenceLabelThenActAgain(const icDeviceResource *resource)
{
    if (g_strcmp0(resource->uri, FAKE_ENDPOINT_LABEL_URI("complete")) != 0)
    {
        return;
    }

    if (labelSilenced == false)
    {
        SilenceLabelThenChangeIt(resource);

        return;
    }

    void (*action)(void) = afterLabelSilenced;
    afterLabelSilenced = NULL;

    if (action != NULL)
    {
        action();
    }
}

// A client turns the label's events back on (its mode change sends the label), and the device reports a new value,
// which is announced.
static void TurnLabelEventsBackOnThenChangeIt(void)
{
    assert_true(deviceServiceChangeResourceMode(FAKE_ENDPOINT_LABEL_URI("complete"),
                                                RESOURCE_MODE_READWRITEABLE | RESOURCE_MODE_EMIT_EVENTS));
    updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, "Garden", NULL);
}

// The device reports a new value of the silenced label (not announced), and a client changes its mode again (which
// sends the label).
static void ChangeLabelThenItsModeAgain(void)
{
    updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, "Garden", NULL);
    assert_true(deviceServiceChangeResourceMode(FAKE_ENDPOINT_LABEL_URI("complete"),
                                                RESOURCE_MODE_READWRITEABLE | RESOURCE_MODE_DYNAMIC));
}

// The device reports a new value of the silenced label, with no mode change.
static void ChangeSilencedLabel(void)
{
    updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, "Garden", NULL);
}

// Once a client has silenced a resource, the change events send it again only for its mode, with the value stored when
// the loop reads it again: a value reported after that read, with no change of mode, is not announced, as for any
// resource that doesn't emit events.
static void test_reconfigurationResendsSilencedResourceOnlyForMode(void **state)
{
    (void) state;

    afterLabelSilenced = ChangeSilencedLabel;
    ReconfigureAddingLabel(SilenceLabelThenActAgain);

    assert_null(afterLabelSilenced);
    g_autofree gchar *stored = GetStoredResourceValue(FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_string_equal(stored, "Garden");
    // The mode change's own event, the loop's first, and the loop's event carrying the silenced mode; none for
    // "Garden".
    AssertUpdatedValues(FAKE_ENDPOINT_LABEL_URI("complete"), 3, FAKE_DEFAULT_LABEL, FAKE_DEFAULT_LABEL, "Porch");
    assert_string_equal(lastUpdatedResourceUri, FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_int_equal(lastUpdatedResourceMode & RESOURCE_MODE_EMIT_EVENTS, 0);
}

// Events turned back on, and a newer value announced, between the read of the silenced label and the event sent from
// it: that event is followed by another read, so the last event carries the stored value and mode.
static void test_reconfigurationEndsWithStoredResourceWhenEventsTurnBackOn(void **state)
{
    (void) state;

    afterLabelSilenced = TurnLabelEventsBackOnThenChangeIt;
    ReconfigureAddingLabel(SilenceLabelThenActAgain);

    assert_null(afterLabelSilenced);
    // Silencing: the mode change's event and the loop's first. Turning events back on: the mode change's event and the
    // report's. Then the loop's event from its read of the silenced label, and the stored resource.
    AssertUpdatedValues(FAKE_ENDPOINT_LABEL_URI("complete"),
                        6,
                        FAKE_DEFAULT_LABEL,
                        FAKE_DEFAULT_LABEL,
                        "Porch",
                        "Garden",
                        "Porch",
                        "Garden");
    assert_string_equal(lastUpdatedResourceUri, FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_true((lastUpdatedResourceMode & RESOURCE_MODE_EMIT_EVENTS) != 0);
}

// A newer value stored, and the mode changed again, between the read of the silenced label and the event sent from it:
// the last event carries the stored value and mode.
static void test_reconfigurationEndsWithStoredResourceAfterSecondModeChange(void **state)
{
    (void) state;

    afterLabelSilenced = ChangeLabelThenItsModeAgain;
    ReconfigureAddingLabel(SilenceLabelThenActAgain);

    assert_null(afterLabelSilenced);
    // Silencing: the mode change's event and the loop's first. The second mode change's event, the loop's event from
    // its read of the silenced label, and the stored resource.
    AssertUpdatedValues(
        FAKE_ENDPOINT_LABEL_URI("complete"), 5, FAKE_DEFAULT_LABEL, FAKE_DEFAULT_LABEL, "Garden", "Porch", "Garden");
    assert_string_equal(lastUpdatedResourceUri, FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_true((lastUpdatedResourceMode & RESOURCE_MODE_DYNAMIC) != 0);
    assert_int_equal(lastUpdatedResourceMode & RESOURCE_MODE_EMIT_EVENTS, 0);
}

// Resource-updated handler: a client stops the label emitting events (which sends the label's current value once).
static void SilenceLabelFromResourceUpdatedHandler(const char *uuid)
{
    (void) uuid;

    assert_true(deviceServiceChangeResourceMode(FAKE_ENDPOINT_LABEL_URI("complete"), RESOURCE_MODE_READWRITEABLE));
}

// A resource that a handler of an earlier change event made stop emitting events gets no change event of its own:
// each one is sent only if the stored resource still gets change events.
static void test_reconfigurationSkipsResourceSilencedBeforeItsEvent(void **state)
{
    (void) state;

    AddCompleteDeviceWithEndpoint("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    fakeExtraResource = true;
    resourceUpdatedHook = SilenceLabelFromResourceUpdatedHandler;

    RunScheduledTask(0);

    assert_true(completionResult);
    assert_null(resourceUpdatedHook);
    // The device's resources are reported before its endpoints', so the handler ran from the extra resource's event.
    assert_int_equal(CountUpdatedEvents(FAKE_EXTRA_URI("complete")), 1);
    // Only the mode change's own event.
    assert_int_equal(CountUpdatedEvents(FAKE_ENDPOINT_LABEL_URI("complete")), 1);
}

// Each endpoint present in both records reports its own changes, not only the first.
static void test_reconfigurationReportsEachSharedEndpoint(void **state)
{
    (void) state;

    AddCompleteDeviceWithEndpoint("complete", STALE_CLASS_VERSION);
    AddStoredEndpoint("complete", FAKE_SECOND_ENDPOINT_ID);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    fakeSecondEndpoint = true;

    RunScheduledTask(0);

    assert_true(completionResult);
    assert_int_equal(CountUpdatedEvents(FAKE_ENDPOINT_LABEL_URI("complete")), 1);
    assert_int_equal(CountUpdatedEvents(FAKE_SECOND_LABEL_URI("complete")), 1);
}

// A value the reconfiguration clears (to no value) is reported, once.
static void test_reconfigurationReportsValueClearedToNull(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    AddStoredResource("complete",
                      FAKE_EXTRA_RESOURCE_ID,
                      STORED_EXTRA_VALUE,
                      RESOURCE_MODE_READABLE | RESOURCE_MODE_EMIT_EVENTS,
                      CACHING_POLICY_ALWAYS);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeExtraResource = true;
    fakeExtraValueIsNull = true;

    RunScheduledTask(0);

    assert_true(completionResult);
    assert_int_equal(CountUpdatedEvents(FAKE_EXTRA_URI("complete")), 1);
    assert_string_equal(lastUpdatedResourceUri, FAKE_EXTRA_URI("complete"));
    assert_null(lastUpdatedResourceValue);
}

static void UpdateOtherDeviceDuringConfigure(void)
{
    updateResource("other", NULL, COMMON_DEVICE_RESOURCE_MODEL, "other model", NULL);
}

// A report for a device that isn't being reconfigured, made while another device is, is stored as usual.
static void test_updateOfOtherDeviceDuringReconfigurationIsStored(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    AddCompleteDevice("other", CURRENT_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    configureHook = UpdateOtherDeviceDuringConfigure;

    RunScheduledTask(0);

    assert_true(completionResult);
    g_autofree gchar *model = GetStoredResourceValue("/other/r/" COMMON_DEVICE_RESOURCE_MODEL);
    assert_string_equal(model, "other model");
    // ...and isn't replayed onto the device being reconfigured, which has the same resource.
    g_autofree gchar *reconfiguredModel = GetStoredResourceValue("/complete/r/" COMMON_DEVICE_RESOURCE_MODEL);
    assert_string_not_equal(reconfiguredModel, "other model");
}

#define REPORTED_DATE_LAST_CONTACTED "1"

static void ReportDateLastContactedDuringConfigure(void)
{
    updateResource("complete", NULL, COMMON_DEVICE_RESOURCE_DATE_LAST_CONTACTED, REPORTED_DATE_LAST_CONTACTED, NULL);
}

// dateLastContacted isn't recorded for replay: the rebuilt record's own value is kept.
static void test_reconfigurationDoesNotReplayDateLastContacted(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    configureHook = ReportDateLastContactedDuringConfigure;

    RunScheduledTask(0);

    assert_true(completionResult);
    g_autofree gchar *contacted = GetStoredResourceValue("/complete/r/" COMMON_DEVICE_RESOURCE_DATE_LAST_CONTACTED);
    assert_non_null(contacted);
    assert_string_not_equal(contacted, REPORTED_DATE_LAST_CONTACTED);
}

// A removal that succeeds ends its refusal of reconfiguration requests: a device paired again under the same ID can be
// reconfigured.
static void test_removalClearsItsRecordSoLaterRequestsRun(void **state)
{
    (void) state;

    AddDevice("current", CURRENT_CLASS_VERSION);
    readyForDevices();
    assert_true(deviceServiceRemoveDevice("current"));

    AddDevice("current", CURRENT_CLASS_VERSION);
    deviceServiceReconfigureDevice("current", 0, RecordCompletion, false);

    assert_int_equal(GetScheduledCount(), 1);
    assert_true(deviceServiceIsReconfigurationPending("current"));
}

// A failed removal during which no reconfiguration was requested requests none.
static void test_failedRemovalWithoutRefusedRequestRequestsNothing(void **state)
{
    (void) state;

    AddDevice("current", CURRENT_CLASS_VERSION);
    readyForDevices();
    failDeviceRemoval = true;

    assert_false(deviceServiceRemoveDevice("current"));

    assert_int_equal(GetScheduledCount(), 0);
    assert_false(deviceServiceIsReconfigurationPending("current"));
}

static void UpdateLabelToPorch(void)
{
    updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, "Porch", NULL);
}

// A report that reads the stored label before the commit and saves it after keeps the rebuilt model's mode.
static void test_reportStraddlingCommitKeepsRebuiltMode(void **state)
{
    (void) state;

    AddCustomizedCompleteDevice("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    fakeLabelDynamic = true;
    straddleUri = FAKE_ENDPOINT_LABEL_URI("complete");
    straddleAction = UpdateLabelToPorch;

    RunScheduledTask(0);

    assert_true(straddleReadHeld);
    assert_true(completionResult);
    icDeviceResource *label = jsonDatabaseGetResourceByUri(FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_non_null(label);
    assert_string_equal(label->value, "Porch");
    assert_true((label->mode & RESOURCE_MODE_DYNAMIC) != 0);
    resourceDestroy(label);
}

static void AddDynamicModeToExtraResource(void)
{
    deviceServiceChangeResourceMode(FAKE_EXTRA_URI("complete"),
                                    RESOURCE_MODE_READABLE | RESOURCE_MODE_EMIT_EVENTS | RESOURCE_MODE_DYNAMIC);
}

// A mode change that reads the resource before the commit and saves it after keeps the rebuilt record's value.
static void test_modeChangeStraddlingCommitKeepsRebuiltValue(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    AddStoredResource("complete",
                      FAKE_EXTRA_RESOURCE_ID,
                      STORED_EXTRA_VALUE,
                      RESOURCE_MODE_READABLE | RESOURCE_MODE_EMIT_EVENTS,
                      CACHING_POLICY_ALWAYS);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeExtraResource = true;
    straddleUri = FAKE_EXTRA_URI("complete");
    straddleAction = AddDynamicModeToExtraResource;

    RunScheduledTask(0);

    assert_true(straddleReadHeld);
    assert_true(completionResult);
    icDeviceResource *extra = jsonDatabaseGetResourceByUri(FAKE_EXTRA_URI("complete"));
    assert_non_null(extra);
    assert_string_equal(extra->value, FAKE_EXTRA_VALUE);
    assert_true((extra->mode & RESOURCE_MODE_DYNAMIC) != 0);
    resourceDestroy(extra);
}

static void ChangeModeOfExtraResource(void)
{
    straddleActionResult = deviceServiceChangeResourceMode(
        FAKE_EXTRA_URI("complete"), RESOURCE_MODE_READABLE | RESOURCE_MODE_EMIT_EVENTS | RESOURCE_MODE_DYNAMIC);
}

static void ReportExtraResource(void)
{
    updateResource("complete", NULL, FAKE_EXTRA_RESOURCE_ID, "reported extra value", NULL);
}

// Sets up a reconfiguration whose rebuilt device drops the stored "extra" resource, with action straddling its commit.
static void PrepareStraddlingCommitThatDropsExtraResource(void (*action)(void))
{
    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    AddStoredResource("complete",
                      FAKE_EXTRA_RESOURCE_ID,
                      STORED_EXTRA_VALUE,
                      RESOURCE_MODE_READABLE | RESOURCE_MODE_EMIT_EVENTS,
                      CACHING_POLICY_ALWAYS);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    straddleUri = FAKE_EXTRA_URI("complete");
    straddleAction = action;
}

// A mode change of a resource the commit drops, made across that commit, fails and sends no event.
static void test_modeChangeOfResourceDroppedByCommitFails(void **state)
{
    (void) state;

    PrepareStraddlingCommitThatDropsExtraResource(ChangeModeOfExtraResource);

    RunScheduledTask(0);

    assert_true(straddleReadHeld);
    assert_true(completionResult);
    assert_false(straddleActionResult);
    assert_int_equal(CountUpdatedEvents(FAKE_EXTRA_URI("complete")), 0);
}

// A report of a resource the commit drops, made across that commit, is not stored and sends no event.
static void test_reportOfResourceDroppedByCommitSendsNoEvent(void **state)
{
    (void) state;

    PrepareStraddlingCommitThatDropsExtraResource(ReportExtraResource);

    RunScheduledTask(0);

    assert_true(straddleReadHeld);
    assert_true(completionResult);
    assert_null(jsonDatabaseGetResourceByUri(FAKE_EXTRA_URI("complete")));
    assert_int_equal(CountUpdatedEvents(FAKE_EXTRA_URI("complete")), 0);
}

// With the label, exactly as many different resources as the device service records for replay
// (RECORDED_RESOURCE_UPDATES_LIMIT, 1024), so the next new one is the first left out.
#define FLOOD_RESOURCE_COUNT 1023

static void FloodUnknownResourcesDuringConfigure(void)
{
    updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, "First", NULL);

    for (int i = 0; i < FLOOD_RESOURCE_COUNT; i++)
    {
        g_autofree gchar *resourceId = g_strdup_printf("bogus%d", i);
        updateResource("complete", FAKE_ENDPOINT_ID, resourceId, "x", NULL);
    }

    updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, "Final", NULL);

    // A resource first reported after the limit is not recorded, though the rebuilt device has it.
    updateResource("complete", NULL, FAKE_EXTRA_RESOURCE_ID, "reported extra value", NULL);
}

// A device reporting many resources it doesn't have while being reconfigured stops new ones being recorded, but the
// resources already recorded keep their latest value.
static void test_reconfigurationRecordsBoundedResourcesButKeepsLatest(void **state)
{
    (void) state;

    AddCompleteDeviceWithEndpoint("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    fakeExtraResource = true;
    configureHook = FloodUnknownResourcesDuringConfigure;

    RunScheduledTask(0);

    assert_true(completionResult);
    g_autofree gchar *label = GetStoredResourceValue(FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_string_equal(label, "Final");
    g_autofree gchar *extra = GetStoredResourceValue(FAKE_EXTRA_URI("complete"));
    assert_string_equal(extra, FAKE_EXTRA_VALUE);
}

static void UpdateLabelAfterReplace(void)
{
    // As a driver report landing on another thread just after the commit, before the commit's events are sent.
    updateResource("complete", FAKE_ENDPOINT_ID, COMMON_ENDPOINT_RESOURCE_LABEL, "Porch", NULL);
}

// A value reported just after the commit, and announced before the commit's own event for it, is the value that event
// carries (it is sent from the stored resource), so the last event clients see matches the stored value.
static void test_reconfigurationEventsEndWithValueReportedAfterCommit(void **state)
{
    (void) state;

    AddCompleteDeviceWithEndpoint("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    replacedHook = UpdateLabelAfterReplace;

    RunScheduledTask(0);

    assert_true(completionResult);
    g_autofree gchar *label = GetStoredResourceValue(FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_string_equal(label, "Porch");
    assert_string_equal(lastUpdatedResourceUri, FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_string_equal(lastUpdatedResourceValue, "Porch");
}

static void RemoveDeviceFromResourceUpdatedHandler(const char *uuid)
{
    assert_true(deviceServiceRemoveDevice(uuid));
}

static void StopClientFromResourceUpdatedHandler(const char *uuid)
{
    (void) uuid;

    StopClientAsHandler();
}

// A removal made from a handler of the first change event (on the task's own thread, so it doesn't wait for the task)
// stops the remaining change events: none is sent for the removed device, nor a completion event.
static void test_removalFromResourceUpdatedHandlerStopsChangeEvents(void **state)
{
    (void) state;

    AddCompleteDeviceWithEndpoint("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    fakeExtraResource = true;
    resourceUpdatedHook = RemoveDeviceFromResourceUpdatedHandler;

    RunScheduledTask(0);

    assert_int_equal(resourceUpdatedEventCount, 1);
    assert_int_equal(removedEventCount, 1);
    assert_int_equal(finishedEventCount, 0);
    assert_false(jsonDatabaseIsDeviceKnown("complete"));
    assert_false(deviceServiceIsReconfigurationPending("complete"));
}

// Likewise a stop made from that handler: no change event is sent once the service is stopping.
static void test_stopFromResourceUpdatedHandlerStopsChangeEvents(void **state)
{
    Fixture *fixture = *state;

    AddCompleteDeviceWithEndpoint("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    fakeExtraResource = true;
    resourceUpdatedHook = StopClientFromResourceUpdatedHandler;

    RunScheduledTask(0);
    fixture->stopped = stopCalledFromHandler;

    assert_true(stopReturnedFromHandler);
    assert_int_equal(resourceUpdatedEventCount, 1);
    assert_int_equal(finishedEventCount, 0);
}

// Metadata written after the reconfiguration took its snapshot survives the replacement: custom data is carried over
// from the stored record as it is at commit time.
static void test_reconfigurationKeepsMetadataWrittenWhileItRuns(void **state)
{
    (void) state;

    PrepareReconfigurationReachingConfigure(WriteMetadataDuringConfigure);

    RunScheduledTask(0);

    assert_true(completionResult);
    g_autofree char *value = NULL;
    assert_true(deviceServiceGetMetadata("/complete/m/custom", &value));
    assert_string_equal(value, "written during reconfiguration");
}

// A driver that doesn't provide fetchInitialResourceValues (it is optional, as when pairing) can still be reconfigured.
static void test_reconfigurationWithoutFetchInitialResourceValues(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeDriver.fetchInitialResourceValues = NULL;

    RunScheduledTask(0);

    assert_true(completionResult);
    assert_int_equal(GetStoredClassVersion("complete"), CURRENT_CLASS_VERSION);
}

// A record deleted after the reconfiguration's last check but before its commit is not brought back.
static void test_reconfigurationDoesNotRestoreRecordRemovedBeforeCommit(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    removeRecordBeforeReplace = true;

    RunScheduledTask(0);

    assert_false(completionResult);
    assert_false(jsonDatabaseIsDeviceKnown("complete"));
    assert_int_equal(finishedEventCount, 0);
}

typedef struct
{
    gint stop;
    gint lookups;
    gint misses;
} ReaderState;

static gpointer ReadDeviceUntilStopped(gpointer data)
{
    ReaderState *reader = data;

    while (g_atomic_int_get(&reader->stop) == 0)
    {
        icDevice *device = jsonDatabaseGetDeviceById("complete");

        if (device == NULL || jsonDatabaseIsDeviceKnown("complete") == false)
        {
            g_atomic_int_inc(&reader->misses);
        }

        deviceDestroy(device);
        g_atomic_int_inc(&reader->lookups);
    }

    return NULL;
}

// While a record is being replaced, a reader running alongside always finds the device. Probabilistic: the reader
// rarely lands on a replacement (see test_readerWaitsForReplaceAndFindsNewRecord for the deterministic check).
static void test_readerNeverSeesDeviceMissingDuringReplace(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);

    ReaderState reader = {0};
    GThread *thread = g_thread_new("reader", ReadDeviceUntilStopped, &reader);
    gint64 deadline = g_get_monotonic_time() + WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND;

    // Only replace once the reader is reading.
    while (g_atomic_int_get(&reader.lookups) == 0 && g_get_monotonic_time() < deadline)
    {
        g_thread_yield();
    }

    assert_true(g_atomic_int_get(&reader.lookups) > 0);

    for (int i = 0; i < 200; i++)
    {
        icDevice *replacement = jsonDatabaseGetDeviceById("complete");
        assert_non_null(replacement);
        assert_true(__real_jsonDatabaseReplaceDevice(replacement, NULL, NULL, NULL));
        deviceDestroy(replacement);
    }

    g_atomic_int_set(&reader.stop, 1);
    g_thread_join(thread);

    assert_int_equal(reader.misses, 0);
}

typedef struct
{
    GThread *thread;
    bool returned;
    bool returnedWhileLocked;
    bool found;
    uint8_t foundClassVersion;
} ProbeReader;

static ProbeReader *activeProbe;

static bool IsProbeReaderReturned(void)
{
    return activeProbe->returned;
}

static gpointer ReadCompleteDevice(gpointer data)
{
    ProbeReader *probe = data;
    icDevice *device = jsonDatabaseGetDeviceById("complete");

    g_mutex_lock(&fakeLock);
    probe->found = device != NULL;
    probe->foundClassVersion = device != NULL ? device->deviceClassVersion : 0;
    probe->returned = true;
    g_cond_broadcast(&fakeCond);
    g_mutex_unlock(&fakeLock);

    deviceDestroy(device);

    return NULL;
}

// Merge callback, run with the database lock held: starts a reader and checks it stays blocked.
static bool StartReaderDuringMerge(const icDevice *liveDevice, icDevice *newDevice, void *context)
{
    (void) liveDevice;
    (void) newDevice;

    ProbeReader *probe = context;
    probe->thread = g_thread_new("reader", ReadCompleteDevice, probe);

    g_mutex_lock(&fakeLock);
    probe->returnedWhileLocked = WaitLocked(IsProbeReaderReturned, BLOCKED_PROBE_USECS);
    g_mutex_unlock(&fakeLock);

    return true;
}

// A reader that starts while a record is being replaced waits for the replacement, then finds the new record.
static void test_readerWaitsForReplaceAndFindsNewRecord(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    icDevice *replacement = jsonDatabaseGetDeviceById("complete");
    assert_non_null(replacement);
    replacement->deviceClassVersion = CURRENT_CLASS_VERSION;
    ProbeReader probe = {0};
    activeProbe = &probe;

    bool replaced = __real_jsonDatabaseReplaceDevice(replacement, StartReaderDuringMerge, &probe, NULL);
    g_thread_join(probe.thread);
    activeProbe = NULL;
    deviceDestroy(replacement);

    assert_true(replaced);
    assert_false(probe.returnedWhileLocked);
    assert_true(probe.found);
    assert_int_equal(probe.foundClassVersion, CURRENT_CLASS_VERSION);
}

#define STORED_LABEL      "Kitchen"
#define STORED_DATE_ADDED "1577836800000"

// A stored device whose endpoint FAKE_ENDPOINT_ID and device carry custom data a reconfiguration must keep: a label,
// endpoint and device metadata, and a date added.
static void AddCustomizedCompleteDevice(const char *uuid, uint8_t classVersion)
{
    AddCompleteDevice(uuid, classVersion);

    icDevice *device = jsonDatabaseGetDeviceById(uuid);
    assert_non_null(device);
    icDeviceResource *dateAdded = createDeviceResource(device,
                                                       COMMON_DEVICE_RESOURCE_DATE_ADDED,
                                                       STORED_DATE_ADDED,
                                                       RESOURCE_TYPE_STRING,
                                                       RESOURCE_MODE_READABLE,
                                                       CACHING_POLICY_ALWAYS);
    dateAdded->uri = stringBuilder("%s/r/%s", device->uri, COMMON_DEVICE_RESOURCE_DATE_ADDED);
    createDeviceMetadata(device, "custom", "stored device metadata");

    icDeviceEndpoint *endpoint = createEndpoint(device, FAKE_ENDPOINT_ID, "fakeProfile", true);
    endpoint->uri = stringBuilder("%s/ep/%s", device->uri, FAKE_ENDPOINT_ID);
    icDeviceResource *label = createEndpointResource(endpoint,
                                                     COMMON_ENDPOINT_RESOURCE_LABEL,
                                                     STORED_LABEL,
                                                     RESOURCE_TYPE_LABEL,
                                                     RESOURCE_MODE_READWRITEABLE | RESOURCE_MODE_EMIT_EVENTS,
                                                     CACHING_POLICY_ALWAYS);
    label->uri = stringBuilder("%s/r/%s", endpoint->uri, COMMON_ENDPOINT_RESOURCE_LABEL);
    createEndpointMetadata(endpoint, "zone", "3");

    assert_true(jsonDatabaseRemoveDeviceById(uuid));
    assert_true(jsonDatabaseAddDevice(device));
    deviceDestroy(device);
}

static void AssertStoredMetadata(const char *uri, const char *expected)
{
    g_autofree char *value = NULL;

    assert_true(deviceServiceGetMetadata(uri, &value));
    assert_string_equal(value, expected);
}

// The label, endpoint and device metadata, and date added of the stored record replace the rebuilt device's defaults.
// Only resources that emit events and whose value changed are reported.
static void test_reconfigurationCarriesCustomDataOverFromStoredRecord(void **state)
{
    (void) state;

    AddCustomizedCompleteDevice("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;
    fakeExtraResource = true;
    fakeQuietResource = true;

    RunScheduledTask(0);

    assert_true(completionResult);
    assert_int_equal(GetStoredClassVersion("complete"), CURRENT_CLASS_VERSION);
    g_autofree gchar *label = GetStoredResourceValue(FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_string_equal(label, STORED_LABEL);
    g_autofree gchar *dateAdded = GetStoredResourceValue("/complete/r/" COMMON_DEVICE_RESOURCE_DATE_ADDED);
    assert_string_equal(dateAdded, STORED_DATE_ADDED);
    AssertStoredMetadata("/complete/m/custom", "stored device metadata");
    AssertStoredMetadata("/complete/ep/" FAKE_ENDPOINT_ID "/m/zone", "3");

    assert_int_equal(CountUpdatedEvents(FAKE_ENDPOINT_LABEL_URI("complete")), 0);
    assert_int_equal(CountUpdatedEvents("/complete/r/" FAKE_EXTRA_RESOURCE_ID), 1);
    assert_int_equal(CountUpdatedEvents("/complete/r/" FAKE_QUIET_RESOURCE_ID), 0);
}

// A rebuilt device that lacks an endpoint of the stored record is not committed: the stored record and its
// reconfiguration-required flag are kept, and the reconfiguration is reported as failed.
static void test_reconfigurationDeclinedWhenRebuiltDeviceLacksStoredEndpoint(void **state)
{
    (void) state;

    AddCompleteDeviceWithEndpoint("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();

    RunScheduledTask(0);

    assert_false(completionResult);
    assert_int_equal(finishedEventCount, 1);
    assert_false(finishedEventSucceeded);
    assert_int_equal(GetStoredClassVersion("complete"), STALE_CLASS_VERSION);
    AssertStoredMetadata("/complete/m/" COMMON_DEVICE_METADATA_RECONFIGURATION_REQUIRED, "true");
    assert_int_equal(resourceUpdatedEventCount, 0);
}

// Resources of an endpoint the reconfiguration adds are not reported with resource-updated; the completion event is the
// cue to re-read the device.
static void test_reconfigurationDoesNotReportResourcesOfAddedEndpoint(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    fakeLabelEndpoint = true;

    RunScheduledTask(0);

    assert_true(completionResult);
    g_autofree gchar *label = GetStoredResourceValue(FAKE_ENDPOINT_LABEL_URI("complete"));
    assert_string_equal(label, FAKE_DEFAULT_LABEL);
    assert_int_equal(CountUpdatedEvents(FAKE_ENDPOINT_LABEL_URI("complete")), 0);
    assert_int_equal(finishedEventCount, 1);
    assert_true(finishedEventSucceeded);
}

// A removal on another thread that catches a reconfiguration running lets it finish (replacing the record and reporting
// success before device-removed), then removes the device; it isn't saved back.
static void test_removalLetsRunningReconfigurationFinishThenRemovesDevice(void **state)
{
    (void) state;

    PrepareReconfigurationReachingConfigure(RemoveCompleteDeviceElsewhereDuringConfigure);
    cancelSucceeds = false;

    RunScheduledTask(0);
    g_thread_join(configureRemoveThread);

    assert_int_equal(deviceSaveCount, 1);
    assert_true(completionResult);
    assert_int_equal(finishedEventCount, 1);
    assert_true(finishedEventSucceeded);
    assert_int_equal(removedEventCount, 1);
    assert_int_equal(finishedEventsWhenRemoved, 1);
    assert_false(jsonDatabaseIsDeviceKnown("complete"));
    assert_false(deviceServiceIsReconfigurationPending("complete"));
}

// A running reconfiguration doesn't replace the record once the service has been stopped (here from its own thread),
// nor send an event.
static void test_runningReconfigurationNotPersistedAfterStop(void **state)
{
    Fixture *fixture = *state;

    PrepareReconfigurationReachingConfigure(StopClientDuringConfigure);

    RunScheduledTask(0);
    fixture->stopped = stopCalledFromHandler;

    assert_true(stopReturnedFromHandler);
    assert_int_equal(deviceSaveCount, 0);
    assert_false(completionResult);
    assert_int_equal(finishedEventCount, 0);
}

// A running reconfiguration doesn't replace the record once shutdown has begun, even before shutdown asks it to stop.
static void test_runningReconfigurationNotPersistedOnceShutdownBegins(void **state)
{
    Fixture *fixture = *state;

    PrepareReconfigurationReachingConfigure(BeginStopElsewhereDuringConfigure);

    RunScheduledTask(0);

    // Observed while shutdown is held; asserted once it is released.
    int saves = deviceSaveCount;
    bool result = completionResult;
    int finished = finishedEventCount;

    g_mutex_lock(&fakeLock);
    shutdownReleased = true;
    g_cond_broadcast(&fakeCond);
    g_mutex_unlock(&fakeLock);

    g_thread_join(configureStopThread);
    fixture->stopped = true;

    assert_int_equal(saves, 0);
    assert_false(result);
    assert_int_equal(finished, 0);
}

// Metadata-updated hook: shutdown begins on another thread and is held just after it has begun, so the device's record
// is still there when the reconfiguration checks whether to go on.
static void BeginStopElsewhereFromMetadataHandler(const char *uuid)
{
    (void) uuid;

    BeginStopElsewhereDuringConfigure();
}

// A reconfiguration that finds, when it starts, that shutdown has begun (its device's record still there) stops before
// any driver call, reporting failure to its caller without an event.
static void test_reconfigurationStartingOnceShutdownBeginsStopsBeforeConfiguring(void **state)
{
    Fixture *fixture = *state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    metadataHook = BeginStopElsewhereFromMetadataHandler;

    RunScheduledTask(0);

    // Observed while shutdown is held; asserted once it is released.
    int completions = completionCount;
    bool result = completionResult;
    int configures = configureCount;
    int finished = finishedEventCount;
    bool known = jsonDatabaseIsDeviceKnown("complete");

    g_mutex_lock(&fakeLock);
    shutdownReleased = true;
    g_cond_broadcast(&fakeCond);
    g_mutex_unlock(&fakeLock);

    g_thread_join(configureStopThread);
    fixture->stopped = true;

    assert_true(known);
    assert_int_equal(completions, 1);
    assert_false(result);
    assert_int_equal(configures, 0);
    assert_int_equal(finished, 0);
}

// Readiness doesn't carry over a stop: a new client started in the same process isn't ready for device operations until
// its own startup pass has run, and is ready once it has.
static void test_readinessDoesNotCarryOverRestart(void **state)
{
    Fixture *fixture = *state;

    readyForDevices();
    assert_true(deviceServiceIsReadyForDeviceOperation());

    b_core_client_stop(fixture->client);
    g_object_unref(fixture->client);
    readyForDevices = NULL;

    CreateClient(fixture);
    assert_true(b_core_client_start(fixture->client));

    assert_false(deviceServiceIsReadyForDeviceOperation());
    assert_non_null(readyForDevices);
    readyForDevices();
    assert_true(deviceServiceIsReadyForDeviceOperation());
}

// Metadata-updated hook: a removal from the handler whose delete fails (as a storage failure would); later deletes
// work.
static void RemoveDeviceFailingFromMetadataHandler(const char *uuid)
{
    failDeviceRemoval = true;
    RemoveDeviceFromMetadataHandler(uuid);
    failDeviceRemoval = false;
}

// A removal made from a running reconfiguration's own metadata-updated handler that fails leaves the device in place,
// and the reconfiguration goes on to replace its record and report success.
static void test_failedRemovalFromOwnHandlerLetsReconfigurationFinish(void **state)
{
    (void) state;

    AddCompleteDevice("complete", STALE_CLASS_VERSION);
    deviceServiceReconfigureDevice("complete", 0, RecordCompletion, false);
    readyForDevices();
    metadataHook = RemoveDeviceFailingFromMetadataHandler;

    RunScheduledTask(0);

    assert_false(removedFromMetadataHandler);
    assert_true(completionResult);
    assert_int_equal(finishedEventCount, 1);
    assert_true(finishedEventSucceeded);
    assert_int_equal(GetStoredClassVersion("complete"), CURRENT_CLASS_VERSION);
    assert_int_equal(GetScheduledCount(), 1);
    assert_false(deviceServiceIsReconfigurationPending("complete"));
}

// Once the client has been stopped, a removal returns false without removing anything.
static void test_removalAfterStopReturnsFalse(void **state)
{
    Fixture *fixture = *state;

    AddDevice("current", CURRENT_CLASS_VERSION);
    b_core_client_stop(fixture->client);
    fixture->stopped = true;

    assert_false(deviceServiceRemoveDevice("current"));
    assert_int_equal(removedEventCount, 0);
}

// A removal still waiting for a running reconfiguration when shutdown begins doesn't then remove the device while
// shutdown tears down its driver and the event producer.
static void test_removalWaitingWhenShutdownBeginsDoesNotRemove(void **state)
{
    Fixture *fixture = *state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    cancelSucceeds = false;
    GThread *removeThread = g_thread_new("remove", RemoveDevice, "stale");

    g_mutex_lock(&fakeLock);
    assert_true(WaitLocked(IsCancelAttempted, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND));
    pauseShutdown = true;
    g_mutex_unlock(&fakeLock);

    GThread *stopThread = g_thread_new("stop", StopClient, fixture->client);

    g_mutex_lock(&fakeLock);
    assert_true(WaitLocked(IsShutdownBegun, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND));
    g_mutex_unlock(&fakeLock);

    // The reconfiguration the removal waits for runs now, and ends (shutdown has begun); the removal then goes on.
    RunScheduledTask(0);
    g_thread_join(removeThread);

    assert_false(lastRemovalResult);

    // Observed while shutdown is held, before it cleans up the database; asserted once it is released.
    int removedEvents = removedEventCount;
    bool stillKnown = jsonDatabaseIsDeviceKnown("stale");

    g_mutex_lock(&fakeLock);
    shutdownReleased = true;
    g_cond_broadcast(&fakeCond);
    g_mutex_unlock(&fakeLock);

    g_thread_join(stopThread);
    fixture->stopped = true;

    assert_int_equal(removedEvents, 0);
    assert_true(stillKnown);
}

// A running reconfiguration doesn't save back a device whose record was deleted meanwhile.
static void test_runningReconfigurationDoesNotSaveBackDeletedDevice(void **state)
{
    (void) state;

    PrepareReconfigurationReachingConfigure(DeleteRecordDuringConfigure);

    RunScheduledTask(0);

    assert_int_equal(deviceSaveCount, 0);
    assert_false(completionResult);
    assert_false(jsonDatabaseIsDeviceKnown("complete"));
    assert_int_equal(finishedEventCount, 0);
}

// Shutdown beginning mid-pass stops scheduling and withholds readiness.
static void test_shutdownDuringStartupPassWithholdsReadiness(void **state)
{
    Fixture *fixture = *state;

    AddDevice("stale", STALE_CLASS_VERSION);
    classVersionHook = BlockUntilShutdownBegins;
    pauseShutdown = true;

    GThread *passThread = g_thread_new("readyPass", RunReadyCallback, NULL);

    g_mutex_lock(&fakeLock);
    bool passAtDevice = WaitLocked(IsPassAtDevice, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    g_mutex_unlock(&fakeLock);

    GThread *stopThread = g_thread_new("stop", StopClient, fixture->client);
    g_thread_join(passThread);

    // Observed while shutdown is paused, before it clears anything itself; asserted only after shutdown is released,
    // so a failure can't leave it blocked.
    bool ready = deviceServiceIsReadyForDeviceOperation();
    bool pending = deviceServiceIsReconfigurationPending("stale");
    int scheduled = GetScheduledCount();
    int readyEvents = readyEventCount;

    g_mutex_lock(&fakeLock);
    shutdownReleased = true;
    g_cond_broadcast(&fakeCond);
    g_mutex_unlock(&fakeLock);

    g_thread_join(stopThread);
    fixture->stopped = true;

    assert_true(passAtDevice);
    assert_false(ready);
    assert_false(pending);
    assert_int_equal(scheduled, 0);
    assert_int_equal(readyEvents, 0);
}

// Published readiness ends as soon as shutdown begins, and a subsystem that reports ready during shutdown starts no
// new startup pass.
static void test_readinessWithdrawnOnceShutdownBegins(void **state)
{
    Fixture *fixture = *state;

    AddDevice("current", CURRENT_CLASS_VERSION);
    readyForDevices();
    assert_true(deviceServiceIsReadyForDeviceOperation());
    AddDevice("stale", STALE_CLASS_VERSION);

    pauseShutdown = true;
    GThread *stopThread = g_thread_new("stop", StopClient, fixture->client);

    g_mutex_lock(&fakeLock);
    bool began = WaitLocked(IsShutdownBegun, WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    g_mutex_unlock(&fakeLock);

    // Observed while shutdown is paused before it clears any readiness flag itself.
    bool ready = deviceServiceIsReadyForDeviceOperation();
    readyForDevices();
    int scheduled = GetScheduledCount();
    int readyEvents = readyEventCount;
    int currentSyncs = GetSyncCount("current");

    g_mutex_lock(&fakeLock);
    shutdownReleased = true;
    g_cond_broadcast(&fakeCond);
    g_mutex_unlock(&fakeLock);

    g_thread_join(stopThread);
    fixture->stopped = true;

    assert_true(began);
    assert_false(ready);
    assert_int_equal(scheduled, 0);
    assert_int_equal(readyEvents, 1);
    assert_int_equal(currentSyncs, 1);
}

static void test_reconfigurationFinishUnpendsBeforeNotifying(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    deviceServiceReconfigureDevice("stale", 0, NULL, false);

    // Already pending from the startup pass, so not scheduled again.
    assert_int_equal(GetScheduledCount(), 1);

    RunScheduledTask(0);

    assert_int_equal(finishedEventCount, 1);
    assert_false(pendingWhenFinishedEventSent);
    assert_false(deviceServiceIsReconfigurationPending("stale"));
}

static void test_schedulingFailureLeavesDeviceNotPending(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    RunScheduledTask(0);
    failScheduling = true;

    deviceServiceReconfigureDevice("stale", 0, NULL, false);

    assert_false(deviceServiceIsReconfigurationPending("stale"));
}

static void test_removalCancelsNotYetStartedReconfiguration(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    assert_true(deviceServiceIsReconfigurationPending("stale"));

    assert_true(deviceServiceRemoveDevice("stale"));

    assert_int_equal(cancelCount, 1);
    assert_false(deviceServiceIsReconfigurationPending("stale"));
    assert_null(jsonDatabaseGetDeviceById("stale"));
    assert_int_equal(finishedEventCount, 0);
}

// A reconfiguration that already started can't be cancelled; removal blocks until it finishes, then proceeds
// promptly rather than at its 60 second timeout.
static void test_removalWaitsForRunningReconfiguration(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    cancelSucceeds = false;

    GThread *taskThread = g_thread_new("task", RunFirstScheduledTaskOnceCancelAttempted, NULL);
    gint64 start = g_get_monotonic_time();

    assert_true(deviceServiceRemoveDevice("stale"));

    gint64 returnedAt = g_get_monotonic_time();
    g_thread_join(taskThread);

    assert_true(returnedAt >= taskStartedAt);
    assert_true(returnedAt - start < WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    assert_int_equal(finishedEventCount, 1);
    assert_int_equal(removedEventCount, 1);
    assert_int_equal(finishedEventsWhenRemoved, 1);
    assert_false(deviceServiceIsReconfigurationPending("stale"));
    assert_null(jsonDatabaseGetDeviceById("stale"));
}

// A removal that starts while the completion event is being sent (after the device stopped being reported as
// reconfiguring) waits for the event, so device-removed never precedes it.
static void test_removalDuringCompletionEventWaitsForIt(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    finishedEventHook = StartRemovalDuringEvent;

    RunScheduledTask(0);
    g_thread_join(removalThread);

    assert_false(removalFinishedDuringEvent);
    assert_int_equal(finishedEventCount, 1);
    assert_int_equal(removedEventCount, 1);
    assert_int_equal(finishedEventsWhenRemoved, 1);
    assert_null(jsonDatabaseGetDeviceById("stale"));
}

// A client may remove the device from its completion handler; that removal must not wait for the event it is in.
static void test_removalFromCompletionHandlerDoesNotWaitForItself(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    finishedEventHook = RemoveDeviceFromHandler;
    gint64 start = g_get_monotonic_time();

    RunScheduledTask(0);

    assert_true(g_get_monotonic_time() - start < WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    assert_int_equal(removedEventCount, 1);
    assert_false(deviceServiceIsReconfigurationPending("stale"));
    assert_null(jsonDatabaseGetDeviceById("stale"));
}

// A reconfiguration requested while the previous one is sending its completion event is scheduled, not dropped.
static void test_reconfigurationRequestedWhileFinishingIsScheduled(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    finishedEventHook = RequestReconfigurationFromOtherThreadDuringEvent;

    RunScheduledTask(0);
    g_thread_join(requestThread);

    assert_true(requestReturnedDuringEvent);
    assert_true(requestScheduledDuringEvent);
    assert_true(pendingAfterRequestDuringEvent);
    assert_int_equal(GetScheduledCount(), 2);
    assert_true(deviceServiceIsReconfigurationPending("stale"));
}

// A reconfiguration requested from the finishing one's own event handler is scheduled.
static void test_reconfigurationRequestedFromCompletionHandlerIsScheduled(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    finishedEventHook = RequestReconfigurationFromHandler;

    RunScheduledTask(0);

    assert_int_equal(GetScheduledCount(), 2);
    assert_true(deviceServiceIsReconfigurationPending("stale"));
}

// A reconfiguration requested while the device is being removed isn't scheduled: it is deferred, and discarded once the
// removal succeeds, so it can't run after the removal and re-save the removed device.
static void test_reconfigurationRequestedDuringRemovalIsRefused(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    cancelSucceeds = false;
    finishedEventHook = RequestCancellableReconfigurationFromHandler;

    GThread *taskThread = g_thread_new("task", RunFirstScheduledTaskOnceCancelAttempted, NULL);

    assert_true(deviceServiceRemoveDevice("stale"));
    g_thread_join(taskThread);

    assert_int_equal(finishedEventCount, 1);
    assert_int_equal(GetScheduledCount(), 1);
    assert_false(deviceServiceIsReconfigurationPending("stale"));
    assert_null(jsonDatabaseGetDeviceById("stale"));
}

// A reconfiguration refused because the device was being removed is requested again if that removal fails, so it isn't
// lost.
static void test_reconfigurationRefusedByFailedRemovalIsRequestedAgain(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    cancelSucceeds = false;
    failDeviceRemoval = true;
    finishedEventHook = RequestCancellableReconfigurationFromHandler; // so teardown can cancel the re-requested one

    GThread *taskThread = g_thread_new("task", RunFirstScheduledTaskOnceCancelAttempted, NULL);

    assert_false(deviceServiceRemoveDevice("stale"));
    g_thread_join(taskThread);

    assert_int_equal(GetScheduledCount(), 2);
    assert_true(deviceServiceIsReconfigurationPending("stale"));
    assert_true(jsonDatabaseIsDeviceKnown("stale"));
}

// A request made while a removal waits for the device's still-pending reconfiguration is deferred like any other made
// during a removal, not dropped as a duplicate, so it is requested again when the removal fails.
static void test_reconfigurationRequestedWhileRemovalCancelsIsNotLost(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    cancelSucceeds = false;
    failDeviceRemoval = true;
    requestWhileCancelling = "stale";

    GThread *taskThread = g_thread_new("task", RunFirstScheduledTaskOnceCancelAttempted, NULL);

    assert_false(deviceServiceRemoveDevice("stale"));
    g_thread_join(taskThread);

    g_mutex_lock(&fakeLock);
    cancelSucceeds = true; // so teardown can cancel the re-requested one
    g_mutex_unlock(&fakeLock);

    assert_int_equal(GetScheduledCount(), 2);
    assert_int_equal(scheduledTasks[1].delay, 60);
    assert_true(deviceServiceIsReconfigurationPending("stale"));
}

// The same, with the request made while the device's record is briefly missing: it is still deferred, not refused as an
// unknown device.
static void test_reconfigurationRequestedWhileRecordMissingDuringRemovalIsNotLost(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    cancelSucceeds = false;
    failDeviceRemoval = true;
    requestWhileCancelling = "stale";
    requestWhileRecordMissing = true;

    GThread *taskThread = g_thread_new("task", RunFirstScheduledTaskOnceCancelAttempted, NULL);

    assert_false(deviceServiceRemoveDevice("stale"));
    g_thread_join(taskThread);

    g_mutex_lock(&fakeLock);
    cancelSucceeds = true; // so teardown can cancel the re-requested one
    g_mutex_unlock(&fakeLock);

    assert_int_equal(GetScheduledCount(), 2);
    assert_int_equal(scheduledTasks[1].delay, 60);
}

// A request whose first record check finds none (the record was briefly missing) and that finds no removal in progress
// reads the record again rather than refusing an existing device.
static void test_reconfigurationOfBrieflyMissingRecordIsScheduled(void **state)
{
    (void) state;

    AddDevice("current", CURRENT_CLASS_VERSION);
    readyForDevices();
    missingRecordUuid = "current";
    missingRecordOnCheck = 1;

    deviceServiceReconfigureDevice("current", 0, NULL, false);

    assert_int_equal(GetScheduledCount(), 1);
    assert_true(deviceServiceIsReconfigurationPending("current"));
}

// A device deleted between the record check and the insert is backed out of the pending map rather than scheduled.
static void test_reconfigurationOfDeviceDeletedDuringRequestIsBackedOut(void **state)
{
    (void) state;

    AddDevice("current", CURRENT_CLASS_VERSION);
    readyForDevices();
    missingRecordUuid = "current";
    missingRecordOnCheck = 2; // the check after the insert

    deviceServiceReconfigureDevice("current", 0, NULL, false);

    assert_int_equal(GetScheduledCount(), 0);
    assert_false(deviceServiceIsReconfigurationPending("current"));
}

// Shutdown started on another thread while a completion event is being sent waits for that event.
static void test_shutdownWaitsForCompletionEventInProgress(void **state)
{
    Fixture *fixture = *state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    finishedEventHook = StopFromOtherThreadDuringEvent;

    RunScheduledTask(0);

    // Without a completion event nothing stopped the service; leave that to teardown and fail here.
    assert_non_null(eventStopThread);
    g_thread_join(eventStopThread);
    fixture->stopped = true;

    assert_int_equal(finishedEventCount, 1);
    assert_false(shutdownPassedDuringEvent);
}

// A request without a device uuid is refused rather than crashing.
static void test_reconfigurationWithoutUuidIsRefused(void **state)
{
    (void) state;

    readyForDevices();
    deviceServiceReconfigureDevice(NULL, 0, NULL, false);

    assert_int_equal(GetScheduledCount(), 0);
}

// Requests refused during a removal that then fails are merged, so the one requested again keeps the longest delay and
// the completion callback.
static void test_reconfigurationsRefusedByFailedRemovalAreMerged(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    cancelSucceeds = false;
    failDeviceRemoval = true;
    finishedEventHook = RequestTwoReconfigurationsFromHandler;

    GThread *taskThread = g_thread_new("task", RunFirstScheduledTaskOnceCancelAttempted, NULL);

    assert_false(deviceServiceRemoveDevice("stale"));
    g_thread_join(taskThread);

    assert_int_equal(GetScheduledCount(), 2);
    assert_int_equal(scheduledTasks[1].delay, 60);

    finishedEventHook = NULL;
    RunScheduledTask(1);
    assert_true(mergedCallbackCalled);
}

// A reconfiguration requested for a device that has no record is refused, and one requested from a device-removed
// handler is deferred and then discarded with the removal; neither leaves the deleted device reported as reconfiguring.
static void test_reconfigurationOfDeviceWithoutRecordIsRefused(void **state)
{
    (void) state;

    deviceServiceReconfigureDevice("missing", 0, NULL, false);
    assert_int_equal(GetScheduledCount(), 0);
    assert_false(deviceServiceIsReconfigurationPending("missing"));

    AddDevice("current", CURRENT_CLASS_VERSION);
    readyForDevices();
    removedEventHook = RequestReconfigurationFromHandler;

    assert_true(deviceServiceRemoveDevice("current"));

    assert_int_equal(GetScheduledCount(), 0);
    assert_false(deviceServiceIsReconfigurationPending("current"));
}

// A client may stop the service from a completion handler; shutdown must not wait for the event it is in.
static void test_stopFromCompletionHandlerDoesNotWaitForItself(void **state)
{
    Fixture *fixture = *state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    finishedEventHook = StopClientFromHandler;
    gint64 start = g_get_monotonic_time();

    RunScheduledTask(0);
    fixture->stopped = stopCalledFromHandler;

    assert_true(stopReturnedFromHandler);
    assert_true(g_get_monotonic_time() - start < WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    assert_int_equal(finishedEventCount, 1);
    assert_false(deviceServiceIsReconfigurationPending("stale"));
}

// No completion event is sent for a device that no longer has a record (for example after a failed save).
static void test_noCompletionEventForDeviceWithoutRecord(void **state)
{
    (void) state;

    AddDevice("stale", CURRENT_CLASS_VERSION);
    deviceServiceReconfigureDevice("stale", 0, RemoveRecordOnCompletion, false);
    assert_int_equal(GetScheduledCount(), 1);

    RunScheduledTask(0);

    assert_int_equal(finishedEventCount, 0);
    assert_false(deviceServiceIsReconfigurationPending("stale"));
}

// Shutdown waits for a running reconfiguration and sends no completion event for it.
static void test_shutdownWaitsForRunningReconfiguration(void **state)
{
    Fixture *fixture = *state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    cancelSucceeds = false;
    probeShutdownWait = true;

    GThread *taskThread = g_thread_new("task", RunFirstScheduledTaskOnceCancelAttempted, NULL);
    gint64 start = g_get_monotonic_time();

    b_core_client_stop(fixture->client);
    fixture->stopped = true;

    gint64 returnedAt = g_get_monotonic_time();
    g_thread_join(taskThread);

    assert_false(shutdownContinuedBeforeTaskRan);
    assert_true(returnedAt >= taskStartedAt);
    assert_true(returnedAt - start < WAIT_TIMEOUT_SECS * G_TIME_SPAN_SECOND);
    assert_int_equal(finishedEventCount, 0);
}

// The startup failure fallback must not assume drivers implement synchronizeDevice().
static void test_failedStartupReconfigurationToleratesDriverWithoutSynchronize(void **state)
{
    (void) state;

    fakeDriver.synchronizeDevice = NULL;
    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();

    RunScheduledTask(0);

    assert_int_equal(finishedEventCount, 1);
    assert_false(finishedEventSucceeded);
    assert_false(deviceServiceIsReconfigurationPending("stale"));
    assert_int_equal(GetSyncCount("stale"), 0);
}

// A failed startup reconfiguration's fallback synchronization runs before the device stops being pending, and not
// through the thread pool (the pool here accepts tasks but never runs them).
static void test_failedStartupReconfigurationSynchronizesBeforeUnpending(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    dropPoolTasks = true;

    RunScheduledTask(0);

    assert_int_equal(GetSyncCount("stale"), 1);
    assert_true(pendingWhenSynchronized);
    assert_int_equal(finishedEventCount, 1);
    assert_false(finishedEventSucceeded);
    assert_false(deviceServiceIsReconfigurationPending("stale"));
}

static void test_repeatedStartupPassSkipsPendingDevice(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    AddDevice("current", CURRENT_CLASS_VERSION);

    readyForDevices();

    // The earlier pass's reconfiguration has swapped in the rebuilt record but not finished yet, so the device is
    // still pending and must not be synchronized underneath it.
    classVersionHook = ReplaceStaleDeviceWithCurrent;
    readyForDevices();

    assert_int_equal(GetScheduledCount(), 1);
    assert_int_equal(GetSyncCount("current"), 2);
    assert_int_equal(GetSyncCount("stale"), 0);
}

// A device a repeated pass skipped because the first pass's reconfiguration of it was pending is synchronized once, not
// twice, when that reconfiguration fails: the startup fallback covers it.
static void test_repeatedStartupPassSkipsFailingStartupReconfigurationOnce(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    readyForDevices();
    readyForDevices();
    assert_int_equal(GetScheduledCount(), 1);

    RunScheduledTask(0);

    assert_false(finishedEventSucceeded);
    assert_int_equal(GetSyncCount("stale"), 1);
}

static void test_repeatedStartupPassRechecksCurrentRecord(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    classVersionHook = ReplaceStaleDeviceWithCurrent;

    readyForDevices();

    assert_int_equal(GetScheduledCount(), 0);
    assert_int_equal(GetSyncCount("stale"), 1);
}

#ifdef OBSERVABILITY_BACKEND_RECORDS_GAUGES
static void test_pendingGaugeTracksPendingReconfigurations(void **state)
{
    (void) state;

    assert_int_equal(GetPendingGaugeValue(), 0);

    AddDevice("stale", STALE_CLASS_VERSION);
    AddDevice("stale2", STALE_CLASS_VERSION);
    readyForDevices();
    assert_int_equal(GetPendingGaugeValue(), 2);

    RunScheduledTask(0);
    assert_int_equal(GetPendingGaugeValue(), 1);

    // Which device's task was captured first follows database order, so remove whichever is still pending.
    const char *stillPending = deviceServiceIsReconfigurationPending("stale") ? "stale" : "stale2";
    assert_true(deviceServiceIsReconfigurationPending(stillPending));
    assert_true(deviceServiceRemoveDevice(stillPending));
    assert_int_equal(GetPendingGaugeValue(), 0);
}
#endif

// A zero-delay task can start before scheduling returns; it waits for its handle to be stored, then completes.
static void test_taskStartingBeforeSchedulingReturnsCompletes(void **state)
{
    (void) state;

    AddDevice("stale", STALE_CLASS_VERSION);
    startTaskWhenScheduled = true;

    readyForDevices();
    g_thread_join(startedTaskThread);
    startedTaskThread = NULL;

    assert_int_equal(GetScheduledCount(), 1);
    assert_int_equal(finishedEventCount, 1);
    assert_false(pendingWhenFinishedEventSent);
    assert_false(deviceServiceIsReconfigurationPending("stale"));
}

int main(int argc, const char **argv)
{
    (void) argc;
    (void) argv;

    syncCounts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    updatedResourceUris = g_ptr_array_new_with_free_func(g_free);
    updatedResourceValues = g_ptr_array_new_with_free_func(g_free);

    const struct CMUnitTest tests[] = {
        cmocka_unit_test_setup_teardown(
            test_startupPassFlagsDevicesBeforePublishingReadiness, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_shutdownDuringStartupPassWithholdsReadiness, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_readinessWithdrawnOnceShutdownBegins, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_readinessDoesNotCarryOverRestart, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_shutdownWaitsForStartupPassInProgress, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_stopFromReadyEventHandlerDoesNotWaitForItself, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_stopFromEventLoopCallbackReturns, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_stopAgainAfterStopFromEventLoop, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_secondStopDoesNothing, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_stopFromReadyHandlerDuringStart, SetupServiceUnstarted, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationReplacesDeviceAndReportsSuccess, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationSaveFailureNotReportedAsSuccess, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationReplaysUpdateMadeWhileItRuns, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationIgnoresUpdatesMadeBeforeItRuns, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationReplaysUpdateMadeBeforeItsSnapshot, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationReplaysLatestOfRepeatedUpdates, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationDoesNotReplayOrReportNeverCachedValues, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationReplaysStoredNeverCachedValue, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationStopsResendingValueThatKeepsChanging, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationEndsWithStoredValueOnceResourceNoLongerEmitsEvents, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationEndsWithStoredModeForSilencedUnchangedResource, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationResendsSilencedResourceOnlyForMode, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationEndsWithStoredResourceWhenEventsTurnBackOn, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationEndsWithStoredResourceAfterSecondModeChange, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_reconfigurationReportsEachSharedEndpoint, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_reconfigurationReportsValueClearedToNull, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_updateOfOtherDeviceDuringReconfigurationIsStored, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationDoesNotReplayDateLastContacted, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_removalClearsItsRecordSoLaterRequestsRun, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_failedRemovalWithoutRefusedRequestRequestsNothing, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationSkipsResourceSilencedBeforeItsEvent, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_modeChangeOfResourceDroppedByCommitFails, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reportOfResourceDroppedByCommitSendsNoEvent, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_reportStraddlingCommitKeepsRebuiltMode, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_modeChangeStraddlingCommitKeepsRebuiltValue, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationRecordsBoundedResourcesButKeepsLatest, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationEventsEndWithValueReportedAfterCommit, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_removalFromResourceUpdatedHandlerStopsChangeEvents, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_stopFromResourceUpdatedHandlerStopsChangeEvents, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationKeepsMetadataWrittenWhileItRuns, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationWithoutFetchInitialResourceValues, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationDoesNotRestoreRecordRemovedBeforeCommit, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_readerNeverSeesDeviceMissingDuringReplace, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_readerWaitsForReplaceAndFindsNewRecord, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationCarriesCustomDataOverFromStoredRecord, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationDeclinedWhenRebuiltDeviceLacksStoredEndpoint, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationDoesNotReportResourcesOfAddedEndpoint, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_removalFromRunningReconfigurationsMetadataHandler, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_stopFromRunningReconfigurationsMetadataHandler, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_removalLetsRunningReconfigurationFinishThenRemovesDevice, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_runningReconfigurationNotPersistedAfterStop, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_runningReconfigurationDoesNotSaveBackDeletedDevice, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_runningReconfigurationNotPersistedOnceShutdownBegins, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationStartingOnceShutdownBeginsStopsBeforeConfiguring, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_failedRemovalFromOwnHandlerLetsReconfigurationFinish, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_removalAfterStopReturnsFalse, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_removalWaitingWhenShutdownBeginsDoesNotRemove, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationFinishUnpendsBeforeNotifying, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_schedulingFailureLeavesDeviceNotPending, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_removalCancelsNotYetStartedReconfiguration, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_removalWaitsForRunningReconfiguration, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_removalDuringCompletionEventWaitsForIt, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_removalFromCompletionHandlerDoesNotWaitForItself, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_noCompletionEventForDeviceWithoutRecord, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationRequestedWhileFinishingIsScheduled, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationRequestedFromCompletionHandlerIsScheduled, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_stopFromCompletionHandlerDoesNotWaitForItself, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationRequestedDuringRemovalIsRefused, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationRefusedByFailedRemovalIsRequestedAgain, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationsRefusedByFailedRemovalAreMerged, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationRequestedWhileRemovalCancelsIsNotLost, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationRequestedWhileRecordMissingDuringRemovalIsNotLost, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationOfBrieflyMissingRecordIsScheduled, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_reconfigurationWithoutUuidIsRefused, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationOfDeviceDeletedDuringRequestIsBackedOut, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_shutdownWaitsForCompletionEventInProgress, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_reconfigurationOfDeviceWithoutRecordIsRefused, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_shutdownWaitsForRunningReconfiguration, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_repeatedStartupPassSkipsPendingDevice, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(test_repeatedStartupPassRechecksCurrentRecord, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_repeatedStartupPassSkipsFailingStartupReconfigurationOnce, SetupService, TeardownService),
#ifdef OBSERVABILITY_BACKEND_RECORDS_GAUGES
        cmocka_unit_test_setup_teardown(test_pendingGaugeTracksPendingReconfigurations, SetupService, TeardownService),
#endif
        cmocka_unit_test_setup_teardown(
            test_taskStartingBeforeSchedulingReturnsCompletes, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_failedStartupReconfigurationToleratesDriverWithoutSynchronize, SetupService, TeardownService),
        cmocka_unit_test_setup_teardown(
            test_failedStartupReconfigurationSynchronizesBeforeUnpending, SetupService, TeardownService),
    };

    int result = cmocka_run_group_tests(tests, NULL, NULL);

    g_clear_pointer(&finishedEventUuid, g_free);
    g_hash_table_unref(syncCounts);
    g_ptr_array_unref(updatedResourceUris);
    g_ptr_array_unref(updatedResourceValues);

    return result;
}
