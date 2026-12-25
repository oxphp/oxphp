//! Long-lived PHP worker: single `php_request_startup` for the lifetime of
//! the thread, PHP-land `oxphp_worker()` loops on bridge worker callbacks.

use std::ffi::CString;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::SystemTime;

use bytes::Bytes;

use crate::executor::idle_clock::LastActive;
use crate::metrics::{WorkerMetrics, WorkerStats};
use crate::php::{bindings, sapi};
use crate::plugin::RequestScope;
use crate::types::ScriptResponse;

use super::pool::{SpawnArgs, WorkerExit, WorkerRequest};
use super::traditional::WorkerLoopMode;

/// Configuration for worker mode threads.
/// Wrapped in Arc to avoid PathBuf heap clones on every worker spawn/respawn.
pub(super) struct WorkerModeConfig {
    pub entry_file: std::path::PathBuf,
    pub document_root: std::path::PathBuf,
    pub max_memory_mib: u64,
}

/// The metric handles a worker-mode thread publishes into: its own slot, the
/// pool-wide recycle counters, and the server-wide series a refusal decided on
/// this thread has to land in.
pub(super) struct WorkerModeMetrics {
    pub stats: Arc<WorkerStats>,
    pub worker: Arc<WorkerMetrics>,
    pub server: Arc<crate::metrics::Metrics>,
}

pub(super) fn spawn_worker_mode(
    args: SpawnArgs,
    loop_mode: WorkerLoopMode,
    config: Arc<WorkerModeConfig>,
    metrics: WorkerModeMetrics,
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
            worker_mode_thread(id, rx, shutdown, last_active, loop_mode, config, metrics)
        })
        .expect("failed to spawn PHP worker mode thread")
}

