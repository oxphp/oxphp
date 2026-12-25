use crate::async_types::AsyncTask;
use crate::metrics::Metrics;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, PoisonError};

/// Dedicated worker pool for async promise task execution.
/// Separate from the HTTP worker pool to prevent deadlocks.
pub struct AsyncWorkerPool {
    task_tx: crossbeam_channel::Sender<AsyncTask>,
    // Only read in #[cfg(feature = "php")] start() — suppress dead_code on non-php builds.
    #[allow(dead_code)]
    task_rx: crossbeam_channel::Receiver<AsyncTask>,
    /// The running threads. A thread that retires pushes its replacement's
    /// handle here before it exits.
    workers: Arc<Mutex<Vec<std::thread::JoinHandle<()>>>>,
    shutdown: Arc<AtomicBool>,
    worker_count: usize,
    #[allow(dead_code)]
    metrics: Option<Arc<Metrics>>,
}

impl AsyncWorkerPool {
    /// Create a new async worker pool. Returns None if worker_count is 0 (disabled).
    pub fn new(
        worker_count: usize,
        queue_capacity: usize,
        metrics: Option<Arc<Metrics>>,
    ) -> Option<Self> {
        if worker_count == 0 {
            return None;
        }
        let capacity = if queue_capacity == 0 {
            worker_count * 64
        } else {
            queue_capacity
        };
        let (task_tx, task_rx) = crossbeam_channel::bounded(capacity);
        Some(Self {
            task_tx,
            task_rx,
            workers: Arc::new(Mutex::new(Vec::with_capacity(worker_count))),
            shutdown: Arc::new(AtomicBool::new(false)),
            worker_count,
            metrics,
        })
    }

    /// Get a clone of the task sender for dispatching async tasks.
    pub fn task_sender(&self) -> crossbeam_channel::Sender<AsyncTask> {
        self.task_tx.clone()
    }

    /// Number of configured workers.
    pub fn worker_count(&self) -> usize {
        self.worker_count
    }

    /// Start all async worker threads. Must be called AFTER php_module_startup().
    /// For now, workers are stub implementations (actual PHP task execution will be added later).
    #[cfg(feature = "php")]
    pub fn start(&mut self) {
        crate::php::sapi::set_async_pool_threads(self.worker_count);
        for id in 0..self.worker_count {
            let thread = PoolThread {
                id,
                rx: self.task_rx.clone(),
                shutdown: self.shutdown.clone(),
                metrics: self.metrics.clone(),
                workers: Arc::clone(&self.workers),
                retry: None,
            };
            if let Err(e) = spawn_pool_thread(thread) {
                panic!("Failed to spawn async worker {id}: {e}");
            }
        }
        tracing::info!(workers = self.worker_count, "Async worker pool started");
    }

    /// Signal all workers to shut down and join threads, as long as the
    /// process's exit deadline allows (see `thread_exit`).
    pub fn shutdown(&mut self) {
        self.shutdown.store(true, Ordering::Relaxed);
        let until = crate::executor::thread_exit::join_deadline();
        // Until the list is empty: a thread that retires adds its
        // replacement before it exits, so joining it is what makes the
        // replacement's handle visible here. The lock is not held across the
        // join, which would keep a retiring thread from adding it.
        loop {
            let next = self
                .workers
                .lock()
                .unwrap_or_else(PoisonError::into_inner)
                .pop();
            let Some(handle) = next else { break };
            crate::executor::thread_exit::join(handle, until);
        }
        tracing::info!("Async worker pool shut down");
    }

    /// Check if the pool is shut down.
    pub fn is_shutdown(&self) -> bool {
        self.shutdown.load(Ordering::Relaxed)
    }
}

impl Drop for AsyncWorkerPool {
    fn drop(&mut self) {
        let running = !self
            .workers
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .is_empty();
        if running {
            self.shutdown();
        }
    }
}

/// What a pool thread runs with; a thread that retires hands it to its
/// replacement.
#[cfg(feature = "php")]
#[derive(Clone)]
struct PoolThread {
    id: usize,
    rx: crossbeam_channel::Receiver<AsyncTask>,
    shutdown: Arc<AtomicBool>,
    metrics: Option<Arc<Metrics>>,
    workers: Arc<Mutex<Vec<std::thread::JoinHandle<()>>>>,
    /// For a replacement, how long to wait before starting the next one if
    /// this one cannot open its PHP request. `None` for the threads the pool
    /// starts with, which are not tried again.
    retry: Option<std::time::Duration>,
}

/// How a pool thread's run ended.
#[cfg(feature = "php")]
enum PoolThreadEnd {
    /// The pool shut down.
    Exited,
    /// It retired, and is to be replaced.
    Retired,
    /// It could not open its PHP request, and ran no task.
    StartupFailed,
}

/// The wait before the first new try at starting a replacement pool thread.
#[cfg(any(feature = "php", test))]
const RETRY_FIRST: std::time::Duration = std::time::Duration::from_millis(100);
/// The longest wait between two tries.
#[cfg(any(feature = "php", test))]
const RETRY_MAX: std::time::Duration = std::time::Duration::from_secs(5);
/// How often a wait between tries looks at the shutdown flag.
#[cfg(any(feature = "php", test))]
const RETRY_POLL: std::time::Duration = std::time::Duration::from_millis(50);

