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

#define LOG_TAG     "MQuickJsRuntimeMetrics"
#define logFmt(fmt) "(%s): " fmt, __func__

#include "MQuickJsRuntimeMetrics.h"
#include "matter/sbmd/mquickjs/MQuickJsRuntime.h"

#include <system_error>

extern "C" {
#include <icLog/logging.h>
}

namespace barton
{

#ifdef BARTON_CONFIG_SBMD_METRICS

    // ── Handle initialization ──────────────────────────────────────────────────

    MQuickJsRuntimeMetrics::MQuickJsRuntimeMetrics()
    {
        heapUsedHisto = observabilityHistogramCreate(
            "sbmd.js.heap.used_bytes", "Distribution of mquickjs heap bytes in use at each handler invocation", "By");
        heapArenaGauge =
            observabilityGaugeCreate("sbmd.js.heap.arena_bytes", "Total mquickjs arena size in bytes", "By");
        heapFreeGauge = observabilityGaugeCreate(
            "sbmd.js.heap.free_bytes", "Bytes between top of heap and bottom of JS call stack", "By");
        heapPeakGauge = observabilityGaugeCreate(
            "sbmd.js.heap.peak_bytes",
            "All-time high-water mark of heap_used observed at heap snapshots (handler invocations, "
            "the periodic idle sampler, and forced snapshots) and, with GC instrumentation, at GC "
            "end (post-compaction). Under production's lazy compacting GC "
            "this tends toward the GC trigger threshold rather than reflecting any one driver's "
            "true allocation footprint — see sbmd.js.gc.alloc_churn_bytes for a per-cycle signal "
            "that is not subject to this saturation",
            "By");
        mutexWaitHisto = observabilityHistogramCreate(
            "sbmd.js.mutex.wait_ms", "Time spent waiting to acquire the JS mutex before a handler call", "ms");
        jsExceptionCounter =
            observabilityCounterCreate("sbmd.js.exception", "Number of JavaScript exceptions encountered", "1");
#ifdef BARTON_CONFIG_SBMD_GC_INSTRUMENTATION
        gcCountCounter = observabilityCounterCreate("sbmd.js.gc.count", "Number of GC cycles completed", "1");
        gcDurationHisto = observabilityHistogramCreate("sbmd.js.gc.duration_ms", "Duration of each GC cycle", "ms");
        gcRootsGauge = observabilityGaugeCreate(
            "sbmd.js.gc_roots", "Live GC roots registered on the JS context (push/pop + add/delete lists)", "1");
        heapLiveGauge = observabilityGaugeCreate(
            "sbmd.js.heap.live_bytes",
            "Retained live set: heap_used sampled immediately after a GC compaction, when transient "
            "garbage has been reclaimed and heap_used equals the true live set. Unlike used_bytes "
            "(instantaneous, carries uncollected garbage under lazy GC) and peak_bytes (transient "
            "high-water), this is the metric that reveals genuine retained-memory growth — a slow "
            "leak shows here as a rising post-GC floor. Sampled opportunistically on engine-driven "
            "GC cycles only, so it adds no forced collections",
            "By");
        gcAllocChurnHisto = observabilityHistogramCreate(
            "sbmd.js.gc.alloc_churn_bytes",
            "Bytes allocated since the previous GC cycle's post-compaction live set (this cycle's "
            "pre-compaction heap_used minus the previous cycle's post-compaction heap_used). The "
            "honest replacement for 'how much did driver loading / a handler burst allocate', "
            "since peak_bytes saturates near the GC trigger threshold on every cycle and cannot "
            "distinguish a heavy cycle from a light one",
            "By");
#endif
    }

    // ── Sampler ───────────────────────────────────────────────────────────────

    void MQuickJsRuntimeMetrics::StartSampler()
    {
        if (BARTON_CONFIG_SBMD_METRICS_HEAP_SAMPLE_PERIOD_MS <= 0)
        {
            return;
        }

        samplerShouldStop.store(false, std::memory_order_relaxed);

        try
        {
            periodicSamplerThread = std::thread(&MQuickJsRuntimeMetrics::RunSampler, this);
        }
        catch (const std::system_error &e)
        {
            icWarn("Failed to start background heap sampler: %s — periodic sampling disabled", e.what());
        }
    }

