//! Traditional per-request PHP worker: each request does full
//! `php_request_startup` / `php_request_shutdown`. Single `execute_request`
//! per channel message, driven by `worker_thread`.

use std::ffi::CString;
use std::os::fd::IntoRawFd;
use std::os::unix::ffi::OsStringExt;
use std::path::Path;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::Instant;

use crate::executor::handoff::RecvTimeoutError;
use bytes::Bytes;

use crate::executor::idle_clock::LastActive;
use crate::path_guard::ScriptOpenError;
use crate::php::sapi::Pickup;
use crate::php::{bindings, sapi};
use crate::plugin::RequestScope;
use crate::types::{ScriptRequest, ScriptResponse};

use super::pool::{SpawnArgs, WorkerExit, WorkerRequest};

thread_local! {
    /// Whether &EG(vm_interrupt) has been captured for this traditional
    /// worker thread and published into WORKERS[id].interrupt_flag_ptr.
    static VM_INTERRUPT_CAPTURED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

/// Controls whether the worker loop uses blocking `recv()` or `recv_timeout()`.
/// Static mode workers sleep via futex with zero CPU cost; dynamic mode workers
/// must wake periodically to check their per-worker shutdown flag.
#[derive(Clone, Copy)]
pub(super) enum WorkerLoopMode {
    /// Blocking recv — exits only when the channel closes.
    Static,
    /// Timeout-based recv — checks `shutdown` flag between timeouts.
    Dynamic,
}

pub(super) fn spawn_worker(
    args: SpawnArgs,
    loop_mode: WorkerLoopMode,
    metrics: Arc<crate::metrics::Metrics>,
) -> std::thread::JoinHandle<WorkerExit> {
    let SpawnArgs {
        id,
        rx,
        shutdown,
        last_active,
        exit,
    } = args;
    std::thread::Builder::new()
        .name(format!("php-worker-{id}"))
        .spawn(move || {
            let _release = super::pool::ReleaseWorkerThread(id, exit);
            worker_thread(id, rx, shutdown, last_active, loop_mode, metrics)
        })
        .expect("failed to spawn PHP worker thread")
}

/// Count a request the pool took up whose client was gone before its response
/// was handed back.
///
/// Counted whether or not PHP ran. A request whose client left while it sat in
/// the queue is answered at the pickup without starting anything, so it is
/// nearly free — but what this feeds is not an account of what the pool spent.
/// It is the one question the admission budget is tuned against: is the
/// waiting in front of the pool outliving the clients doing it? A client that
/// left while queued is the most direct answer there is, and leaving it out
/// costs the pool half its useful throughput. For a request that did run, the
/// reason is read once its handler has returned: until then it is not final,
/// since a client can leave at any point while its script runs and the guard
/// on the dispatch side writes the reason when it does.
///
/// Not called for a request whose response left before its handler finished —
/// a stream whose headers were sent, or an early answer through
/// `oxphp_finish_request()`. The connection already has that response, and a
/// client closing afterwards is done with it rather than tired of waiting for
/// it: an SSE client ending its session is the everyday case. The reason alone
/// cannot tell the two apart, because a stream's own flush writes `ClientAbort`
/// when it finds the connection gone, so the exclusion is where this is called
/// from. The cost is a client that left before such a handler handed its
/// response over, which goes uncounted.
///
/// Only `ClientAbort` counts. The other cancel reasons are the server's own
/// decisions — a request timeout, a drain, a supervisor cutting a stuck
/// worker loose — and a wait shortened in answer to those would be shortening
/// itself in answer to itself.
fn note_if_abandoned(script: &ScriptRequest) {
    if script.cancel_state.get() == crate::bridge::cancel::CancelReason::ClientAbort {
        crate::metrics::abandoned_work();
    }
}

/// Answer a request whose budget ran out while it sat in the queue, without
/// starting it. The permit goes back with the rest of `wr`.
///
/// The wait for a queue slot and the wait inside the queue share one deadline,
/// so this is the second half of the request's wait budget — and on a slow
/// pool the larger half. Refusing costs nothing; executing costs a worker on a
/// request already answered later than the operator asked for, ahead of
/// arrivals that can still make their deadline.
fn refuse_expired(wr: WorkerRequest, metrics: &crate::metrics::Metrics) {
    // Only ever reached by a worker that won the request's claim in
    // `take_from_queue`, so the response channel and the refusal count are
    // this worker's alone — the waiting side, having lost, is waiting on the
    // very message sent below.
    metrics.request_admission_refused(crate::executor::admission::ShedReason::WaitTimeout);
    let _ = wr
        .response_tx
        .send(crate::types::ScriptResponse::overloaded(
            crate::executor::admission::ShedReason::WaitTimeout,
        ));
}

/// Answer a request whose client left while it waited, without running it.
///
/// No refusal is counted, by contrast with `refuse_expired`: there is nobody
/// left to receive one. `expired` says whether the queue budget had also run
/// out, which is the only thing separating the two answers — see
/// `Pickup::Cancelled`.
fn answer_departed_client(wr: WorkerRequest, expired: bool) {
    // Nothing runs, so `execute_request` never counts this one, and it is the
    // shape the wait budget is tuned against: a client that left while its
    // request sat in the queue is the most direct evidence there is that the
    // waiting in front of the pool is outliving the clients doing it. Skipping
    // the handler makes the request cheap; it does not make the wait any less
    // spent.
    note_if_abandoned(&wr.script);
    let answer = if expired {
        crate::types::ScriptResponse::client_closed_unpicked()
    } else {
        crate::types::ScriptResponse::client_closed()
    };
    let _ = wr.response_tx.send(answer);
}

/// The answer for a script that could not be opened for execution.
///
/// A file outside the document root and the allowed symlink targets is
/// answered as the router answers a path it refuses. One that has gone since
/// routing is a 404 as well. PHP opening it by name would have reported a
/// warning and a fatal error, and an unreadable one gets the plain 500 below,
/// not those; with OPcache holding the script and `validate_timestamps` off, PHP
/// would not have opened it at all and run the cached copy.
fn refuse_script(path: &Path, error: ScriptOpenError) -> ScriptResponse {
    let not_found = || ScriptResponse {
        status: 404,
        headers: http::HeaderMap::from_iter([(
            http::header::CONTENT_TYPE,
            http::HeaderValue::from_static("text/plain; charset=utf-8"),
        )]),
        body: Bytes::from_static(b"404 Not Found"),
        ..Default::default()
    };
    match error {
        ScriptOpenError::Escapes => {
            tracing::warn!(
                path = %path.display(),
                "Blocked request: opened script escapes document root"
            );
            not_found()
        }
        ScriptOpenError::Io(e) if e.kind() == std::io::ErrorKind::NotFound => not_found(),
        ScriptOpenError::Io(e) => {
            tracing::warn!(path = %path.display(), error = %e, "Cannot open script");
            ScriptResponse {
                status: 500,
                body: Bytes::from_static(b"Internal Server Error"),
                ..Default::default()
            }
        }
    }
}

/// Serve requests until the thread has to stop. `Recycled` when the thread
/// retires itself after a request (see [`retire_after_request`]); `Ended` for
/// every other way out, which the pool's scan counts as a death only for a
/// panic: a retired worker it counts as retired, and a shutdown it never scans.
fn worker_thread(
    worker_id: usize,
    request_rx: crate::executor::handoff::Receiver<WorkerRequest>,
    shutdown: Arc<AtomicBool>,
    last_active: Arc<LastActive>,
    loop_mode: WorkerLoopMode,
    metrics: Arc<crate::metrics::Metrics>,
) -> WorkerExit {
    let thread_name = std::thread::current()
        .name()
        .unwrap_or("php-worker")
        .to_string();

    // Attach this worker thread to PHP (TSRM, bridge context, worker ID);
    // plugins see it run until `_php_thread` drops.
    let _php_thread = unsafe { crate::php::thread::PhpThread::enter(worker_id) };
    unsafe {
        // Stash spawn time in bridge ctx for Worker::startTime().
        let spawn_secs = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_secs_f64();
        bindings::oxphp_bridge_set_worker_start_time(spawn_secs);
    }

    tracing::info!(worker = %thread_name, "PHP worker thread started");
    crate::php::worker_registry::mark_serving(worker_id);

    let mut exit = WorkerExit::Ended;
    match loop_mode {
        WorkerLoopMode::Static => {
            // Blocking recv — zero CPU while idle, exits when channel closes.
            while let Ok(wr) = request_rx.recv() {
                match wr.take_from_queue() {
                    Pickup::Run => {}
                    Pickup::Expired => {
                        refuse_expired(wr, &metrics);
                        continue;
                    }
                    // Answered, and not counted: the refusal is owed to a
                    // client who is not there to read it. See
                    // `Pickup::Cancelled` for what `expired` decides.
                    Pickup::Cancelled { expired } => {
                        answer_departed_client(wr, expired);
                        continue;
                    }
                    // Already answered by the waiting side; dropping it here
                    // is what finally frees its queue slot.
                    Pickup::Abandoned => continue,
                }
                // The request has left the queue; release its slot now rather
                // than at the end of the iteration, so the queue depth the
                // admission gate enforces stays "requests waiting" and not
                // "requests waiting plus one per busy worker".
                drop(wr.permit);
                let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                    execute_request(&wr.script, wr.response_tx)
                }));
                let startup_failed = matches!(result, Ok(Err(_)));
                match result {
                    Ok(Ok(Some(response)) | Err(response)) => {
                        // Response not sent early — recover the sender from TLS.
                        if let Some((_start, tx)) = sapi::take_early_tx() {
                            let _ = tx.send(response);
                        }
                    }
                    Ok(Ok(None)) => {
                        // Early send already happened via oxphp_finish_request().
                    }
                    Err(_) => {
                        tracing::error!(worker = %thread_name, "Worker panicked, exiting for respawn");
                        // Try to recover the sender from TLS for 500 response.
                        if let Some((_start, tx)) = sapi::take_early_tx() {
                            let _ = tx.send(ScriptResponse {
                                status: 500,
                                body: Bytes::from_static(b"Internal Server Error"),
                                ..Default::default()
                            });
                        }
                        // If tx was already consumed by early send, response was already sent.
                        break;
                    }
                }
                if retire_after_request(&thread_name, startup_failed) {
                    exit = WorkerExit::Recycled;
                    break;
                }
            }
        }
        WorkerLoopMode::Dynamic => {
            // Timeout-based recv — wakes on WORKER_RETIRE_POLL to check the
            // shutdown flag. Stores last_active timestamp for the scale
            // manager's idle detection.
            loop {
                if shutdown.load(Ordering::Relaxed) {
                    break;
                }
                match request_rx.recv_timeout(super::WORKER_RETIRE_POLL) {
                    Ok(wr) => {
                        last_active.touch();
                        match wr.take_from_queue() {
                            Pickup::Run => {}
                            Pickup::Expired => {
                                refuse_expired(wr, &metrics);
                                continue;
                            }
                            // See the static-mode branch.
                            Pickup::Cancelled { expired } => {
                                answer_departed_client(wr, expired);
                                continue;
                            }
                            Pickup::Abandoned => continue,
                        }
                        // Slot freed at pickup — see the static-mode branch.
                        drop(wr.permit);
                        let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                            execute_request(&wr.script, wr.response_tx)
                        }));
                        let startup_failed = matches!(result, Ok(Err(_)));
                        match result {
                            Ok(Ok(Some(response)) | Err(response)) => {
                                if let Some((_start, tx)) = sapi::take_early_tx() {
                                    let _ = tx.send(response);
                                }
                            }
                            Ok(Ok(None)) => {
                                // Early send already happened.
                            }
                            Err(_) => {
                                tracing::error!(worker = %thread_name, "Worker panicked, exiting for respawn");
                                if let Some((_start, tx)) = sapi::take_early_tx() {
                                    let _ = tx.send(ScriptResponse {
                                        status: 500,
                                        body: Bytes::from_static(b"Internal Server Error"),
                                        ..Default::default()
                                    });
                                }
                                break;
                            }
                        }
                        if retire_after_request(&thread_name, startup_failed) {
                            exit = WorkerExit::Recycled;
                            break;
                        }
                    }
                    Err(RecvTimeoutError::Timeout) => continue,
                    Err(RecvTimeoutError::Disconnected) => break,
                }
            }
        }
    }

    // The thread takes no request from here to its end, and has not raised
    // its exit yet: a scale-down that picked it now would count its own exit,
    // a panic's included, as a retirement.
    crate::php::worker_registry::stop_serving(worker_id);
    tracing::info!(worker = %thread_name, "PHP worker thread stopped");
    exit
}

