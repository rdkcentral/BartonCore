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

#pragma once

#include "zhalAsyncReceiver.h"
#include <cjson/cJSON.h>
#include <stdbool.h>

/**
 * Start the worker threads that deliver zhal events to the handler. Events that carry the same eui64 are always
 * delivered in the order they were enqueued. The number of threads is fixed, regardless of the event rate.
 */
bool zhalEventDispatcherStart(zhalEventHandler handler);

/**
 * Stop the workers and discard any events that have not been delivered yet. Blocks until the workers have exited.
 */
void zhalEventDispatcherStop(void);

/**
 * Queue an event for delivery. Ownership of the event is taken in all cases: it is freed here if the dispatcher is
 * not running or its queue is full, and otherwise freed by the handler (or the worker, if the handler declines it).
 *
 * @return true if the event was queued
 */
bool zhalEventDispatcherEnqueue(cJSON *event);