/// Worker mode thread: runs a single PHP request context for the lifetime of the thread.
/// The worker file calls `oxphp_worker()` which loops internally, receiving requests
/// from the request queue and calling the PHP handler for each one.
fn worker_mode_thread(
    worker_id: usize,
    request_rx: crate::executor::handoff::Receiver<WorkerRequest>,
    shutdown: Arc<AtomicBool>,
    last_active: Arc<LastActive>,
    loop_mode: WorkerLoopMode,
    config: Arc<WorkerModeConfig>,
    metrics: WorkerModeMetrics,
) -> WorkerExit {
    let WorkerModeMetrics {
        stats,
        worker: worker_metrics,
        server: server_metrics,
    } = metrics;
    let thread_name = std::thread::current()
        .name()
        .unwrap_or("php-worker")
        .to_string();

    // 1. Attach this thread to PHP (TSRM, bridge context, worker ID); plugins
    //    see it run until `_php_thread` drops. Its waker first: plugins take
    //    it as the thread starts.
    let wake_rx = crate::plugin::php_thread::install_waker();
    let _opcache_restart_waker =
        crate::plugin::PhpThreadWaker::current().map(crate::php::opcache_restart::register_waker);
    let _php_thread = unsafe { crate::php::thread::PhpThread::enter(worker_id) };
    crate::php::worker_registry::begin_boot(worker_id);

    // 2. Set worker mode TLS flags
    unsafe {
        bindings::oxphp_bridge_set_worker_mode(config.max_memory_mib);
    }

    // Stash spawn time in bridge ctx for Worker::startTime().
    let spawn_secs_for_bridge = SystemTime::now()
        .duration_since(SystemTime::UNIX_EPOCH)
        .unwrap_or_default()
        .as_secs_f64();
    unsafe {
        bindings::oxphp_bridge_set_worker_start_time(spawn_secs_for_bridge);
    }

    // 3. Store channel receiver, last_active, and metrics in thread-local
    sapi::set_worker_rx(request_rx);
    sapi::set_worker_wake_rx(wake_rx);
    // Only a dynamic pool retires workers, and only a worker that can be
    // retired pays for looking at the flag — see `sapi::set_worker_shutdown`.
    if matches!(loop_mode, WorkerLoopMode::Dynamic) {
        sapi::set_worker_shutdown(shutdown);
    }
    sapi::set_worker_last_active(last_active);
    sapi::set_worker_stats(Arc::clone(&stats));
    // Hand the worker's serve loop the cell it publishes its request-fiber
    // count into. The slot is owned by `WorkerMetrics`, which outlives every
    // worker thread, so the address stays valid for as long as the loop that
    // writes through it.
    unsafe {
        bindings::oxphp_bridge_set_request_fibers_ptr(
            &stats.fibers_active as *const std::sync::atomic::AtomicU64,
        );
    }
    sapi::set_worker_metrics(Arc::clone(&worker_metrics));
    sapi::set_server_metrics(server_metrics);

    // Mark worker as active with spawn time
    let spawn_ms = SystemTime::now()
        .duration_since(SystemTime::UNIX_EPOCH)
        .unwrap_or_default()
        .as_millis() as u64;
    stats.spawn_time_ms.store(spawn_ms, Ordering::Relaxed);
    // A replacement worker inherits its predecessor's slot. Clear the census
    // before the slot goes visible again, so the bootstrap script — which runs
    // before the serve loop turns for the first time — is not reported as
    // carrying the fibers of the worker that died.
    stats.fibers_active.store(0, Ordering::Relaxed);
    stats.active.store(true, Ordering::Relaxed);

    tracing::info!(worker = %thread_name, file = %config.entry_file.display(), "Worker mode thread started");

    // 4. Single php_request_startup for the entire worker lifetime.
    //    Do NOT call oxphp_bridge_init_ctx() again — it would wipe worker_mode.
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default();

    unsafe {
        bindings::oxphp_bridge_set_request_time(now.as_secs_f64());
        // Set minimal request info for the boot request
        bindings::oxphp_bridge_set_request_info(
            c"GET".as_ptr(),
            std::ptr::null(),
            std::ptr::null(),
            0,
        );
    }

    // Populate $_SERVER with boot-phase values so the worker script
    // can access SCRIPT_FILENAME, DOCUMENT_ROOT, etc. during bootstrap.
    // Without this, frameworks like Symfony abort early on empty $_SERVER.
    // With SUPERGLOBALS_ENABLED=false it gets none of them, as a request does.
    sapi::set_boot_server_vars(&config.entry_file, &config.document_root);

    // The worker's one PHP request lasts as long as the thread.
    if !unsafe { crate::php::thread::open_request(RequestScope::Thread) } {
        tracing::error!(worker = %thread_name, "php_request_startup() failed in worker mode");
        return WorkerExit::Ended;
    }
    let request_open = crate::executor::AbortOnUnwind("with a PHP request open");

    // OPcache RINIT consumed request_time during php_request_startup. The
    // worker boot phase that follows (until oxphp_worker() enters its
    // receive loop) does NOT correspond to any HTTP request, so reset the
    // bridge field to 0.0. Each real request will set it back to now()
    // via setup_request_tls() in src/php/sapi.rs.
    unsafe {
        bindings::oxphp_bridge_set_request_time(0.0);
    }

    // 5. Execute worker file — this enters oxphp_worker() loop.
    //    The loop blocks on recv() inside worker_wait_callback.
    //    Returns when shutdown or limits reached.
    //    Nothing in the closure is expected to panic: a panic inside a
    //    callback PHP makes into Rust aborts at that callback's own boundary.
    //    A panic this does catch has stopped unwinding, so `request_open`
    //    stays inert and the request is shut down below as usual.
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let script_path_str = config.entry_file.to_str().unwrap_or("");
        let script_path = CString::new(script_path_str).unwrap_or_default();

        let mut file_handle: bindings::zend_file_handle = unsafe { std::mem::zeroed() };
        unsafe {
            bindings::zend_stream_init_filename(&mut file_handle, script_path.as_ptr());
        }
        file_handle.primary_script = true;

        let script_ok = unsafe {
            bindings::oxphp_execute_script_safe(
                &mut file_handle as *mut _ as *mut std::os::raw::c_void,
            )
        };
        if script_ok == 0 {
            tracing::warn!(
                worker = %thread_name,
                path = %config.entry_file.display(),
                "Worker script aborted via zend_bailout"
            );
        }

        unsafe {
            bindings::zend_destroy_file_handle(&mut file_handle);
        }
    }));

    // A script that never reached its serve loop is a configuration or a
    // bootstrap that cannot work, which the pool would otherwise only show as
    // workers dying and requests refused for want of one. How it ended is not
    // told apart: an uncaught exception and exit() end the script without a
    // bailout, as a return does, and PHP's own line before this one names an error, if there was one.
    let never_served = !crate::php::worker_registry::serve_loop_entered_here();
    if never_served {
        tracing::error!(
            worker = %thread_name,
            path = %config.entry_file.display(),
            "Worker script ended before it entered its serve loop: it must call oxphp_worker() or Worker::serve() to take requests"
        );
    }

    if result.is_err() {
        tracing::error!(worker = %thread_name, "Worker mode thread panicked");
        // Try to send 500 for any pending request
        if let Some((_start, tx)) = sapi::take_early_tx() {
            let _ = tx.send(ScriptResponse {
                status: 500,
                body: Bytes::from_static(b"Internal Server Error"),
                ..Default::default()
            });
        }
    }

    crate::php::worker_registry::end_worker_script(worker_id);

    // Read exit reason and record recycle metrics
    let exit_reason = unsafe { bindings::oxphp_bridge_get_exit_reason() };
    if exit_reason > 0 {
        // Non-shutdown exit = recycle
        worker_metrics.record_recycle(exit_reason);
    }
    stats.active.store(false, Ordering::Relaxed);

    // 6. Single php_request_shutdown for the entire worker lifetime.
    //    RSHUTDOWN handlers (OPcache et al.) may consult
    //    sapi_get_request_time(); reseat ctx.request_time to a valid
    //    value first since the worker_send_callback / boot-reset paths
    //    leave it at 0.0 between requests.
    let shutdown_secs = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default()
        .as_secs_f64();
    // The shutdown functions and destructors run outside any request, also
    // when the last one ended without an answer.
    sapi::mark_request_answered();
    unsafe {
        bindings::oxphp_bridge_set_request_time(shutdown_secs);
        crate::php::thread::close_request();
    }
    drop(request_open);
    sapi::clear_request_data();

    // The consecutive-error retirement is the one exit an operator has to be
    // told about without going looking: the others are asked for (a shutdown, a
    // scheduled exit, a memory ceiling), while this one says the worker was
    // taken out of service because three requests in a row came apart. It sat on
    // INFO, which the production configurations in the documentation raise past,
    // and that is how a rotating pool came to be observable only as a counter.
    //
    // A recycle names its reason in the words the recycle metric uses for it,
    // and a memory recycle carries the two numbers the serve loop compared, so
    // the line says whether the worker crept past its ceiling or one request
    // took it far beyond.
    match exit_reason {
        3 => tracing::warn!(
            worker = %thread_name,
            exit_reason = exit_reason,
            reason = "error",
            "Worker mode thread retired after consecutive request failures"
        ),
        2 => tracing::info!(
            worker = %thread_name,
            exit_reason = exit_reason,
            reason = "max_memory",
            memory_bytes = unsafe { bindings::oxphp_bridge_get_exit_memory_bytes() },
            max_memory_bytes = unsafe { bindings::oxphp_bridge_get_max_memory_bytes() },
            "Worker mode thread recycled"
        ),
        1 => tracing::info!(
            worker = %thread_name,
            exit_reason = exit_reason,
            reason = "scheduled",
            "Worker mode thread recycled"
        ),
        _ => tracing::info!(
            worker = %thread_name,
            exit_reason = exit_reason,
            "Worker mode thread stopped"
        ),
    }

    worker_exit_for(exit_reason, never_served)
}