/// Whether the request just served left this thread unfit for another: its PHP
/// request startup failed, which leaves what the startup had set up with no
/// request shutdown to undo it; or a fatal error, or an `exit()` in code it
/// ran, cut an extension's request shutdown short, and that extension's state
/// on this thread may still point into the request's freed memory. The thread
/// then leaves its loop with the response already sent, and the pool starts a
/// replacement.
fn retire_after_request(thread_name: &str, startup_failed: bool) -> bool {
    if startup_failed {
        tracing::warn!(
            worker = %thread_name,
            "PHP worker thread retired: its PHP request startup failed"
        );
        return true;
    }
    let Some(module) = crate::php::thread::take_interrupted_request_shutdown() else {
        return false;
    };
    tracing::warn!(
        worker = %thread_name,
        module = %module,
        "PHP worker thread retired: an extension's request shutdown was cut short"
    );
    true
}

/// RAII guard that clears SAPI request data on drop (even on panic). Holds
/// the request's cancellation state, which names it in the worker registry.
struct RequestDataGuard<'a>(&'a std::sync::Arc<crate::bridge::cancel::CancellationState>);

impl Drop for RequestDataGuard<'_> {
    fn drop(&mut self) {
        sapi::clear_request_data();
        // Match worker_send_callback semantics: ctx.request_time is 0.0
        // between requests. Each new request restores it via
        // bindings::oxphp_bridge_set_request_time(now) before
        // php_request_startup. Drop runs after php_request_shutdown so
        // RSHUTDOWN handlers still see a real timestamp.
        // SAFETY: dropped on the PHP worker thread that ran the request, whose
        // bridge context these calls read and write.
        unsafe {
            bindings::oxphp_bridge_set_cancel_ptr(std::ptr::null());
            // Clear our request's registry entry so a stale cancel_request()
            // walking the registry can't accidentally match a finished
            // request, and the drain kick's in-flight count stays balanced.
            crate::php::worker_registry::end_request(
                bindings::oxphp_bridge_get_worker_id() as usize,
                Some(self.0),
            );
            bindings::oxphp_bridge_set_request_time(0.0);
        }
    }
}