/// Start a replacement pool thread with `spawn`, after waiting `delay`, and
/// try again after a longer wait each time it fails, until it starts or the
/// pool shuts down. `spawn` is given the wait its thread is to use if that
/// thread cannot open its PHP request. False when the pool shut down first:
/// the replacement, counted in, never runs.
#[cfg(any(feature = "php", test))]
fn start_replacement(
    worker: usize,
    mut delay: std::time::Duration,
    shutdown: &AtomicBool,
    mut sleep: impl FnMut(std::time::Duration),
    mut spawn: impl FnMut(std::time::Duration) -> std::io::Result<()>,
) -> bool {
    loop {
        let mut waited = std::time::Duration::ZERO;
        while waited < delay {
            if shutdown.load(Ordering::Relaxed) {
                return false;
            }
            let step = RETRY_POLL.min(delay - waited);
            sleep(step);
            waited += step;
        }
        if shutdown.load(Ordering::Relaxed) {
            return false;
        }
        let retry = (delay * 2).clamp(RETRY_FIRST, RETRY_MAX);
        match spawn(retry) {
            Ok(()) => return true,
            Err(e) => {
                tracing::error!(
                    worker,
                    error = %e,
                    retry_in = ?retry,
                    "could not start a thread to replace a retired async worker thread"
                );
                delay = retry;
            }
        }
    }
}

/// Spawn a pool thread and add its handle to the pool's list.
#[cfg(feature = "php")]
fn spawn_pool_thread(thread: PoolThread) -> std::io::Result<()> {
    let workers = Arc::clone(&thread.workers);
    let handle = std::thread::Builder::new()
        .name(format!("async-worker-{}", thread.id))
        .spawn(move || {
            let interrupt = Arc::new(crate::php::worker_registry::InterruptTarget::new());
            // The thread keeps a single request open until it exits, and a pool
            // thread is replaced only when it retires, so a panic that unwinds
            // it ends the process.
            let abort_on_panic = crate::executor::AbortOnUnwind("in the async pool");
            let end = async_worker_thread(
                thread.id,
                thread.rx.clone(),
                thread.shutdown.clone(),
                thread.metrics.clone(),
                &interrupt,
            );
            drop(abort_on_panic);
            // An awaiter — an HTTP worker, or another pool thread for a
            // nested task — can outlive this thread, still hold a task
            // it ran and kick it; withdraw the address and wait those
            // kicks out before the memory it names is freed. Without
            // the release, a PHP thread spawned after this one is
            // joined can be handed its recycled id, and TSRM then frees
            // these resources from that thread — which crashes the
            // process from PHP 8.6 on, where the allocator's globals
            // are native thread-local storage.
            interrupt.retire();
            crate::executor::sapi::release_php_thread();
            let delay = match (end, thread.retry) {
                (PoolThreadEnd::Exited, _) => return,
                (PoolThreadEnd::Retired, _) => std::time::Duration::ZERO,
                (PoolThreadEnd::StartupFailed, Some(delay)) => delay,
                // No RSHUTDOWN runs to count this thread out, and it runs no task.
                (PoolThreadEnd::StartupFailed, None) => {
                    crate::php::sapi::async_pool_thread_stopped();
                    return;
                }
            };
            let shutdown = Arc::clone(&thread.shutdown);
            let started =
                start_replacement(thread.id, delay, &shutdown, std::thread::sleep, |retry| {
                    spawn_pool_thread(PoolThread {
                        retry: Some(retry),
                        ..thread.clone()
                    })
                });
            if !started {
                // Counted in when this thread, or the one it replaced, retired.
                crate::php::sapi::async_pool_thread_stopped();
            }
        })?;
    // A thread that retired has ended; until joined it keeps its stack.
    let ended: Vec<_> = {
        let mut workers = workers.lock().unwrap_or_else(PoisonError::into_inner);
        let (ended, running) = std::mem::take(&mut *workers)
            .into_iter()
            .partition(|h: &std::thread::JoinHandle<()>| h.is_finished());
        *workers = running;
        workers.push(handle);
        ended
    };
    for h in ended {
        let _ = h.join();
    }
    Ok(())
}

/// A task fiber currently in flight (suspended at an await/sleep or completing)
/// in an async worker. Tracked by fiber id so the driver can deliver the result
/// and propagate cancellation.
#[cfg(feature = "php")]
struct InFlight {
    result_tx: tokio::sync::oneshot::Sender<crate::async_types::AsyncResult>,
    /// Shared with the promise: its `cancelled` flag is flipped when the awaiter
    /// gives up (await timeout). The driver then asks the scheduler to unwind the
    /// suspended fiber instead of letting it run to completion unobserved. Held
    /// here so the allocation (and the fiber's borrowed pointer into its
    /// `cancelled` cell) stays alive until the fiber is released and drained.
    cancelled: Arc<crate::async_types::CancelShared>,
    /// Holds OPcache restarts back until the fiber, which runs the task's code
    /// from the shared memory, is released.
    _opcache_hold: Option<crate::php::opcache_restart::Hold>,
    /// The dispatching request's trace context, which the fiber borrows by
    /// address until it is released.
    _trace: Option<Arc<crate::async_types::TaskTrace>>,
}

/// Returns the in-flight permit a dequeued task holds (reserved at dispatch) on
/// drop unless `committed`. The worker creates one per task; every early-exit
/// path from task handling gives the permit back, while the spawn-and-insert
/// path commits it so the `InFlight` entry owns it and `drain_completed`
/// releases it at completion. Mirrors the dispatch-side guard so the
/// process-global counter stays balanced across both halves of a task's life.
#[cfg(feature = "php")]
struct WorkerPermitGuard {
    committed: bool,
}

#[cfg(feature = "php")]
impl Drop for WorkerPermitGuard {
    fn drop(&mut self) {
        if !self.committed {
            crate::php::sapi::async_inflight_release();
        }
    }
}

/// How long a thread whose exit is scheduled takes no new task so that what it
/// has in hand ends and it reaches the idle moment it retires at. Bounded: a
/// task in flight can be waiting on one still queued, which this thread may be
/// the only one to take, and past this the thread takes tasks again and retires
/// at the next idle moment it reaches. Longer than the grace a retiring worker
/// gives its requests: nothing waiting on this queue has a deadline the server
/// set, while a thread that takes tasks again before it is idle goes on running
/// them on the state it is to be replaced for.
#[cfg(feature = "php")]
const RETIRE_GRACE: std::time::Duration = std::time::Duration::from_secs(1);

