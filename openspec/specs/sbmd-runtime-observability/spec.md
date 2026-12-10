# SBMD Runtime Observability

## Purpose

This capability defines the observability instrumentation for the SBMD (Spec-Based Matter Device Driver) runtime. It specifies the metrics — histograms, gauges, and counters — emitted by the SBMD subsystem to enable monitoring of JS heap utilization, handler invocation performance, driver lifecycle events, deferred operation behavior, and GC activity.

## Requirements

### Requirement: JS heap pool utilization tracking
The SBMD runtime SHALL record mquickjs heap pool utilization as a histogram named `sbmd.js.heap.used_bytes` using a hybrid sampling strategy: (1) in-activity captures from `SbmdHandlerInvoker::InvokeHandler` after each `JS_Call` while the JS mutex is held, and (2) idle background captures from a thread that fires only when no handler activity has occurred for `BARTON_CONFIG_SBMD_METRICS_HEAP_SAMPLE_PERIOD_MS` milliseconds (set via `BCORE_SBMD_METRICS_HEAP_SAMPLE_PERIOD_MS` CMake option, default 30000 ms). The runtime SHALL also record the fixed arena size once at initialization as a gauge named `sbmd.js.heap.arena_bytes`, and SHALL maintain a gauge named `sbmd.js.heap.free_bytes` (sourced from `usage.free_size` — the gap between the heap top and the stack bottom) updated with each snapshot. When `BARTON_CONFIG_SBMD_METRICS_HEAP_SAMPLE_PERIOD_MS` is ≤ 0, the idle background thread SHALL be disabled (no periodic snapshots); `ForceSnapshot()` remains callable on demand.

#### Scenario: Heap utilization captured during handler invocation
- **WHEN** a JS handler is invoked via `InvokeHandler`
- **THEN** `sbmd.js.heap.used_bytes` histogram gains one observation of the current heap utilization

#### Scenario: Heap utilization captured during idle period
- **WHEN** no handler invocations have occurred for `BARTON_CONFIG_SBMD_METRICS_HEAP_SAMPLE_PERIOD_MS` milliseconds
- **THEN** the idle background thread records one observation to `sbmd.js.heap.used_bytes`

#### Scenario: Arena size recorded at initialization
- **WHEN** `MQuickJsRuntime::Instance().Initialize(N)` is called
- **THEN** the `sbmd.js.heap.arena_bytes` gauge records the value `N`

#### Scenario: Free bytes reflects remaining capacity
- **WHEN** a heap snapshot is taken (via `InvokeHandler` or `ForceSnapshot()`)
- **THEN** `sbmd.js.heap.free_bytes` gauge records the current `usage.free_size` value (gap between heap top and stack bottom)

### Requirement: Peak heap watermark gauge
The SBMD runtime SHALL maintain a gauge named `sbmd.js.heap.peak_bytes` recording the highest value of `usage.heap_used` observed at a heap snapshot taken via `RecordHeapSnapshot()` (in-activity and idle captures) and, when `BCORE_SBMD_GC_INSTRUMENTATION` is enabled, at GC end (`is_end == 1`, the post-compaction value also recorded as `sbmd.js.heap.live_bytes`), so that the recorded peak is never below the live set. (`JS_MEMUSAGE_WALK_HEAP` is not set, so `usage.heap_free_blocks` is always 0; `heap_used` is used directly as the high-water mark of heap expansion.) The gauge SHALL only update when the newly observed `heap_used` exceeds the previously recorded peak, except that `MQuickJsRuntime::Initialize()` SHALL reset the recorded peak for each new JS context, so a re-initialized runtime does not inherit the previous context's high-water mark. This gauge SHALL NOT be sampled at GC start (`is_end == 0`): under production's lazy compacting GC, a collection only fires once the arena is nearly exhausted, so a GC-start reading is consistently close to that trigger threshold on every cycle rather than reflecting any particular driver's or handler's true allocation footprint — sampling it there would not distinguish a heavy GC cycle from a light one, only tell you a GC happened at all.

#### Scenario: Peak watermark monotonically increases
- **WHEN** successive JS handler invocations allocate progressively more memory
- **THEN** `sbmd.js.heap.peak_bytes` reflects the highest value observed, never decreasing within that JS context