    void MQuickJsRuntimeMetrics::RunSampler()
    {
        using clock = std::chrono::steady_clock;

        std::unique_lock<std::mutex> lock(samplerCvMutex);

        // Each outer iteration is one idle-wait cycle. On activity (tickle) we
        // restart so the idle timer begins fresh from the moment of last activity.
        // The loop exits only when stop is requested.
        while (!samplerShouldStop.load(std::memory_order_relaxed))
        {
            auto deadline = clock::now() + std::chrono::milliseconds(BARTON_CONFIG_SBMD_METRICS_HEAP_SAMPLE_PERIOD_MS);
            auto lastTickle = tickleSeq.load(std::memory_order_relaxed);

            // Predicate-based wait handles spurious wakeups internally.
            // Returns false (timeout) when the deadline elapses without the
            // predicate firing; returns true on stop or tickle activity.
            bool timeout = !samplerCv.wait_until(lock, deadline, [&]() {
                return samplerShouldStop.load(std::memory_order_relaxed) ||
                       tickleSeq.load(std::memory_order_relaxed) != lastTickle;
            });

            if (timeout)
            {
                // Timeout: no handler activity for the full idle period — take a
                // snapshot, then restart the outer loop to arm the next deadline.
                lock.unlock();
                ForceSnapshot();
                lock.lock();
            }

            // Stop or tickle: fall through to restart the outer loop. The while
            // condition handles stop; a tickle resets the idle deadline from now.
        }
    }

    void MQuickJsRuntimeMetrics::StopSampler()
    {
        // Change the wait predicate's inputs under samplerCvMutex: otherwise the store and
        // notify can land between the sampler's predicate check and its block in wait_until,
        // and the stop is missed until the full sample period elapses.
        {
            std::lock_guard<std::mutex> lock(samplerCvMutex);
            samplerShouldStop.store(true, std::memory_order_relaxed);
            tickleSeq.fetch_add(1, std::memory_order_relaxed);
        }

        samplerCv.notify_one();

        if (periodicSamplerThread.joinable())
        {
            periodicSamplerThread.join();
        }
    }

    void MQuickJsRuntimeMetrics::ForceSnapshot()
    {
        if (!MQuickJsRuntime::Instance().IsContextReady())
        {
            return;
        }

        {
            std::lock_guard<std::mutex> lock(MQuickJsRuntime::Instance().GetMutex());
            JSContext *ctx = MQuickJsRuntime::Instance().GetSharedContext();

            if (!ctx)
            {
                return;
            }

            auto usage = MQuickJsRuntime::Instance().GetMemoryUsage(ctx, 0);

            if (!usage)
            {
                return;
            }

            MQuickJsRuntime::Instance().RecordHeapSnapshot(*usage);
        }

        TickleSampler();
    }

    void MQuickJsRuntimeMetrics::TickleSampler()
    {
        // Same reason as StopSampler: update the predicate input under samplerCvMutex. The
        // sampler thread never holds samplerCvMutex while calling ForceSnapshot (the only path
        // back into here from that thread), so this cannot self-deadlock.
        {
            std::lock_guard<std::mutex> lock(samplerCvMutex);
            tickleSeq.fetch_add(1, std::memory_order_relaxed);
        }

        samplerCv.notify_one();
    }

    // ── Recording ─────────────────────────────────────────────────────────────

    void MQuickJsRuntimeMetrics::RecordHeapSnapshot(const JSMemoryUsage &usage, size_t gcRootCount)
    {
        observabilityHistogramRecord(heapUsedHisto, static_cast<double>(usage.heap_used));
        observabilityGaugeRecord(heapFreeGauge, static_cast<int64_t>(usage.free_size));

        if (static_cast<int64_t>(usage.heap_used) > peakHeapRecorded)
        {
            peakHeapRecorded = static_cast<int64_t>(usage.heap_used);
        }

        observabilityGaugeRecord(heapPeakGauge, peakHeapRecorded);
        observabilityGaugeRecord(gcRootsGauge, static_cast<int64_t>(gcRootCount));
    }