/// Whether the calling async thread should take no new task this turn because
/// its exit is scheduled; `seen_at` keeps when it first was.
#[cfg(feature = "php")]
fn exit_wants_idle(seen_at: &mut Option<std::time::Instant>) -> bool {
    // SAFETY: on an async pool thread, whose bridge context `PhpThread::enter`
    // initialised before its loop began.
    if !unsafe { crate::php::bindings::oxphp_bridge_is_exit_scheduled() } {
        return false;
    }
    seen_at
        .get_or_insert_with(std::time::Instant::now)
        .elapsed()
        < RETIRE_GRACE
}

/// Main loop for each async worker thread.
///
/// Each worker initialises TSRM, performs a single `php_request_startup()`,
/// then loops: recv task → reset state → execute closure → deep-copy result → send → free args.
/// On exit (shutdown, channel disconnect, or retirement), calls `php_request_shutdown()`.
#[cfg(feature = "php")]
fn async_worker_thread(
    id: usize,
    rx: crossbeam_channel::Receiver<AsyncTask>,
    shutdown: Arc<AtomicBool>,
    metrics: Option<Arc<Metrics>>,
    interrupt: &Arc<crate::php::worker_registry::InterruptTarget>,
) -> PoolThreadEnd {
    use crate::async_types::AsyncResult;
    use crate::bridge::ffi;
    use crate::php::{bindings, sapi};
    use std::ffi::{c_int, c_void};

    let thread_name = std::thread::current()
        .name()
        .unwrap_or("async-worker")
        .to_string();

    // Mark this thread as async worker in Rust TLS
    sapi::set_is_async_worker(true);

    // 1. Attach this thread to PHP (TSRM, bridge context, worker ID); plugins
    //    see it run until `_php_thread` drops.
    let _php_thread = unsafe { crate::php::thread::PhpThread::enter(id) };
    unsafe {
        ffi::oxphp_bridge_set_async_worker(1);
    }

    // 2. php_request_startup — a single long-lived request for the worker lifetime.
    //    Set minimal request info so PHP can initialize properly.
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default();
    unsafe {
        bindings::oxphp_bridge_set_request_time(now.as_secs_f64());
        bindings::oxphp_bridge_set_request_info(
            c"GET".as_ptr(),
            std::ptr::null(),
            std::ptr::null(),
            0,
        );
    }

    // The thread's one PHP request lasts as long as the thread.
    if !unsafe { crate::php::thread::open_request(crate::plugin::RequestScope::Thread) } {
        tracing::error!(id, "php_request_startup() failed in async worker");
        return PoolThreadEnd::StartupFailed;
    }
    // The guard in the spawn closure is not enough: a panic unwinds this frame
    // first, and `_php_thread` would tell plugins the thread is stopping while
    // its request is still open.
    let request_open = crate::executor::AbortOnUnwind("with a PHP request open");

    // That startup armed the engine's execution timer, with max_execution_time
    // or, where a deployment sets one, max_input_time. This thread is not a
    // request: it keeps the one request open for its whole life, so the timer
    // would run out once and end whichever task was executing opcodes at that
    // moment. Take it off before the thread can accept work, so that nothing it
    // runs is ever under this deadline — once the timer has run out,
    // PG(connection_status) holds a timeout bit that nothing on the task path
    // clears. From here on the only thing that arms the thread's timer is the
    // max_execution_time ini handler, which takes it straight back off for a
    // pool thread; so this is the whole of what the thread ever carries.
    unsafe { ffi::oxphp_async_drop_execution_timer() };

    // Capture this worker thread's &EG(vm_interrupt) so a CPU-bound task fiber
    // can be interrupted cross-thread by an awaiter that times out (Path B).
    // The address is stable for the thread's lifetime once the request is up.
    unsafe {
        ffi::oxphp_capture_vm_interrupt();
        interrupt.publish(ffi::oxphp_bridge_vm_interrupt_addr());
    }

    tracing::info!(worker = %thread_name, "Async worker thread started");

    // 3. Task loop — fiber-driven.
    //
    // Each received task is spawned into a scheduler fiber, which runs to its
    // first suspend (await / sleep / channel) or to completion. The driver
    // then ticks suspended fibers and drains any that completed, serialising
    // their result and releasing the fiber. Several tasks can be in-flight at
    // once when they suspend, so we track each pending result by fiber id.
    use std::collections::HashMap;

    let mut in_flight: HashMap<i64, InFlight> = HashMap::new();
    // Tasks that have ended but whose result is held back, keyed by the task's
    // fiber id (see `drain_completed`).
    let mut held: HashMap<i64, (InFlight, AsyncResult)> = HashMap::new();
    let mut tasks_executed: u64 = 0;
    let mut warned_output = false;
    // Set once shutdown is observed with fibers still in flight: the drain has
    // until this instant to finish before stragglers are abandoned.
    let mut shutdown_drain_deadline: Option<std::time::Instant> = None;

    // How long the driver waits when a turn of the loop moved nothing. It
    // starts short, so a fiber that another thread made ready is picked up
    // close to the moment it became ready, and doubles up to a ceiling, so a
    // fiber parked on a half-second timer does not cost a wakeup every
    // millisecond for the whole park. Any progress puts it back at the floor.
    const BACKOFF_MIN: std::time::Duration = std::time::Duration::from_micros(50);
    const BACKOFF_MAX: std::time::Duration = std::time::Duration::from_millis(10);
    // The ceiling is what the driver is prepared to wait before looking again
    // for something only another thread can tell it: a promise settled on
    // another worker, or an awaiter that has given up and wants its task
    // unwound. Neither announces itself, so both are found by looking, and the
    // ceiling is how late they can be found. Deadlines this thread set itself
    // are not in that class — a sleep timer, a per-call await timeout, a hooked
    // socket's read deadline — so the wait below is cut short at the earliest
    // of them and the ceiling never applies to any of them.
    //
    // The shutdown drain keeps a fixed interval: it is bounded by a deadline of
    // its own, and widening the gap between its cancel-and-tick rounds would
    // only spend that budget on waiting.
    const BACKOFF_SHUTDOWN: std::time::Duration = std::time::Duration::from_millis(1);
    let mut backoff = BACKOFF_MIN;

    // A task the idle wait below took off the queue, to be run on the next
    // turn of the loop.
    let mut carried: Option<AsyncTask> = None;
    let mut replace = false;
    // When this thread first found its exit scheduled with tasks in hand.
    let mut exit_seen_at: Option<std::time::Instant> = None;

    crate::php::opcache_restart::thread_ready(crate::php::opcache_restart::ThreadKind::AsyncPool);

    loop {
        let shutting_down = shutdown.load(Ordering::Relaxed);

        // Only with nothing in hand: the thread's request closes on the way
        // out, and a task fiber or a drain still pending belongs to it.
        if !shutting_down
            && carried.is_none()
            && in_flight.is_empty()
            && held.is_empty()
            && !sapi::deferred_drains_pending()
        {
            if let Some(why) = crate::php::opcache_restart::retire_reason() {
                tracing::info!(worker = %thread_name, "Async worker thread retiring: {why}");
                replace = true;
                break;
            }
            // Raised by the extension when a bailout, or memory_limit it could
            // not put back, left the thread in a state only a fresh one puts
            // right; it logs the cause itself. Taken at an idle moment like the
            // restart above, which the thread reaches by taking no new task
            // for a while — see `RETIRE_GRACE` below.
            // SAFETY: reads this thread's bridge context, which
            // `PhpThread::enter` initialised at the top of this function.
            if unsafe { bindings::oxphp_bridge_is_exit_scheduled() } {
                tracing::info!(
                    worker = %thread_name,
                    "Async worker thread retiring: the extension scheduled an exit"
                );
                replace = true;
                break;
            }
        }

        // Exit only once every in-flight fiber is drained. On shutdown we stop
        // accepting new work but keep ticking and cancelling suspended fibers so
        // their PHP stacks unwind (finally / destructors run), awaiters receive a
        // result, and in-flight permits are released — instead of abandoning the
        // fibers. Bounded by a short deadline so a task that refuses to unwind
        // (e.g. heavy work in a finally block) can't hang shutdown forever.
        if shutting_down {
            // A task the idle wait carried over has already left the queue, so
            // it leaves through the drain like any other: spawned below and
            // unwound by the cancellation this block issues. Breaking with it
            // still in hand would drop its result channel under an awaiter that
            // is still waiting, and lose the in-flight permit it holds.
            if in_flight.is_empty() && held.is_empty() && carried.is_none() {
                break;
            }
            let deadline = *shutdown_drain_deadline.get_or_insert_with(|| {
                std::time::Instant::now() + std::time::Duration::from_secs(2)
            });
            if std::time::Instant::now() >= deadline {
                tracing::warn!(
                    worker = id,
                    abandoned = in_flight.len(),
                    held = held.len(),
                    "async shutdown drain timed out; abandoning in-flight fibers"
                );
                break;
            }
            // Cancel every still-running fiber so the scheduler unwinds it on the
            // next tick. Re-issued each iteration to catch a fiber that re-parks
            // (the resume clears its cancel flag).
            for &fiber_id in in_flight.keys() {
                unsafe { ffi::oxphp_bridge_async_cancel(fiber_id) };
            }
        }

        // Tasks left on the queue here are taken by the other threads, or by
        // this one once its wait for an OPcache restart ends or `RETIRE_GRACE`
        // runs out.
        let stop_taking = !shutting_down
            && (crate::php::opcache_restart::stop_taking_work(
                crate::php::opcache_restart::ThreadKind::AsyncPool,
            ) || exit_wants_idle(&mut exit_seen_at));

        // Block for new work only when idle; when fibers are in flight, poll
        // non-blocking so we keep driving them to completion.
        let maybe_task = if let Some(task) = carried.take() {
            // Already off the queue, so it is this worker's to run even if
            // shutdown was signalled in between: dropping it here would close
            // its result channel and answer an awaiter that is still waiting.
            Some(task)
        } else if shutting_down || stop_taking {
            None
        } else if in_flight.is_empty() && !sapi::deferred_drains_pending() {
            match rx.recv_timeout(std::time::Duration::from_millis(200)) {
                Ok(t) => Some(t),
                Err(crossbeam_channel::RecvTimeoutError::Timeout) => None,
                Err(crossbeam_channel::RecvTimeoutError::Disconnected) => break,
            }
        } else {
            match rx.try_recv() {
                Ok(t) => Some(t),
                Err(crossbeam_channel::TryRecvError::Empty) => None,
                // No new tasks will arrive, but keep draining in-flight fibers.
                Err(crossbeam_channel::TryRecvError::Disconnected) => None,
            }
        };

        let mut progressed = false;

        if let Some(task) = maybe_task {
            progressed = true;
            let zval_size = unsafe { ffi::oxphp_zval_size() };

            // The dequeued task holds one in-flight permit (reserved at
            // dispatch). Return it on any early exit from the block below; on
            // the spawn-and-insert path we commit so the InFlight entry owns it
            // and drain_completed releases it once the task completes.
            let mut task_permit = WorkerPermitGuard { committed: false };

            'task: {
                // Cancelled before we even start? SeqCst, and `started` first:
                // a canceller that finds `started` unset counts on this load
                // seeing its flag (see `CancelShared::started`).
                task.cancelled.started.store(true, Ordering::SeqCst);
                if task.cancelled.cancelled.load(Ordering::SeqCst) {
                    free_task_args(&task);
                    free_op_array_buf(&task);
                    let _ = task.result_tx.send(AsyncResult {
                        success: false,
                        serialized_value: std::ptr::null_mut(),
                        serialized_value_len: 0,
                        exception_class: Some("OxPHP\\Async\\AsyncException".into()),
                        exception_message: Some("Task cancelled before execution".into()),
                        keepalive: None,
                    });
                    if let Some(ref m) = metrics {
                        m.async_task_cancelled();
                    }
                    break 'task;
                }

                // Reset PHP state before a task only when the worker is idle —
                // doing it while other fibers are suspended would clobber what
                // error and output state of theirs stays on the thread, such as
                // ob_implicit_flush(). Concurrent tasks share the worker's
                // superglobals, as in the previous synchronous model.
                if in_flight.is_empty() {
                    unsafe { ffi::oxphp_async_reset() };
                }

                // Deserialize args on THIS thread's heap (correct emalloc)
                let local_args = if task.argc > 0 && !task.serialized_args.is_null() {
                    let layout =
                        std::alloc::Layout::from_size_align(zval_size * task.argc as usize, 8)
                            .expect("invalid layout for args");
                    let buf = unsafe { std::alloc::alloc_zeroed(layout) };
                    if buf.is_null() {
                        free_task_args(&task);
                        let _ = task.result_tx.send(AsyncResult {
                            success: false,
                            serialized_value: std::ptr::null_mut(),
                            serialized_value_len: 0,
                            exception_class: Some("RuntimeException".into()),
                            exception_message: Some("Failed to allocate args buffer".into()),
                            keepalive: None,
                        });
                        break 'task;
                    }
                    let rc = unsafe {
                        ffi::oxphp_portable_deserialize(
                            task.serialized_args,
                            task.serialized_args_len,
                            task.argc,
                            buf as *mut c_void,
                        )
                    };
                    if rc != 0 {
                        unsafe { std::alloc::dealloc(buf, layout) };
                        free_task_args(&task);
                        let _ = task.result_tx.send(AsyncResult {
                            success: false,
                            serialized_value: std::ptr::null_mut(),
                            serialized_value_len: 0,
                            exception_class: Some("RuntimeException".into()),
                            exception_message: Some("Failed to deserialize arguments".into()),
                            keepalive: None,
                        });
                        break 'task;
                    }
                    // Free the serialized buffer now that we've deserialized
                    unsafe { ffi::oxphp_portable_free(task.serialized_args) };
                    buf as *mut c_void
                } else {
                    // Free empty serialized buffer if present
                    if !task.serialized_args.is_null() {
                        unsafe { ffi::oxphp_portable_free(task.serialized_args) };
                    }
                    std::ptr::null_mut()
                };

                // Deserialize static_vars (closure use-vars) on THIS thread's heap
                let local_static_vars = if !task.serialized_static_vars.is_null()
                    && task.serialized_static_vars_len > 0
                {
                    let mut ht_ptr: *mut c_void = std::ptr::null_mut();
                    let rc = unsafe {
                        ffi::oxphp_portable_deserialize_ht(
                            task.serialized_static_vars,
                            task.serialized_static_vars_len,
                            &mut ht_ptr,
                        )
                    };
                    unsafe { ffi::oxphp_portable_free(task.serialized_static_vars) };
                    if rc != 0 || ht_ptr.is_null() {
                        free_local_args(local_args, task.argc, zval_size);
                        let _ = task.result_tx.send(AsyncResult {
                            success: false,
                            serialized_value: std::ptr::null_mut(),
                            serialized_value_len: 0,
                            exception_class: Some("RuntimeException".into()),
                            exception_message: Some("Failed to deserialize static vars".into()),
                            keepalive: None,
                        });
                        break 'task;
                    }
                    ht_ptr
                } else {
                    if !task.serialized_static_vars.is_null() {
                        unsafe { ffi::oxphp_portable_free(task.serialized_static_vars) };
                    }
                    std::ptr::null_mut()
                };

                // Hand this worker's interrupt target to the shared cancel state
                // so a timed-out awaiter can break into this fiber if it goes
                // CPU-bound (Path B). `cancel_cell` is a stable pointer into
                // that same allocation — the scheduler stores it on the fiber and
                // the interrupt handler reads it to decide whether to unwind. The
                // allocation outlives the fiber via InFlight (inserted below).
                // Each task's cancel state is new and picked up once, so the set
                // cannot find it already filled.
                let _ = task.cancelled.worker_interrupt.set(Arc::clone(interrupt));
                let cancel_cell = &task.cancelled.cancelled as *const std::sync::atomic::AtomicBool
                    as *mut c_void;

                // The task's hold ends with the task; what its code leaves in
                // this thread's request does not.
                if task.opcache_hold.is_some() {
                    crate::php::opcache_restart::adopt();
                }
                let task_trace = task
                    .trace
                    .as_deref()
                    .map_or(std::ptr::null(), |trace| trace as *const _ as *const c_void);
                // A fatal error in a task that ended before PHP logged its line
                // leaves the mark for that line up.
                crate::php::php_log::EchoMark::clear();

                // Spawn the task into a scheduler fiber. The closure is
                // reconstructed and run to its first suspend or completion
                // inside the call; args / static_vars / op_array are consumed
                // there, so free them immediately afterwards.
                // SAFETY: on this pool thread, inside its open PHP request;
                // `local_args` and `local_static_vars` were deserialized onto
                // this thread's heap above and `op_array_buf` is freed only
                // after the call, and `cancel_cell` points into `task.cancelled`
                // and `task_trace` into `task.trace`, both of which `InFlight`
                // keeps alive for as long as the fiber can read them.
                let fiber_id = unsafe {
                    ffi::oxphp_bridge_async_spawn(
                        task.op_array_buf as *const c_void,
                        local_static_vars,
                        task.bind_this as c_int,
                        task.argc,
                        local_args,
                        cancel_cell,
                        task.code_in_request_memory as c_int,
                        task_trace,
                    )
                };

                free_local_args(local_args, task.argc, zval_size);
                if !local_static_vars.is_null() {
                    unsafe { ffi::oxphp_portable_free_ht(local_static_vars) };
                }
                free_op_array_buf(&task);

                if fiber_id < 0 {
                    // At per-worker fiber capacity (or allocation failure).
                    let _ = task.result_tx.send(AsyncResult {
                        success: false,
                        serialized_value: std::ptr::null_mut(),
                        serialized_value_len: 0,
                        exception_class: Some("OxPHP\\Async\\AsyncException".into()),
                        exception_message: Some("Async worker at fiber capacity".into()),
                        keepalive: None,
                    });
                    if let Some(ref m) = metrics {
                        m.async_task_failed();
                    }
                    break 'task;
                }

                in_flight.insert(
                    fiber_id,
                    InFlight {
                        result_tx: task.result_tx,
                        cancelled: task.cancelled.clone(),
                        _opcache_hold: task.opcache_hold,
                        _trace: task.trace,
                    },
                );
                // The InFlight entry now owns the permit; drain releases it.
                task_permit.committed = true;
            }
        }

        // Drive suspended fibers, then drain any that completed. The tick also
        // polls the drains of the tasks ended tasks did not await, so it runs
        // while any is pending, fibers or not.
        let had_fibers = !in_flight.is_empty();
        if had_fibers || sapi::deferred_drains_pending() {
            // Propagate cancellation: a promise whose awaiter has given up
            // (await timeout) flips its cancel flag. Ask the scheduler to
            // unwind the still-suspended fiber rather than run it to
            // completion with no one waiting for the result.
            for (&fiber_id, entry) in in_flight.iter() {
                // Acquire pairs with the awaiter's Release store of the flag.
                if entry.cancelled.cancelled.load(Ordering::Acquire) {
                    unsafe { ffi::oxphp_bridge_async_cancel(fiber_id) };
                }
            }

            // A tick that resumed someone is work done, not an empty turn:
            // without it the driver would follow a cross-thread wakeup with a
            // wait that has nothing left to wait for. `> 0` and not `!= 0`
            // because -1 is the no-scheduler-registered sentinel.
            if unsafe { ffi::oxphp_bridge_async_tick() } > 0 {
                progressed = true;
            }
            if drain_completed(&mut in_flight, &mut held, &metrics, &mut tasks_executed) {
                progressed = true;
            }
        }
        if deliver_held(&mut held) {
            progressed = true;
        }

        // The worker just went idle: a background task may have left output in
        // the shared PHP output buffer (and the Rust RESPONSE buffer). No fiber
        // is running now, so it is safe to discard it and reclaim the memory.
        if had_fibers && in_flight.is_empty() {
            let discarded = unsafe { ffi::oxphp_bridge_async_drain_output() }
                + crate::php::sapi::clear_response_output() as u64;
            if discarded > 0 {
                if let Some(ref m) = metrics {
                    m.async_output_discarded(discarded);
                }
                if !warned_output {
                    warned_output = true;
                    tracing::warn!(
                        worker = id,
                        bytes = discarded,
                        "async task wrote output that has no client; discarded \
                         (remove echo/print from async task bodies)"
                    );
                }
            }
        }

        // When fibers are suspended but nothing was ready and no new task
        // arrived, back off to avoid a busy spin (timers are ms-grained).
        //
        // A fiber parked on a socket is different from one parked on a timer:
        // its wake-up time is chosen by the peer, so a blind sleep adds up to a
        // full interval of latency to every round trip. When the extension
        // reports parked descriptors it spends the same interval waiting on
        // them and returns non-zero, and this wait is skipped — the wait
        // already happened, and it ended the moment the peer replied.
        if !progressed && (!in_flight.is_empty() || sapi::deferred_drains_pending() || stop_taking)
        {
            let wait = if shutting_down {
                BACKOFF_SHUTDOWN
            } else {
                // Never past a deadline this thread itself set. Two places hold
                // them: the timer registry, which is this thread's and answers
                // for `oxphp_sleep()`, and the fibers themselves, which carry a
                // per-call await timeout or a hooked socket's read/write
                // deadline. Both are read here so the wait ends when the
                // earliest of them does. Kept at the floor at minimum — a zero
                // wait would spin, and the extension rejects a zero budget.
                let mut wait = backoff;
                if let Some(deadline) = crate::php::fiber::next_timer_deadline() {
                    wait = wait.min(deadline.saturating_duration_since(std::time::Instant::now()));
                }
                let sched_ns = unsafe { ffi::oxphp_bridge_async_next_deadline_ns() };
                if sched_ns > 0 {
                    wait = wait.min(std::time::Duration::from_nanos(sched_ns));
                }
                wait.max(BACKOFF_MIN)
            };
            let waited_on_descriptors =
                unsafe { ffi::oxphp_bridge_async_io_backoff(wait.as_nanos() as u64) } != 0;
            if !waited_on_descriptors {
                if shutting_down || stop_taking {
                    // No new work is accepted now, so there is nothing to wait
                    // on the queue for.
                    std::thread::sleep(wait);
                } else {
                    // Wait on the queue rather than sleeping blind: a worker
                    // whose fibers are all parked is still a worker a new task
                    // can be handed to, and with the ceiling above, a sleep
                    // would leave that task queued for the rest of the interval.
                    match rx.recv_timeout(wait) {
                        Ok(t) => carried = Some(t),
                        Err(crossbeam_channel::RecvTimeoutError::Timeout) => {}
                        // Every sender is gone, so recv_timeout returns at once
                        // and would turn this wait into the spin it exists to
                        // prevent — the in-flight fibers still need driving.
                        Err(crossbeam_channel::RecvTimeoutError::Disconnected) => {
                            std::thread::sleep(wait)
                        }
                    }
                }
            }
            backoff = (backoff * 2).min(BACKOFF_MAX);
        } else {
            backoff = BACKOFF_MIN;
        }
    }

    // 4. Shutdown
    // A result the drain gave up holding can pin `Shared\*` values, whose
    // release may run PHP code: it goes while the request is still open. Its
    // sender waits for the close, as in-flight ones do: the result was held for
    // a task running the awaiting request's code, and only the close stops that
    // task — unwinding it here, or waiting until it answers or the pool stops.
    let held: Vec<InFlight> = held
        .into_values()
        .map(|(entry, result)| {
            drop(result);
            entry
        })
        .collect();
    if replace {
        // Before the close, which counts this thread out: the count must not
        // reach zero for a pool that keeps running.
        sapi::async_pool_thread_replacing();
    }
    unsafe { crate::php::thread::close_request() };
    drop(held);
    drop(request_open);

    tracing::info!(
        worker = %thread_name,
        tasks_executed,
        "Async worker thread exiting"
    );
    if replace {
        PoolThreadEnd::Retired
    } else {
        PoolThreadEnd::Exited
    }
}