/// What the pool is told about a worker-mode thread that left its loop with
/// `exit_reason`. Only the two exits the worker chose are a recycle; the
/// breaker's retirement and anything unplanned are reported there as a worker
/// that died, and one whose script never reached its serve loop as that.
fn worker_exit_for(exit_reason: u8, never_served: bool) -> WorkerExit {
    if never_served {
        WorkerExit::NeverServed
    } else if matches!(exit_reason, 1 | 2) {
        WorkerExit::Recycled
    } else {
        WorkerExit::Ended
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_a_chosen_exit_is_a_recycle() {
        // 1 is a scheduled exit and 2 the memory ceiling: both the worker's own
        // choice. 3 is the consecutive-error breaker. 0 is a thread that ended
        // with no reason set: a shutdown, which the pool's scan never sees, a
        // retirement, which it counts as one, or a fatal that took the serve
        // loop with it, which it counts as a death.
        assert!(matches!(worker_exit_for(1, false), WorkerExit::Recycled));
        assert!(matches!(worker_exit_for(2, false), WorkerExit::Recycled));
        assert!(matches!(worker_exit_for(3, false), WorkerExit::Ended));
        assert!(matches!(worker_exit_for(0, false), WorkerExit::Ended));
    }

    #[test]
    fn a_script_that_never_served_is_told_apart_whatever_its_reason() {
        // Never reaching the loop decides alone. Only the loop writes the
        // reason, so such a script leaves 0, but the answer must not rest on it.
        for reason in 0..=3 {
            assert!(matches!(
                worker_exit_for(reason, true),
                WorkerExit::NeverServed
            ));
        }
    }
}
