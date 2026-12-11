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
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>

#include <cjson/cJSON.h>
#include <cmocka.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

#include "zhalEventDispatcher.h"

#define EVENT_COUNT  200
#define DEVICE_COUNT 6

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static int lastSeq[DEVICE_COUNT];
static int received = 0;
static int outOfOrder = 0;

static int handler(cJSON *event)
{
    int device = cJSON_GetObjectItem(event, "device")->valueint;
    int seq = cJSON_GetObjectItem(event, "seq")->valueint;

    pthread_mutex_lock(&mtx);
    if (seq != lastSeq[device] + 1)
    {
        outOfOrder++;
    }
    lastSeq[device] = seq;
    received++;
    pthread_mutex_unlock(&mtx);

    cJSON_Delete(event);
    return 1;
}

static void testPerDeviceOrdering(void **state)
{
    assert_true(zhalEventDispatcherStart(handler));

    for (int seq = 1; seq <= EVENT_COUNT; seq++)
    {
        for (int device = 0; device < DEVICE_COUNT; device++)
        {
            cJSON *event = cJSON_CreateObject();
            char eui64[17];
            snprintf(eui64, sizeof(eui64), "%016x", 0xABCD0000 + device);
            cJSON_AddStringToObject(event, "eui64", eui64);
            cJSON_AddNumberToObject(event, "device", device);
            cJSON_AddNumberToObject(event, "seq", seq);
            assert_true(zhalEventDispatcherEnqueue(event));
        }
    }

    for (int i = 0; i < 500; i++)
    {
        pthread_mutex_lock(&mtx);
        int done = received;
        pthread_mutex_unlock(&mtx);
        if (done == EVENT_COUNT * DEVICE_COUNT)
        {
            break;
        }
        usleep(10000);
    }

    zhalEventDispatcherStop();

    assert_int_equal(received, EVENT_COUNT * DEVICE_COUNT);
    assert_int_equal(outOfOrder, 0);
}

static void testEnqueueWhenStoppedFreesEvent(void **state)
{
    // ownership is taken even when not running; ASAN/valgrind would flag a leak
    assert_false(zhalEventDispatcherEnqueue(cJSON_CreateObject()));
}

int main(int argc, char *argv[])
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(testPerDeviceOrdering),
        cmocka_unit_test(testEnqueueWhenStoppedFreesEvent),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