    void MQuickJsRuntimeMetrics::RecordArenaSize(int64_t bytes)
    {
        observabilityGaugeRecord(heapArenaGauge, bytes);
    }

    void MQuickJsRuntimeMetrics::ResetForNewContext()
    {
        peakHeapRecorded = 0;
        preGCHeapUsed = 0;
        prevPostGCHeapUsed = -1;
    }

    void MQuickJsRuntimeMetrics::RecordMutexWait(double ms)
    {
        observabilityHistogramRecord(mutexWaitHisto, ms);
    }

    void MQuickJsRuntimeMetrics::RecordJsException(const char *phase, const char *driver)
    {
        if (driver)
        {
            observabilityCounterAddWithAttrs(jsExceptionCounter, 1, "phase", phase, "driver", driver, nullptr);
        }
        else
        {
            observabilityCounterAddWithAttrs(jsExceptionCounter, 1, "phase", phase, nullptr);
        }
    }

    void MQuickJsRuntimeMetrics::GCCallback(JSContext *ctx, int isEnd, void *opaque) noexcept
    {
        auto *metrics = static_cast<MQuickJsRuntimeMetrics *>(opaque);

        if (!metrics)
        {
            return;
        }

        if (isEnd == 0)
        {
            metrics->gcStartTime = std::chrono::steady_clock::now();

            // At GC start the heap has not yet been compacted, so heap_used is at its maximum
            // for this cycle. Under production's lazy allocator this value is ~constant across
            // cycles (a GC only fires once the arena is nearly exhausted), so it is NOT a useful
            // peak_bytes candidate — captured here only as the "before" side of the allocation-
            // churn calculation at GC end. A GC only runs inside JS execution on the shared
            // context, and every such path holds the JS mutex, so read usage directly without
            // re-locking.
            if (ctx)
            {
                JSMemoryUsage usage = {};

                if (JS_GetMemoryUsage(ctx, &usage, 0) == 0)
                {
                    metrics->preGCHeapUsed = usage.heap_used;
                }
            }

            return;
        }

        observabilityCounterAdd(metrics->gcCountCounter, 1);

        auto elapsed = std::chrono::steady_clock::now() - metrics->gcStartTime;
        double ms = std::chrono::duration<double, std::milli>(elapsed).count();

        observabilityHistogramRecord(metrics->gcDurationHisto, ms);

        // GC end: the heap has just been compacted, so heap_used now equals the true retained
        // live set (transient garbage reclaimed). Record it as sbmd.js.heap.live_bytes. This is
        // the leak-visible occupancy signal that used_bytes/peak_bytes cannot provide under lazy
        // compacting GC. As at GC start, this runs on the thread holding the JS mutex; read usage
        // without re-locking.
        if (ctx)
        {
            JSMemoryUsage usage = {};

            if (JS_GetMemoryUsage(ctx, &usage, 0) == 0)
            {
                auto postGCHeapUsed = static_cast<int64_t>(usage.heap_used);

                // The live set is part of the heap's occupancy history, so peak_bytes must never
                // read below it. Advance the peak from this post-compaction value (not the GC-start
                // reading, which sits at the allocator's trigger threshold every cycle), and do it
                // before publishing live_bytes so no reader sees live above peak.
                if (postGCHeapUsed > metrics->peakHeapRecorded)
                {
                    metrics->peakHeapRecorded = postGCHeapUsed;
                    observabilityGaugeRecord(metrics->heapPeakGauge, metrics->peakHeapRecorded);
                }

                observabilityGaugeRecord(metrics->heapLiveGauge, postGCHeapUsed);
                // Churn = what this cycle's allocations added on top of the PREVIOUS cycle's
                // retained live set. No prior baseline on the very first cycle, so skip it.
                if (metrics->prevPostGCHeapUsed >= 0)
                {
                    double churn =
                        static_cast<double>(metrics->preGCHeapUsed) - static_cast<double>(metrics->prevPostGCHeapUsed);
                    observabilityHistogramRecord(metrics->gcAllocChurnHisto, churn);
                }

                metrics->prevPostGCHeapUsed = postGCHeapUsed;
            }
        }
    }

#endif // BARTON_CONFIG_SBMD_METRICS

} // namespace barton