#### Scenario: Peak starts fresh for a new JS context
- **WHEN** the runtime is shut down and initialized again
- **THEN** `sbmd.js.heap.peak_bytes` is reset and republished from the new context's initial heap snapshot, not carried over from the previous context

#### Scenario: Peak advances from the post-GC live set
- **WHEN** GC instrumentation is enabled and a GC cycle ends with a post-compaction `heap_used` above the recorded peak
- **THEN** `sbmd.js.heap.peak_bytes` is raised to that value in the same GC callback, before any later snapshot

### Requirement: Per-GC-cycle allocation churn tracking
The SBMD runtime SHALL record, for each completed GC cycle after the first, the allocation churn since the previous cycle as a histogram named `sbmd.js.gc.alloc_churn_bytes`, computed as `preGCHeapUsed - prevPostGCHeapUsed` — this cycle's pre-compaction `heap_used` (captured at `is_end == 0`) minus the PREVIOUS cycle's post-compaction `heap_used` (the previous cycle's retained live set). This is the honest replacement for "how much did a driver load / handler burst allocate": unlike `sbmd.js.heap.peak_bytes`, it is not saturated by the allocator's GC-trigger threshold, because it is a cycle-to-cycle delta rather than an absolute reading. The first GC cycle of each JS context (after every `MQuickJsRuntime::Initialize()`, including a re-initialization after `Shutdown()`) has no prior post-GC baseline and SHALL NOT produce an observation; the baseline from a previous context SHALL NOT be used. This histogram SHALL be compiled only when `BCORE_SBMD_GC_INSTRUMENTATION` is enabled (it depends on the `JS_SetGCCallback` API), using data already read by the live_bytes sampling at GC start/end, so it adds no additional memory-usage reads.

#### Scenario: Churn recorded from the second GC cycle onward
- **WHEN** a second (or later) GC cycle completes
- **THEN** `sbmd.js.gc.alloc_churn_bytes` gains one observation equal to this cycle's pre-compaction `heap_used` minus the previous cycle's post-compaction `heap_used`

#### Scenario: No observation on the very first GC cycle
- **WHEN** the first GC cycle of a JS context completes
- **THEN** `sbmd.js.gc.alloc_churn_bytes` gains no observation, because there is no prior post-GC baseline to subtract against

#### Scenario: No observation on the first GC cycle after re-initialization
- **WHEN** the runtime is shut down, initialized again, and the new context's first GC cycle completes
- **THEN** `sbmd.js.gc.alloc_churn_bytes` gains no observation, rather than subtracting the previous context's live set

### Requirement: Retained live-set gauge
The SBMD runtime SHALL maintain a gauge named `sbmd.js.heap.live_bytes` recording `heap_used` sampled at GC end (`is_end == 1`, after compaction) in `MQuickJsRuntimeMetrics::GCCallback`. Because transient garbage has just been reclaimed at this point, the sampled value equals the true retained live set — the one heap metric capable of distinguishing genuine retained-memory growth from the churn that `sbmd.js.heap.used_bytes` and `sbmd.js.heap.peak_bytes` cannot separate from reclaimable garbage under a lazy compacting GC. Sampling SHALL be opportunistic: it SHALL occur only when the engine drives a GC cycle on its own (or an explicit `JS_GC()` call in tests); the runtime SHALL NOT force an additional GC cycle solely to populate this gauge, so it has zero effect on `sbmd.js.heap.peak_bytes` or GC cadence. This gauge SHALL be compiled only when `BCORE_SBMD_GC_INSTRUMENTATION` is enabled (it depends on the `JS_SetGCCallback` API). The gauge always holds the value from the most recent GC cycle; the telemetry API cannot clear a gauge, so after `MQuickJsRuntime::Shutdown()` and `Initialize()` it keeps the previous context's value until the new context's first GC cycle. Production initializes the runtime once per process, so this only affects code that re-initializes it, such as unit tests.

#### Scenario: Live set recorded after a GC cycle
- **WHEN** a GC cycle completes (`is_end == 1`)
- **THEN** `sbmd.js.heap.live_bytes` gauge records the post-compaction `heap_used` value

#### Scenario: Live set is bounded by the transient high-water mark
- **WHEN** `sbmd.js.heap.live_bytes` is sampled
- **THEN** its value SHALL be less than or equal to the concurrently recorded `sbmd.js.heap.peak_bytes` value

#### Scenario: Live set reveals a retained leak that peak/used cannot
- **WHEN** a driver retains a large allocation across many invocations (as opposed to transient, per-call churn)
- **THEN** the post-GC floor of `sbmd.js.heap.live_bytes` rises correspondingly, while `sbmd.js.heap.peak_bytes` may already be pinned near the arena limit regardless of whether the retained growth occurred

#### Scenario: Absent when GC instrumentation is disabled
- **WHEN** `BCORE_SBMD_GC_INSTRUMENTATION` is not enabled
- **THEN** `sbmd.js.heap.live_bytes` SHALL NOT appear in the telemetry dump

### Requirement: Force snapshot API
The system SHALL provide a `MQuickJsRuntimeMetrics::ForceSnapshot()` public function that synchronously samples heap stats, adds one observation to the `sbmd.js.heap.used_bytes` histogram, updates `sbmd.js.heap.free_bytes` with the current `usage.free_size`, advances `sbmd.js.heap.peak_bytes` only if the current `usage.heap_used` exceeds the previously recorded peak (maintaining the high-water mark guarantee), and calls `TickleSampler()` to reset the idle thread's timer. This function SHALL be callable without holding the JS mutex (it acquires it internally). `ForceSnapshot()` SHALL silently no-op — without acquiring the JS mutex or calling `JS_GetMemoryUsage` — if called before `MQuickJsRuntime::Instance().Initialize()` has succeeded. This check MUST be thread-safe: implementations SHALL use a dedicated `std::atomic<bool> jsContextReady` flag in `MQuickJsRuntime` (set to `true` with `memory_order_release` at the end of `Initialize()` and cleared to `false` at the start of `Shutdown()`) rather than calling `GetSharedContext()`, which requires the JS mutex to already be held and therefore cannot be used for a lock-free early-exit guard. The system SHALL also provide `MQuickJsRuntimeMetrics::TickleSampler()`, which notifies the idle background thread to reset its sleep timer without taking a snapshot. The idle background thread SHALL use `ForceSnapshot()` when its idle timer expires.

#### Scenario: ForceSnapshot produces an immediate observation
- **WHEN** `MQuickJsRuntimeMetrics::ForceSnapshot()` is called
- **THEN** `sbmd.js.heap.used_bytes` observation count increases by one

### Requirement: Per-invocation heap delta tracking
The SBMD runtime SHALL record the net heap allocation of each JS handler invocation as a histogram named `sbmd.handler.heap_delta_bytes`. The delta SHALL be computed as `heap_used_after - heap_used_before`, measured from immediately before `JS_PushArg` through immediately after `JS_Call` returns in `SbmdHandlerInvoker::InvokeHandler` (the same window as `sbmd.handler.duration_ms`), so that argument-marshalling allocations are included. The histogram SHALL support `"driver"`, `"op_type"`, and `"resource_id"` attributes; `"resource_id"` SHALL be included when `opCtx->resourceId` is non-null and SHALL be omitted for attribute/event handler invocations where it is `nullptr`.

#### Scenario: Heap delta recorded per invocation
- **WHEN** a JS handler is invoked via `InvokeHandler` with a `driverStem` and `opType`
- **THEN** `sbmd.handler.heap_delta_bytes` contains one new observation attributed to that driver and op type

#### Scenario: Heap delta may be negative
- **WHEN** a JS handler invocation triggers implicit GC (allocation pressure)
- **THEN** `sbmd.handler.heap_delta_bytes` records a negative value, which is valid

### Requirement: Handler invocation duration tracking
The SBMD runtime SHALL record the wall-clock duration of each JS handler invocation as a histogram named `sbmd.handler.duration_ms`. Duration SHALL be measured from immediately before `JS_PushArg` to immediately after `JS_Call` returns in `SbmdHandlerInvoker::InvokeHandler`. The histogram SHALL support `"driver"`, `"op_type"`, and `"resource_id"` attributes; `"resource_id"` SHALL be included when `opCtx->resourceId` is non-null and SHALL be omitted for attribute/event handler invocations where it is `nullptr`.

#### Scenario: Duration recorded for each invocation
- **WHEN** a JS handler is invoked with a driver name and op type
- **THEN** `sbmd.handler.duration_ms` gains one observation greater than zero

#### Scenario: Timeout invocations are recorded
- **WHEN** a JS handler exceeds the `BARTON_CONFIG_SBMD_SCRIPT_TIMEOUT_MS` execution deadline and is interrupted
- **THEN** `sbmd.handler.duration_ms` still records the elapsed duration for that invocation

### Requirement: Handler invocation outcome tracking
The SBMD runtime SHALL count handler invocation outcomes using a counter named `sbmd.handler.outcome` with attributes `"driver"`, `"op_type"`, `"resource_id"` (omitted for attribute/event handler invocations where `resourceId` is `nullptr`), and `"outcome"`. Valid outcome values are: `"success"` (handler returned a non-error terminal), `"exception"` (JS exception thrown, not a timeout), `"timeout"` (script execution deadline exceeded), `"stack_overflow"` (JS_StackCheck failed before call), and `"error"` (handler returned a ResultTerminal::Error). Each invocation SHALL produce exactly one outcome record. The counter SHALL be incremented via `SbmdHandlerInvokerMetrics::RecordOutcome(driver, opType, resourceId, outcome)` — from `InvokeHandler` for all five outcomes: `"stack_overflow"` and `"exception"`/`"timeout"` before Parse is called; `"error"` or `"success"` after `SbmdResultExecutor::Parse()` returns, based on the terminal type (`"error"` when the terminal is `ResultTerminal::Error`, `"success"` for all other terminals). If `Parse()` returns `std::nullopt` (malformed driver result), no outcome is recorded. `RecordOutcome` SHALL include the `"resource_id"` attribute only when `resourceId` is non-null, allowing attribute/event handler call sites to pass `nullptr` to omit it.

#### Scenario: Success outcome counted
- **WHEN** a JS handler invocation returns a non-error terminal (Success, SendCommand, WriteAttribute, RequestCommand, or ReadAttribute)
- **THEN** `sbmd.handler.outcome` counter for `outcome="success"` increments by one

#### Scenario: Exception outcome counted
- **WHEN** a JS handler throws a JS exception (not a timeout)
- **THEN** `sbmd.handler.outcome` counter for `outcome="exception"` increments by one

#### Scenario: Timeout outcome counted
- **WHEN** a JS handler exceeds the `BARTON_CONFIG_SBMD_SCRIPT_TIMEOUT_MS` deadline and the interrupt handler fires
- **THEN** `sbmd.handler.outcome` counter for `outcome="timeout"` increments by one

#### Scenario: Stack overflow outcome counted
- **WHEN** `JS_StackCheck` returns nonzero before a handler call
- **THEN** `sbmd.handler.outcome` counter for `outcome="stack_overflow"` increments by one before `InvokeHandler` returns `std::nullopt`

#### Scenario: Error outcome counted
- **WHEN** a JS handler returns a `ResultTerminal::Error`
- **THEN** `sbmd.handler.outcome` counter for `outcome="error"` increments by one

### Requirement: JS mutex wait time tracking
The SBMD runtime SHALL record the time a request spends waiting to acquire the JS runtime mutex as a histogram named `sbmd.js.mutex.wait_ms`. This SHALL be measured from the point mutex acquisition begins until the lock is held, in all code paths that acquire the mutex for handler invocation. The measurement is centralized in `MQuickJsRuntime::Instance().AcquireMutex()`, which acquires the mutex and records the wait duration via `MQuickJsRuntimeMetrics::RecordMutexWait()` before returning the lock to the caller.

#### Scenario: Mutex wait recorded on contention
- **WHEN** two threads attempt to invoke SBMD handlers concurrently
- **THEN** the waiting thread records a non-zero observation in `sbmd.js.mutex.wait_ms`

#### Scenario: Mutex wait near zero when uncontested
- **WHEN** a handler invocation acquires the JS mutex without contention
- **THEN** `sbmd.js.mutex.wait_ms` records an observation close to zero

### Requirement: Driver load cost tracking
The SBMD runtime SHALL record, for each successfully loaded driver, the wall-clock time to evaluate its `.sbmd.js` file, register it, and reduce it to its claim metadata as a histogram named `sbmd.driver.load.duration_ms` with attribute `"driver"`. It SHALL be recorded once per driver at startup in `SbmdFactory::RegisterDriversFromDirectory`. It SHALL NOT include activation cost, because drivers are no longer activated at load.

#### Scenario: Load duration recorded per driver
- **WHEN** a `.sbmd.js` file is successfully loaded and registered
- **THEN** `sbmd.driver.load.duration_ms` contains one observation attributed to that driver's name

### Requirement: Driver registration total time tracking
The SBMD runtime SHALL record the total wall-clock time to discover, load, and register all SBMD drivers across every configured SBMD directory as a single histogram observation named `sbmd.driver.registration.total_ms`, measured from the start of `SbmdFactory::RegisterDrivers` (before iterating the configured directory list) to the point every configured directory has been processed and the final `sbmd.driver.registered.count` is recorded. `SbmdFactory::RegisterDriversFromDirectory` runs once per semicolon-separated directory and SHALL NOT itself start or stop this timer, so that a deployment with multiple configured directories (production + test-only directories, or a test harness's injected extra directory) yields one observation for the whole startup sequence rather than one partial observation per directory.

#### Scenario: Registration total recorded once per startup, independent of directory count
- **WHEN** `SbmdFactory::RegisterDrivers` finishes processing every configured directory (whether one directory or several)
- **THEN** `sbmd.driver.registration.total_ms` contains exactly one observation covering the entire pass, independent of how many directories or individual drivers were involved

### Requirement: SBMD bundle load time tracking
The SBMD runtime SHALL record the one-time cost of loading the SBMD utilities bundle and injecting the capture function into the shared JS context as a histogram named `sbmd.driver.bundle_load_ms`. This SHALL be recorded exactly once, when `SbmdFactory::RegisterDriversFromDirectory` successfully loads the bundle and injects the capture function, and SHALL NOT be recorded again on subsequent calls once the runtime is ready. A failed load is not recorded: it is logged and makes driver registration, and Matter subsystem startup, fail.

#### Scenario: Bundle load recorded on first registration pass
- **WHEN** the SBMD runtime is initialized and its first driver-registration pass loads the utilities bundle
- **THEN** `sbmd.driver.bundle_load_ms` contains exactly one observation

#### Scenario: Bundle load not re-recorded on subsequent passes
- **WHEN** `SbmdFactory::RegisterDriversFromDirectory` is called again after the runtime is already ready
- **THEN** `sbmd.driver.bundle_load_ms` observation count SHALL NOT increase

### Requirement: Registered driver count tracking
The SBMD runtime SHALL record the total number of successfully registered drivers as a gauge named `sbmd.driver.registered.count` once after all drivers have been loaded in `SbmdFactory::RegisterDriversFromDirectory`.

#### Scenario: Driver count reflects successful loads
- **WHEN** N drivers are successfully loaded and one fails
- **THEN** `sbmd.driver.registered.count` gauge records N

### Requirement: Driver load failure tracking
The SBMD runtime SHALL count driver load failures using a counter named `sbmd.driver.load.failure` with attributes `"driver"` (filename stem) and `"reason"`. Valid reason values are: `"file_read"` (file could not be opened or read), `"eval_failed"` (JS evaluation or registration extraction failed), and `"invalid_field"` (a numeric claim/version field is not an integer within its range; the driver is skipped). Activation no longer occurs at load, so `reason="activation_failed"` SHALL NOT be emitted here; runtime activation failures are tracked by the activation-failure counter (see Driver activation lifecycle tracking).

#### Scenario: Evaluation failure counted
- **WHEN** `SbmdLoader::LoadDriver` fails due to a JS evaluation or registration-extraction error
- **THEN** `sbmd.driver.load.failure` counter for `reason="eval_failed"` increments for that driver

#### Scenario: File read failure counted
- **WHEN** a `.sbmd.js` file cannot be opened or read during load
- **THEN** `sbmd.driver.load.failure` counter for `reason="file_read"` increments for that driver

#### Scenario: Invalid numeric field counted
- **WHEN** a `.sbmd.js` file is rejected at load because a numeric claim/version field is not an integer within its range
- **THEN** `sbmd.driver.load.failure` counter for `reason="invalid_field"` increments for that driver

### Requirement: JS exception event tracking
The SBMD runtime SHALL count JS exception events during lifecycle phases using a counter named `sbmd.js.exception` with attributes `"driver"` and `"phase"`. The `"driver"` attribute SHALL be set to the driver's filename stem when known (loading phase) and SHALL be omitted entirely when not known (init phase); implementations MUST NOT record an empty string or placeholder value. Valid phase values are: `"init"` (exception during runtime/polyfill initialization) and `"loading"` (exception during driver script evaluation). Handler-phase exceptions are captured by `sbmd.handler.outcome{outcome="exception"}` and are not recorded here.

#### Scenario: Loading phase exception counted
- **WHEN** a driver's `.sbmd.js` evaluation throws a JS exception
- **THEN** `sbmd.js.exception` counter for `phase="loading"` increments with the driver's filename stem

#### Scenario: Handler-invocation failure not counted as a JS exception event
- **WHEN** a JS handler throws or is stopped by the script timeout during invocation
- **THEN** `sbmd.handler.outcome` records `outcome="exception"` or `outcome="timeout"`, and `sbmd.js.exception` does not change

### Requirement: Deferred operation in-flight count
The SBMD runtime SHALL maintain a gauge named `sbmd.deferred.in_flight` representing the number of `requestCommand` operations currently parked waiting for a device response. The gauge SHALL be incremented when a `PendingOperation` is added to `pendingOperations` in `ExecuteRequestCommand` and decremented in `CompletePendingOperation`.

#### Scenario: In-flight count reflects active deferred ops
- **WHEN** a deferred operation is started and not yet resolved
- **THEN** `sbmd.deferred.in_flight` gauge is greater than zero

#### Scenario: In-flight count decrements on completion
- **WHEN** a deferred operation completes (success, error, or timeout)
- **THEN** `sbmd.deferred.in_flight` gauge decrements back toward zero

### Requirement: Deferred operation total duration tracking
The SBMD runtime SHALL record the total wall-clock duration of each deferred operation — from initial `ExecuteRequestCommand` to `CompletePendingOperation` — as a histogram named `sbmd.deferred.duration_ms` using `observabilityHistogramRecordWithAttrs` with attributes `"driver"`, `"op_type"` (from `pending.operationCtx.opType`), and `"resource_id"` (from `pending.operationCtx.resourceId`, omitted when null or empty). Duration includes device round-trip time.

#### Scenario: Total duration includes device round-trip
- **WHEN** a deferred operation completes after a device response
- **THEN** `sbmd.deferred.duration_ms` records a value greater than the JS execution time alone

### Requirement: Deferral depth distribution tracking
The SBMD runtime SHALL record the deferral depth at completion of each deferred operation as a histogram named `sbmd.deferred.depth` using `observabilityHistogramRecordWithAttrs` with attributes `"driver"`, `"op_type"`, and `"resource_id"` (omitted when null or empty). Depth 0 means the operation resolved after one round-trip; depth N means the operation re-armed N times.

#### Scenario: Single round-trip records depth zero
- **WHEN** a deferred operation resolves after one device response
- **THEN** `sbmd.deferred.depth` records 0 for that driver

#### Scenario: Re-armed operation records correct depth
- **WHEN** a deferred operation re-arms twice before resolving
- **THEN** `sbmd.deferred.depth` records 2 for that driver

### Requirement: Deferred operation timeout counting
The SBMD runtime SHALL count deferred operations that exceed their configured `overallDeadline` using a counter named `sbmd.deferred.timeout` with attributes `"driver"`, `"op_type"`, and `"resource_id"`. The deadline is set at operation start from `cmd.timeoutMs` if present, otherwise `driver.defaultTimeoutMs` if set, otherwise `PendingOperation::DEFAULT_OVERALL_TIMEOUT_MS` (30 s).

#### Scenario: Timeout counted when deadline exceeded
- **WHEN** a deferred operation's `overallDeadline` is exceeded before a device response arrives
- **THEN** `sbmd.deferred.timeout` counter increments for that driver

> **Note:** Integration test coverage for this scenario is planned as future work (task 9.6). It requires a dedicated test-only driver that arms `requestCommand` with a sub-millisecond `timeoutMs`, which in turn requires new test infrastructure (a new `.sbmd.js` spec file targeting an unused device type and a corresponding fixture).

### Requirement: Deferred operation max-depth-exceeded counting
The SBMD runtime SHALL count deferred operations terminated because they reached `MAX_DEFERRAL_DEPTH` (10) using a counter named `sbmd.deferred.max_depth` with attributes `"driver"`, `"op_type"`, and `"resource_id"`.

#### Scenario: Max depth counter increments on depth limit
- **WHEN** a deferred operation re-arms 10 times and `ContinueDeferredChain` rejects the next re-arm
- **THEN** `sbmd.deferred.max_depth` counter increments for that driver

> **Note:** Integration test coverage for this scenario is planned as future work (task 9.7). It requires a test-only driver whose response handler unconditionally re-arms with another `requestCommand`, which in turn requires new test infrastructure (a new `.sbmd.js` spec file and a fixture whose virtual device responds at least 11 times).

### Requirement: Subsystem metrics initialization
Each SBMD metrics class (`MQuickJsRuntimeMetrics`, `SbmdHandlerInvokerMetrics`, `SbmdFactoryMetrics`, `SpecBasedMatterDeviceDriverMetrics`) SHALL initialize its metric handles in its constructor. No explicit `InitializeMetrics()` / `ShutdownMetrics()` lifecycle calls are needed: handles are created when the owning object is constructed and persist for the process lifetime. `MQuickJsRuntimeMetrics` is constructed as an `inline static` member of `MQuickJsRuntime`; `SbmdHandlerInvokerMetrics` as a `static` member of `SbmdHandlerInvoker`; `SbmdFactoryMetrics` as a non-static member of the `SbmdFactory` singleton; `SpecBasedMatterDeviceDriverMetrics` as a `static` member of `SpecBasedMatterDeviceDriver`. No `MetricsRegistry` or centralized initialization sequence is required.

#### Scenario: Metrics available after first use
- **WHEN** any SBMD recording method is called
- **THEN** the call succeeds without error (handles are live from object construction)

#### Scenario: Recording before runtime initialization is safe
- **WHEN** a recording function is called before `MQuickJsRuntime::Instance().Initialize()`
- **THEN** the call is silently ignored without crashing

### Requirement: GC cycle count tracking
The SBMD runtime SHALL count GC cycles using a counter named `sbmd.js.gc.count`. The counter SHALL increment by one each time the mquickjs garbage collector completes a cycle. In production, all cycles are allocator-triggered (implicit); the callback also fires for explicit `JS_GC()` calls, which appear only in tests. The counter is incremented in the `is_end == 1` phase of the `JS_SetGCCallback` callback registered by `MQuickJsRuntime::Instance().Initialize()`.

#### Scenario: GC cycle increments counter
- **WHEN** a GC cycle completes (via explicit `JS_GC()` call or allocator trigger)
- **THEN** `sbmd.js.gc.count` increments by one

### Requirement: GC cycle duration tracking
The SBMD runtime SHALL record the duration of each GC cycle as a histogram named `sbmd.js.gc.duration_ms`. Duration is measured from the `is_end == 0` callback (GC starting) to the `is_end == 1` callback (GC finished), in milliseconds. Each completed GC cycle produces exactly one histogram observation.

#### Scenario: GC duration recorded per cycle
- **WHEN** a GC cycle completes
- **THEN** `sbmd.js.gc.duration_ms` gains one observation with a non-negative value

### Requirement: GC root list size tracking
The SBMD runtime SHALL maintain a gauge named `sbmd.js.gc_roots` reflecting the total number of live GC roots currently registered on the JS context via `JS_PushGCRef` (push/pop stack) and `JS_AddGCRef` (add/delete list), as returned by `JS_GetGCRootCount()`. The gauge SHALL be updated with each call to `MQuickJsRuntimeMetrics::RecordHeapSnapshot()` (both in-activity and idle captures). A monotonically growing gauge value indicates GC root leaks from any source — `SafeJSValue` misuse, direct `JSValue` usage, or other root registrations.

#### Scenario: GC root count reflects live roots
- **WHEN** `MQuickJsRuntimeMetrics::RecordHeapSnapshot()` is called with live `SafeJSValue` objects held
- **THEN** `sbmd.js.gc_roots` gauge records a value greater than zero

#### Scenario: GC root count is stable after driver teardown
- **WHEN** all `SafeJSValue` objects for a driver are destroyed and a snapshot is taken
- **THEN** `sbmd.js.gc_roots` gauge does not increase relative to its pre-load value

### Requirement: GC instrumentation compile-time guard
The build SHALL fail at compile time with an explicit, actionable error if `BARTON_CONFIG_SBMD_GC_INSTRUMENTATION` is defined without the mquickjs GC-callback API (`JS_SetGCCallback` / `JS_GetGCRootCount`, added by `docker/patches/mquickjs/0003-add-gc-callback-and-root-count.patch`) being present. Patch `0003` SHALL define a `MQUICKJS_HAS_GC_CALLBACK` capability macro in `mquickjs.h` when applied. `MQuickJsRuntime.cpp` SHALL `#error` when `BARTON_CONFIG_SBMD_GC_INSTRUMENTATION` is defined and `MQUICKJS_HAS_GC_CALLBACK` is not, naming both the missing patch and the CMake option to disable as remediation.

#### Scenario: Compile error when instrumentation is enabled without the patch
- **WHEN** a build defines `BARTON_CONFIG_SBMD_GC_INSTRUMENTATION` against an mquickjs build that does not have patch `0003` applied
- **THEN** compilation SHALL fail with a `#error` naming the missing patch and the option to disable, instead of an unresolved-symbol link failure

#### Scenario: Clean compile when the patch is present
- **WHEN** `BARTON_CONFIG_SBMD_GC_INSTRUMENTATION` is defined and mquickjs patch `0003` (defining `MQUICKJS_HAS_GC_CALLBACK`) is applied
- **THEN** `MQuickJsRuntime.cpp` compiles without triggering the guard

### Requirement: Driver activation lifecycle tracking
Because drivers are loaded inactive and activated on demand when a device first binds (and deactivated when the last device is removed), the SBMD runtime SHALL record the following under `BARTON_CONFIG_SBMD_METRICS`, owned by `SpecBasedMatterDeviceDriver`:
- a counter `sbmd.driver.activation` with attribute `"driver"` (filename stem), incremented on each successful on-demand activation;
- a counter `sbmd.driver.deactivation` with attribute `"driver"`, incremented on each deactivation;
- a gauge `sbmd.driver.active.count` set to the live number of activated drivers on each activation/deactivation transition (and published once after startup registration);
- a histogram `sbmd.driver.activation.duration_ms` with attribute `"driver"`, recording the time to activate a driver on demand;
- a counter `sbmd.driver.activation.failure` with attributes `"driver"` and `"reason"`, incremented when a bind-time activation fails. Valid reason values are:
  - `"read_failed"`: the spec file could not be read;
  - `"invalid_field"`: a numeric claim/version field in the re-read spec is not an integer within its range;
  - `"load_failed"`: the re-read spec could not be evaluated or its registration extracted;
  - `"claim_mismatch"`: the re-read spec's claim identity no longer matches the claim metadata;
  - `"version_mismatch"`: the re-read device-class or endpoint profile version/set no longer matches the values cached at construction;
  - `"runtime_unavailable"`: the JS runtime has been shut down.

#### Scenario: Activation recorded on first bind
- **WHEN** a device first binds to an inactive driver and activation succeeds
- **THEN** `sbmd.driver.activation` increments for that driver, `sbmd.driver.active.count` reflects the new active total, and `sbmd.driver.activation.duration_ms` records one observation

#### Scenario: Deactivation recorded on last-device removal
- **WHEN** the last device bound to an active driver is removed
- **THEN** `sbmd.driver.deactivation` increments for that driver and `sbmd.driver.active.count` reflects the reduced active total

#### Scenario: Activation failure counted with reason
- **WHEN** a bind-time activation fails because the re-read spec cannot be read, contains an invalid numeric field, cannot be evaluated, or no longer matches the claim metadata
- **THEN** `sbmd.driver.activation.failure` increments for that driver with `reason` set to `"read_failed"`, `"invalid_field"`, `"load_failed"`, or `"claim_mismatch"` respectively

#### Scenario: Version-mismatch activation failure counted
- **WHEN** a bind-time activation is rejected because the re-read device-class or profile version/set no longer matches the cached values
- **THEN** `sbmd.driver.activation.failure` increments for that driver with `reason="version_mismatch"`