/// Drain every task fiber that has completed: serialize its result, send it to
/// the awaiting thread, and release the fiber. Returns true if at least one
/// fiber was drained.
///
/// The release cancels the tasks the task dispatched and did not await. While
/// one of them still runs code from request memory, the result goes to `held`
/// instead (see `sapi::orphans_hold_result`): the request that keeps that code
/// alive would end once it had the result.
#[cfg(feature = "php")]
fn drain_completed(
    in_flight: &mut std::collections::HashMap<i64, InFlight>,
    held: &mut std::collections::HashMap<i64, (InFlight, crate::async_types::AsyncResult)>,
    metrics: &Option<Arc<Metrics>>,
    tasks_executed: &mut u64,
) -> bool {
    use crate::async_types::AsyncResult;
    use crate::bridge::ffi;
    use std::ffi::c_void;
    use std::os::raw::c_char;

    let mut drained = false;
    loop {
        let mut retval_ptr: *mut c_void = std::ptr::null_mut();
        let mut exc_class: *const c_char = std::ptr::null();
        let mut exc_message: *const c_char = std::ptr::null();
        let fiber_id = unsafe {
            ffi::oxphp_bridge_async_poll_completed(
                &mut retval_ptr,
                &mut exc_class,
                &mut exc_message,
            )
        };
        if fiber_id < 0 {
            break;
        }

        let result = if !exc_class.is_null() {
            // Task threw — copy the (fiber-owned) exception strings; the
            // extension frees them on release.
            let class_str = unsafe { cstr_ptr_to_string(exc_class) };
            let message_str = unsafe { cstr_ptr_to_string(exc_message) };
            AsyncResult {
                success: false,
                serialized_value: std::ptr::null_mut(),
                serialized_value_len: 0,
                exception_class: class_str,
                exception_message: message_str,
                keepalive: None,
            }
        } else {
            // Success — portable-serialize the return value (a *zval into the
            // fiber's storage) for safe cross-thread transfer. Pin any nested
            // `Shared\*` entries the value references BEFORE release: the
            // serialized bytes carry only tag-7 ids and the retval zval is the
            // entries' last strong ref, so the resolve must run while release
            // has not yet dtor'd it. The keepalive rides the result and drops
            // only after the awaiting fiber deserializes it.
            let mut ser_buf: *mut u8 = std::ptr::null_mut();
            let mut ser_len: usize = 0;
            let ser_rc = unsafe {
                ffi::oxphp_portable_serialize(
                    retval_ptr as *const c_void,
                    1,
                    &mut ser_buf,
                    &mut ser_len,
                )
            };
            let keepalive: Option<Box<dyn std::any::Any + Send>> =
                if ser_rc == 0 && !ser_buf.is_null() {
                    let bytes = unsafe { std::slice::from_raw_parts(ser_buf, ser_len) };
                    crate::plugin::php_thread::installed().value_leaving_thread(bytes)
                } else {
                    None
                };
            if ser_rc != 0 || ser_buf.is_null() {
                AsyncResult {
                    success: true,
                    serialized_value: std::ptr::null_mut(),
                    serialized_value_len: 0,
                    exception_class: None,
                    exception_message: None,
                    keepalive: None,
                }
            } else {
                AsyncResult {
                    success: true,
                    serialized_value: ser_buf,
                    serialized_value_len: ser_len,
                    exception_class: None,
                    exception_message: None,
                    keepalive,
                }
            }
        };

        // Release the fiber AFTER serialising (release dtors task_retval and
        // the closure and recycles the fiber).
        unsafe { ffi::oxphp_bridge_async_release(fiber_id) };

        if let Some(ref m) = metrics {
            if result.success {
                m.async_task_completed();
            } else {
                m.async_task_failed();
            }
        }
        if let Some(entry) = in_flight.remove(&fiber_id) {
            if crate::php::sapi::orphans_hold_result(fiber_id as u64) {
                held.insert(fiber_id, (entry, result));
            } else {
                let _ = entry.result_tx.send(result);
                // Task is done — return the in-flight permit it held since dispatch.
                crate::php::sapi::async_inflight_release();
            }
        }
        *tasks_executed += 1;
        drained = true;
    }
    drained
}

