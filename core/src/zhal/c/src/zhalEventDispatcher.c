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

#include "zhalEventDispatcher.h"
#include <icConcurrent/threadUtils.h>
#include <icLog/logging.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>

#define LOG_TAG         "zhalEventDispatcher"

#define WORKER_COUNT    4
#define MAX_QUEUE_DEPTH 64

typedef struct EventNode
{
    cJSON *event;
    struct EventNode *next;
} EventNode;

typedef struct
{
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    EventNode *head;
    EventNode *tail;
    uint32_t depth;
    bool threadStarted;
} Worker;

static pthread_mutex_t stateMutex = PTHREAD_MUTEX_INITIALIZER;
static Worker workers[WORKER_COUNT];
static zhalEventHandler eventHandler = NULL;
static bool running = false;

static uint32_t selectWorker(const cJSON *event)
{
    // FNV-1a hash of the eui64 so that all events for a device land on the same worker.  Events without an
    // eui64 (e.g. network level events) all use the first worker.
    const char *eui64 = cJSON_GetStringValue(cJSON_GetObjectItem(event, "eui64"));
    if (eui64 == NULL)
    {
        return 0;
    }

    uint32_t hash = 2166136261u;
    for (const char *c = eui64; *c != '\0'; c++)
    {
        hash ^= (uint8_t) *c;
        hash *= 16777619u;
    }

    return hash % WORKER_COUNT;
}

static void *workerProc(void *arg)
{
    Worker *worker = (Worker *) arg;

    pthread_mutex_lock(&worker->mutex);
    while (running)
    {
        if (worker->head == NULL)
        {
            pthread_cond_wait(&worker->cond, &worker->mutex);
            continue;
        }

        EventNode *node = worker->head;
        worker->head = node->next;
        if (worker->head == NULL)
        {
            worker->tail = NULL;
        }
        worker->depth--;
        pthread_mutex_unlock(&worker->mutex);

        if (eventHandler(node->event) == 0)
        {
            // it was not handled, so we have to free it here
            cJSON_Delete(node->event);
        }
        free(node);

        pthread_mutex_lock(&worker->mutex);
    }
    pthread_mutex_unlock(&worker->mutex);

    return NULL;
}

bool zhalEventDispatcherStart(zhalEventHandler handler)
{
    pthread_mutex_lock(&stateMutex);
    if (running)
    {
        pthread_mutex_unlock(&stateMutex);
        return true;
    }

    eventHandler = handler;
    running = true;
    for (int i = 0; i < WORKER_COUNT; i++)
    {
        Worker *worker = &workers[i];
        pthread_mutex_init(&worker->mutex, NULL);
        pthread_cond_init(&worker->cond, NULL);
        worker->head = worker->tail = NULL;
        worker->depth = 0;
        worker->threadStarted = createThread(&worker->thread, workerProc, worker, "zhalEventWkr");
        if (!worker->threadStarted)
        {
            icLogError(LOG_TAG, "Unable to start event worker %d", i);
        }
    }
    pthread_mutex_unlock(&stateMutex);

    return true;
}

void zhalEventDispatcherStop(void)
{
    pthread_mutex_lock(&stateMutex);
    if (!running)
    {
        pthread_mutex_unlock(&stateMutex);
        return;
    }

    for (int i = 0; i < WORKER_COUNT; i++)
    {
        Worker *worker = &workers[i];
        pthread_mutex_lock(&worker->mutex);
        running = false;
        pthread_cond_broadcast(&worker->cond);
        pthread_mutex_unlock(&worker->mutex);
    }

    for (int i = 0; i < WORKER_COUNT; i++)
    {
        Worker *worker = &workers[i];
        if (worker->threadStarted)
        {
            pthread_join(worker->thread, NULL);
            worker->threadStarted = false;
        }

        while (worker->head != NULL)
        {
            EventNode *node = worker->head;
            worker->head = node->next;
            cJSON_Delete(node->event);
            free(node);
        }
        worker->tail = NULL;
        worker->depth = 0;
        pthread_mutex_destroy(&worker->mutex);
        pthread_cond_destroy(&worker->cond);
    }
    eventHandler = NULL;
    pthread_mutex_unlock(&stateMutex);
}

bool zhalEventDispatcherEnqueue(cJSON *event)
{
    pthread_mutex_lock(&stateMutex);
    bool isRunning = running;
    pthread_mutex_unlock(&stateMutex);

    if (!isRunning)
    {
        cJSON_Delete(event);
        return false;
    }

    Worker *worker = &workers[selectWorker(event)];
    EventNode *node = calloc(1, sizeof(EventNode));
    node->event = event;

    pthread_mutex_lock(&worker->mutex);
    if (worker->depth >= MAX_QUEUE_DEPTH)
    {
        pthread_mutex_unlock(&worker->mutex);
        icLogWarn(LOG_TAG, "Event queue is full, dropping event");
        cJSON_Delete(event);
        free(node);
        return false;
    }

    if (worker->tail != NULL)
    {
        worker->tail->next = node;
    }
    else
    {
        worker->head = node;
    }
    worker->tail = node;
    worker->depth++;
    pthread_cond_signal(&worker->cond);
    pthread_mutex_unlock(&worker->mutex);

    return true;
}