/// Execute a PHP script. If `oxphp_finish_request()` was called during execution,
/// the response is sent early via the `response_tx` oneshot and `None` is returned.
/// Otherwise, the full `ScriptResponse` is returned for the caller to send. `Err`
/// carries the response to a request whose PHP request startup failed: the
/// thread serves no other, as PHP-FPM and CGI end the process there.
// The `Ok` side carries the same response, so boxing the `Err` would not make
// the result any smaller.
#[allow(clippy::result_large_err)]
fn execute_request(
    request: &ScriptRequest,
    response_tx: tokio::sync::oneshot::Sender<ScriptResponse>,
) -> Result<Option<ScriptResponse>, ScriptResponse> {
    let start = Instant::now();

    // Fast-path: client disconnected after `take_from_queue` read the cancel
    // cell; a request whose client left before that is answered there. Drop
    // guard already wrote the reason; ship 499 and skip PHP.
    if request.cancel_state.get() != crate::bridge::cancel::CancelReason::None {
        note_if_abandoned(request);
        let _ = response_tx.send(crate::types::ScriptResponse::client_closed());
        return Ok(None);
    }

    // Register the request in the worker registry (Weak back-ref for targeted
    // cancel_request(), in-flight count for the drain kick, busy heartbeat)
    // immediately before the cleanup guard exists: end_request runs in the
    // guard's Drop, and any gap between the two is a window where a panic
    // leaks the count. Before the open below, which can wait on a file lease
    // for most of a minute: the worker is busy for that long, not idle.
    // SAFETY: on a PHP worker thread, whose bridge context this reads.
    let worker_id = unsafe { bindings::oxphp_bridge_get_worker_id() } as usize;
    crate::php::worker_registry::begin_request(worker_id, &request.cancel_state);
    let _guard = RequestDataGuard(&request.cancel_state);

    // Open the script and check where the opened file lives before any PHP
    // state exists, so a refusal costs no request startup. PHP is then handed
    // this very file rather than the path: the route was validated when it was
    // first resolved and is cached without expiry, so a link repointed since
    // would be followed by the open PHP does itself.
    let verified =
        match crate::path_guard::open_script_verified(&request.script_path, &request.path_policy) {
            Ok(verified) => verified,
            Err(error) => {
                let _ = response_tx.send(refuse_script(&request.script_path, error));
                return Ok(None);
            }
        };

    // A client that left while the open waited, or a drain that ran out of
    // time meanwhile, is answered here: the kick the cancellation sent landed
    // on no PHP request, and the request startup below clears it.
    let reason = request.cancel_state.get();
    if reason != crate::bridge::cancel::CancelReason::None {
        note_if_abandoned(request);
        let _ = response_tx.send(crate::types::ScriptResponse::cancelled_before_start(reason));
        return Ok(None);
    }

    unsafe {
        // Bump the per-thread counter at request START so that
        // Worker::requestCount() inside the handler observes the current
        // request's index (1-based), independently of routing mode.
        bindings::oxphp_bridge_increment_requests_done();
    }

    sapi::clear_buffers();
    // Bridge ctx is `__thread` and persists across requests on the same PHP
    // worker thread. Without this, stream_mode/headers_sent/finished from a
    // prior streaming request leak into the next, making `oxphp_flush()` skip
    // `send_streaming_headers()` and silently drop the stream channel —
    // observable as the chunked Transfer-Encoding disappearing after the
    // first oxphp_stream_flush call on a worker. Worker-mode does this in
    // `setup_request_tls`; traditional needs the same guarantee.
    unsafe { bindings::oxphp_bridge_reset_request_ctx() };

    // One-shot capture per traditional worker thread: publish
    // EG(vm_interrupt)'s address into WORKERS[id] so cross-thread
    // cancellation can interrupt this thread's PHP execution.
    VM_INTERRUPT_CAPTURED.with(|c| {
        if !c.get() {
            unsafe {
                bindings::oxphp_capture_vm_interrupt();
            }
            if let Some(workers) = crate::php::worker_registry::WORKERS.get() {
                if let Some(slot) = workers.get(worker_id) {
                    let addr = unsafe { bindings::oxphp_bridge_vm_interrupt_addr() };
                    slot.interrupt_flag_ptr
                        .store(addr, std::sync::atomic::Ordering::Release);
                    let tick_ptr = &slot.heartbeat.ticks as *const std::sync::atomic::AtomicU64;
                    unsafe {
                        bindings::oxphp_bridge_set_tick_ptr(tick_ptr);
                    }
                }
            }
            c.set(true);
        }
    });

    // Publish the cancel-state's atomic byte to the bridge so the
    // SAPI's interrupt handler can record CancelReason via
    // oxphp_bridge_set_cancel_reason. Without this, traditional-mode
    // requests never observe the unified bailout — the execution
    // timer falls through to zend_timeout's default "Maximum execution time …"
    // message instead of the centralised handler. Cleared in
    // RequestDataGuard::drop.
    unsafe {
        bindings::oxphp_bridge_set_cancel_ptr(request.cancel_state.as_ptr());
    }

    sapi::set_request_data(request);
    sapi::set_early_tx(start, response_tx);

    // Capture whether profiling is active for this request. Used both to
    // guard the RINIT setup below and to guard the RSHUTDOWN finalize/attach
    // block so we skip 3 FFI calls + an Arc allocation on the hot path.
    #[cfg(any(feature = "plugin-apm", feature = "plugin-profiler"))]
    let profiling_active = request.profiling_mode != crate::profiling::ProfilingMode::Off;

    // Reset profiling context on the PHP worker thread with the mode selected
    // by the trigger (ox_profiler) or the default (ApmOnly when plugin-apm is
    // on, Off otherwise — both set by dispatch_request). This MUST happen on
    // the worker thread (not Tokio) because PROFILING_CONTEXT is thread-local.
    #[cfg(any(feature = "plugin-apm", feature = "plugin-profiler"))]
    if profiling_active {
        crate::profiling::PROFILING_CONTEXT.with(|s| {
            s.borrow_mut().reset(
                request.profiling_mode,
                request.trace_id.clone(),
                request.span_id.clone(),
                crate::trace_context::traceparent_sampled(&request.traceparent),
            );
        });
    }
    // Tell the C-side profiler observer which mode to use for this
    // request. Must happen before php_request_startup() so the
    // observer init callback and the first begin() see the right
    // mode. APM does not use this flag (its hooks have their own
    // state), so the gate is plugin-profiler only.
    //
    // Off first, unconditionally: a request that returned before its
    // finalize below leaves its mode, pause and counters on the thread.
    #[cfg(feature = "plugin-profiler")]
    {
        crate::profiling::set_profiling_mode(crate::profiling::ProfilingMode::Off);
        if profiling_active {
            crate::profiling::set_profiling_mode(request.profiling_mode);
        }
    }
    // Streaming channel is created lazily in send_streaming_headers() — no alloc
    // for the vast majority of non-streaming requests.

    // Set request_time BEFORE php_request_startup() — OPcache reads it during RINIT.
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default();
    unsafe {
        bindings::oxphp_bridge_set_request_time(now.as_secs_f64());
    }

    // Every request on this thread is a PHP request of its own.
    if !unsafe { crate::php::thread::open_request(RequestScope::EachRequest) } {
        return Err(ScriptResponse {
            status: 500,
            body: Bytes::from_static(b"php_request_startup() failed"),
            // A failing RINIT (e.g. an extension) can record a fatal in
            // REQUEST_ERRORS; carry it so the root span still gets the exception
            // event instead of a bare 500.
            errors: sapi::take_request_errors(),
            ..Default::default()
        });
    }
    // Until close_request() below, a panic that unwinds this frame ends
    // the process instead of reaching the catch_unwind in worker_thread.
    let request_open = crate::executor::AbortOnUnwind("with a PHP request open");

    let opened_path =
        CString::new(verified.opened_path.into_os_string().into_vec()).unwrap_or_default();

    // From here the handle owns the descriptor (as a PHP stream);
    // zend_destroy_file_handle() below closes it.
    let raw_fd = verified.file.into_raw_fd();
    let mut file_handle: bindings::zend_file_handle = unsafe { std::mem::zeroed() };
    // SAFETY: `raw_fd` is an open descriptor this thread owns; on success the
    // handle's stream takes it over, on failure it is still ours to close.
    let initialised = unsafe {
        bindings::oxphp_file_handle_init_fd(
            &mut file_handle as *mut _ as *mut std::os::raw::c_void,
            raw_fd,
            opened_path.as_ptr(),
        )
    };
    if initialised != 0 {
        unsafe {
            libc::close(raw_fd);
            crate::php::thread::close_request();
        }
        drop(request_open);
        return Ok(Some(ScriptResponse {
            status: 500,
            body: Bytes::from_static(b"Internal Server Error"),
            ..Default::default()
        }));
    }

    file_handle.primary_script = true;

    let script_ok = unsafe {
        bindings::oxphp_execute_script_safe(&mut file_handle as *mut _ as *mut std::os::raw::c_void)
    };
    if script_ok == 0 {
        tracing::warn!(path = %request.script_path.display(), "PHP script aborted via zend_bailout");
        // Force HTTP 500 for fatal errors — the error callback may have already
        // set this, but if not (e.g. syntax error before callback runs), ensure it.
        sapi::set_fatal_error_status_if_default();
    }

    // Collect the HTTP response code from PHP's SG(sapi_headers) via the C bridge.
    // Must happen before php_request_shutdown() clears PHP state.
    sapi::collect_response_code();

    unsafe {
        bindings::zend_destroy_file_handle(&mut file_handle);
    }

    sapi::script_ended();

    unsafe {
        crate::php::thread::close_request();
    }
    drop(request_open);

    // The script has ended, so its profile is complete whichever way the
    // response goes below.
    #[cfg(any(feature = "plugin-apm", feature = "plugin-profiler"))]
    let profile_tree = sapi::finalize_request_profiling(profiling_active);
    #[cfg(not(any(feature = "plugin-apm", feature = "plugin-profiler")))]
    let profile_tree: Option<std::sync::Arc<crate::profiling::SpanTree>> = None;

    // If the response was already sent early (finish_request or streaming), we're done,
    // once a stream has its last chunk — what the script wrote after its last flush —
    // and its end, complete or cut.
    if sapi::was_early_sent() {
        sapi::finish_stream(sapi::stream_end_at_request_end(
            request.cancel_state.get() as u8,
            sapi::request_failed(),
        ));
        sapi::send_late_profile_tree(profile_tree);
        sapi::clear_buffers();
        return Ok(None);
    }
    // Past the early return on purpose: a client closing a response it
    // already has is not one that gave up waiting — see `note_if_abandoned`.
    note_if_abandoned(request);

    // Single batched TLS lookup for all response data.
    let (body, headers, status, spool, route) = sapi::take_response();

    Ok(Some(ScriptResponse {
        status,
        headers,
        body,
        spool,
        execution_time_us: start.elapsed().as_micros() as u64,
        stream_rx: None,
        errors: sapi::take_request_errors(),
        profile_tree,
        late_profile_tree: None,
        cancel_reason: request.cancel_state.get() as u8,
        refused: false,
        shed_reason: None,
        route,
    }))
}