/// Send each held result whose task no longer has a task left running that
/// holds it, and return the in-flight permit the task held since dispatch.
/// Returns true if at least one was sent.
#[cfg(feature = "php")]
fn deliver_held(
    held: &mut std::collections::HashMap<i64, (InFlight, crate::async_types::AsyncResult)>,
) -> bool {
    let ready: Vec<i64> = held
        .keys()
        .copied()
        .filter(|&fiber_id| !crate::php::sapi::orphans_hold_result(fiber_id as u64))
        .collect();
    for fiber_id in &ready {
        if let Some((entry, result)) = held.remove(fiber_id) {
            let _ = entry.result_tx.send(result);
            crate::php::sapi::async_inflight_release();
        }
    }
    !ready.is_empty()
}

/// Copy a NUL-terminated C string (owned by the extension) into an owned
/// String without freeing it — the extension frees it on fiber release.
///
/// # Safety
/// `ptr` must be null or a valid NUL-terminated C string.
#[cfg(feature = "php")]
unsafe fn cstr_ptr_to_string(ptr: *const std::os::raw::c_char) -> Option<String> {
    if ptr.is_null() {
        return None;
    }
    Some(std::ffi::CStr::from_ptr(ptr).to_string_lossy().into_owned())
}

/// Free the system-malloc'd op_array copy owned by an AsyncTask.
#[cfg(feature = "php")]
fn free_op_array_buf(task: &AsyncTask) {
    if !task.op_array_buf.is_null() {
        unsafe { libc::free(task.op_array_buf as *mut std::ffi::c_void) };
    }
}

/// Free the portable-serialized buffers owned by an AsyncTask.
#[cfg(feature = "php")]
fn free_task_args(task: &AsyncTask) {
    if !task.serialized_args.is_null() {
        unsafe { crate::bridge::ffi::oxphp_portable_free(task.serialized_args) };
    }
    if !task.serialized_static_vars.is_null() {
        unsafe { crate::bridge::ffi::oxphp_portable_free(task.serialized_static_vars) };
    }
}

/// Free deserialized (local) argument zvals that live on the current thread's heap.
#[cfg(feature = "php")]
fn free_local_args(args: *mut std::ffi::c_void, argc: u32, zval_size: usize) {
    if !args.is_null() && argc > 0 {
        for i in 0..argc {
            let p =
                unsafe { (args as *mut u8).add(i as usize * zval_size) as *mut std::ffi::c_void };
            unsafe { crate::bridge::ffi::oxphp_deep_free_zval(p) };
        }
        let layout = std::alloc::Layout::from_size_align(zval_size * argc as usize, 8)
            .expect("invalid layout");
        unsafe { std::alloc::dealloc(args as *mut u8, layout) };
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_pool_disabled_when_zero_workers() {
        let pool = AsyncWorkerPool::new(0, 0, None);
        assert!(pool.is_none());
    }

    #[test]
    fn test_pool_created_with_workers() {
        let pool = AsyncWorkerPool::new(2, 128, None);
        assert!(pool.is_some());
        let pool = pool.unwrap();
        assert_eq!(pool.worker_count(), 2);
    }

    #[test]
    fn test_pool_task_sender_cloneable() {
        let pool = AsyncWorkerPool::new(1, 64, None).unwrap();
        let tx1 = pool.task_sender();
        let tx2 = pool.task_sender();
        drop(tx1);
        drop(tx2);
    }

    #[test]
    fn test_pool_default_capacity() {
        let pool = AsyncWorkerPool::new(2, 0, None);
        assert!(pool.is_some());
    }

    use std::time::Duration;

    /// Run `start_replacement` from `delay`, failing the first `failures`
    /// spawns. Returns what it answered, the wait each spawn was handed, and
    /// the time it slept.
    fn replace(
        delay: Duration,
        failures: usize,
        shutdown: &AtomicBool,
        mut on_sleep: impl FnMut(&AtomicBool),
    ) -> (bool, Vec<Duration>, Duration) {
        let mut handed = Vec::new();
        let mut slept = Duration::ZERO;
        let started = start_replacement(
            0,
            delay,
            shutdown,
            |d| {
                slept += d;
                on_sleep(shutdown);
            },
            |retry| {
                handed.push(retry);
                // A wait that does not grow from zero never sleeps, and so
                // never reaches a shutdown a test sets from its sleep.
                assert!(handed.len() < 100, "tried again without end");
                if handed.len() > failures {
                    Ok(())
                } else {
                    Err(std::io::Error::from(std::io::ErrorKind::WouldBlock))
                }
            },
        );
        (started, handed, slept)
    }

    #[test]
    fn replacement_is_tried_again_after_a_longer_wait_until_it_starts() {
        let shutdown = AtomicBool::new(false);
        let (started, handed, slept) = replace(Duration::ZERO, 3, &shutdown, |_| {});
        assert!(started);
        let ms = |n| Duration::from_millis(n);
        assert_eq!(handed, [ms(100), ms(200), ms(400), ms(800)]);
        // No wait before the first try, then the wait each failed one handed on.
        assert_eq!(slept, ms(100 + 200 + 400));
    }

    #[test]
    fn replacement_whose_request_failed_waits_what_it_was_handed() {
        let shutdown = AtomicBool::new(false);
        let (started, handed, slept) = replace(Duration::from_millis(400), 0, &shutdown, |_| {});
        assert!(started);
        assert_eq!(handed, [Duration::from_millis(800)]);
        assert_eq!(slept, Duration::from_millis(400));
    }

    #[test]
    fn replacement_wait_stops_growing_at_the_ceiling() {
        let shutdown = AtomicBool::new(false);
        let (started, handed, _) = replace(Duration::from_secs(4), 2, &shutdown, |_| {});
        assert!(started);
        assert_eq!(handed, [RETRY_MAX; 3]);
    }

    #[test]
    fn replacement_is_given_up_once_the_pool_shuts_down() {
        let shutdown = AtomicBool::new(false);
        let mut sleeps = 0;
        let (started, handed, slept) = replace(Duration::ZERO, usize::MAX, &shutdown, |flag| {
            sleeps += 1;
            if sleeps == 3 {
                flag.store(true, Ordering::Relaxed);
            }
        });
        assert!(!started);
        // The second wait, 200 ms long, is cut short after its first quantum.
        assert_eq!(handed.len(), 2);
        assert_eq!(slept, Duration::from_millis(100) + RETRY_POLL);
    }

    #[test]
    fn replacement_is_not_started_for_a_pool_already_shut_down() {
        let shutdown = AtomicBool::new(true);
        let (started, handed, slept) = replace(Duration::ZERO, 0, &shutdown, |_| {});
        assert!(!started);
        assert!(handed.is_empty());
        assert_eq!(slept, Duration::ZERO);
    }
}
