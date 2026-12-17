//! Shared worker-pool machinery: slot tracking, channel alias, monitor
//! (static mode) and scale manager (dynamic mode). Spawn decisions are
//! centralized through the `SpawnStrategy` enum so monitor / scale-up /
//! respawn paths never branch on worker-mode configuration.

use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use tokio::sync::Notify;

use crate::config::WorkerMode;
use crate::executor::idle_clock::{now_millis, LastActive};
use crate::metrics::{Metrics, WorkerMetrics};
use crate::php::sapi::WorkerIncomingRequest;

use super::traditional::{spawn_worker, WorkerLoopMode};
use super::worker_mode::{spawn_worker_mode, WorkerModeConfig, WorkerModeMetrics};

/// Alias for the channel message type used in both traditional and worker modes.
pub(super) type WorkerRequest = WorkerIncomingRequest;

/// How a worker thread says it ended, returned from the thread and read by the
/// pool when it finds the thread finished.
///
/// The reason a worker thread left its loop lives in the bridge's
/// thread-local state, which the pool's scan cannot read; the thread's return
/// value carries it to the scan without adding any state the two share.
pub(super) enum WorkerExit {
    /// The worker left its loop on purpose, and logged why: in worker mode it
    /// passed `WORKER_MAX_MEMORY_MIB` or an exit was scheduled, by
    /// `Worker::scheduleExit()` or by the runtime itself; a traditional thread
    /// retired itself after a request. Reported as a recycle, not a death.
    Recycled,
    /// Every other end. The scan never sees an end it asked for — a retired
    /// worker leaves the list before it finishes, and shutdown ends workers
    /// only after the scan has stopped — so this is a worker that died: the
    /// consecutive-error breaker, a panic, a failed startup, a worker script
    /// that returned without serving.
    Ended,
}

/// Per-worker state for the managed worker pool.
pub(super) struct ManagedWorker {
    /// Not read at runtime; kept so debug-printing `workers` shows which ID each slot holds.
    #[allow(dead_code)]
    pub id: usize,
    pub handle: std::thread::JoinHandle<WorkerExit>,
    pub shutdown: Arc<AtomicBool>,
    pub last_active: Arc<LastActive>,
    pub exit: ExitSignal,
}

/// Raised by a worker thread at the end of its body, once its PHP thread has
/// been released, so that the pool replaces a recycled worker at once rather
/// than on its next scan: a pool whose workers recycle together otherwise stays
/// empty until then.
#[derive(Clone)]
pub(super) struct ExitSignal {
    exited: Arc<AtomicBool>,
    wake: Arc<Notify>,
}

impl ExitSignal {
    /// A signal for one worker, waking whoever waits on `wake`.
    pub(super) fn new(wake: &Arc<Notify>) -> Self {
        Self {
            exited: Arc::new(AtomicBool::new(false)),
            wake: Arc::clone(wake),
        }
    }

    fn raise(&self) {
        self.exited.store(true, Ordering::Release);
        // A permit is kept when the pool is not waiting yet, so an exit during
        // its scan is not lost.
        self.wake.notify_one();
    }

    fn is_raised(&self) -> bool {
        self.exited.load(Ordering::Acquire)
    }
}

/// Whether this worker's registry slot has requests in flight.
///
/// A busy worker is not a scale-down candidate. What the pool needs to know is
/// whether the thread will act on the flag it is about to raise, and one with
/// work on it will not: the flag is read only while waiting for the next
/// request, which in worker mode means only once the last fiber is gone.
/// Retiring such a worker changes the pool's accounting long before the thread
/// acts on it — the published count drops, the slot id goes back to the free
/// list for the next spawn, and the join sits on the blocking pool that
/// shutdown waits for — while the thread keeps taking requests off the shared
/// queue.
///
/// The counter is a proxy for that question, not an answer to it. It returns
/// to zero when a handler returns, whereas the serve loop stays in the branch
/// that never reads the flag for as long as a fiber or a deferred promise
/// drain outlives that handler; and the check is not atomic with raising the
/// flag, so a request taken in between leaves a retired worker serving. What
/// it removes is the case that the clock fix would otherwise have made
/// ordinary — a worker plainly in the middle of its work being offered up
/// because its last arrival is older than the threshold.
///
/// An absent registry reads as "not busy", which is how the pool behaved
/// before this check existed.
fn worker_busy(id: usize) -> bool {
    crate::php::worker_registry::WORKERS
        .get()
        .and_then(|workers| workers.get(id))
        .is_some_and(|slot| slot.active_requests.load(Ordering::Relaxed) > 0)
}

/// Last step of every PHP worker thread, taken by [`ReleaseWorkerThread`] once
/// the thread's body has returned or unwound, with no request open on it:
/// unpublish the slot's `EG(vm_interrupt)`
/// address, wait out any cross-thread kick still writing through it, close the
/// thread's persistent resources, then release its TSRM resources with
/// `ts_free_thread()`.
///
/// The persistent resources — pooled database connections, persistent streams —
/// are kept in a list each thread owns, and PHP closes those lists only at
/// process shutdown, for threads still registered with TSRM then.
/// `ts_free_thread()` unregisters the thread and frees its globals but not that
/// list, so without the explicit close every worker recycle or retire would
/// leave its connections open, unreachable, until the process exits.
///
/// Without the release, the next worker spawned in this slot can be handed a
/// recycled thread id (musl reuses `pthread_t`), and TSRM then frees the dead
/// thread's resources from the new thread. Since PHP 8.6 the allocator heap
/// lives in native thread-local storage, so that cleanup runs with no heap
/// and crashes the process.
pub(super) fn release_worker_thread(id: usize) {
    if let Some(slot) = crate::php::worker_registry::WORKERS
        .get()
        .and_then(|w| w.get(id))
    {
        slot.retire_interrupt();
    }
    release_php_thread();
}

/// Runs [`release_worker_thread`] when a worker thread's body ends, whether it
/// returns or a panic unwinds it, so a worker thread that panics outside a
/// request is released instead of leaked, then raises the worker's
/// [`ExitSignal`]. A panic with a request open never
/// gets this far: `AbortOnUnwind` ends the process first. The guard is built
/// before the body's `ts_resource_ex()`, and nothing the body runs ahead of
/// that call can panic, so it never releases a thread without a TSRM entry.
pub(super) struct ReleaseWorkerThread(pub(super) usize, pub(super) ExitSignal);

impl Drop for ReleaseWorkerThread {
    fn drop(&mut self) {
        release_worker_thread(self.0);
        self.1.raise();
    }
}

/// Close the calling thread's persistent resources and release its TSRM
/// resources: the tail of `release_worker_thread`, shared with the async pool's
/// threads. Each caller has already withdrawn every address into this thread's
/// globals that another thread could still write through.
pub(crate) fn release_php_thread() {
    // SAFETY: called on the PHP thread itself, once, after its last PHP
    // request has shut down or failed to start; the timer is deleted and the
    // list destroyed immediately before the TSRM block that holds them is
    // freed, and nothing on this thread touches PHP afterwards.
    unsafe {
        crate::php::bindings::oxphp_bridge_delete_execution_timer();
        crate::php::bindings::oxphp_bridge_destroy_persistent_list();
        crate::php::bindings::ts_free_thread();
    }
}

/// Best-effort wipe of a recycled WORKERS slot: drops the request's
/// Weak<CancellationState> back-ref and nulls the interrupt-flag pointer
/// so a `cancel_request()` for this slot's previous occupant can't write
/// into now-defunct TLS memory before the replacement worker re-publishes
/// its own `EG(vm_interrupt)` address. Normal Drop already does the
/// per-request half of this; the slot-level wipe defends against
/// abnormal worker exit (abort, segfault) where Drop never ran.
fn clear_worker_slot(id: usize) {
    if let Some(workers) = crate::php::worker_registry::WORKERS.get() {
        if let Some(slot) = workers.get(id) {
            if let Ok(mut g) = slot.cancel_state.lock() {
                *g = None;
            }
            slot.interrupt_flag_ptr
                .store(std::ptr::null_mut(), Ordering::Release);
            slot.active_requests.store(0, Ordering::Release);
            slot.heartbeat.request_start_us.store(0, Ordering::Relaxed);
            slot.heartbeat.tid.store(0, Ordering::Relaxed);
        }
    }
}

/// Finished workers taken out of the pool by [`reap_finished`], by how they ended.
#[derive(Debug, PartialEq, Eq)]
pub(super) struct Reaped {
    /// Workers that died — logged as a warning.
    pub dead: usize,
    /// Workers that recycled on purpose — logged as information.
    pub recycled: usize,
}

/// Take every finished worker out of `workers`, return its slot id to
/// `free_ids`, wipe its registry slot, and count it by how it ended. Shared by
/// the static monitor and the dynamic scale manager, so the two read a finished
/// thread the same way.
///
/// A worker counts as finished once it has raised its exit signal, which it
/// does after its last use of PHP and of its slot. The join then waits for the
/// rest of the thread's exit: its return, its thread-local destructors and the
/// thread's own end, none of which waits on the pool or the runtime. A thread
/// that panicked past its own guard joins as an error and counts as dead.
pub(super) fn reap_finished(
    workers: &mut Vec<ManagedWorker>,
    free_ids: &mut VecDeque<usize>,
) -> Reaped {
    let mut reaped = Reaped {
        dead: 0,
        recycled: 0,
    };
    for w in workers.extract_if(.., |w| w.exit.is_raised() || w.handle.is_finished()) {
        free_ids.push_back(w.id);
        clear_worker_slot(w.id);
        match w.handle.join() {
            Ok(WorkerExit::Recycled) => reaped.recycled += 1,
            Ok(WorkerExit::Ended) | Err(_) => reaped.dead += 1,
        }
    }
    reaped
}

/// How many of the `short` missing workers a pass spawns. A pass woken by an
/// exit replaces only the workers that recycled; one that died waits for the
/// tick, or a worker whose bootstrap always fails would be restarted as fast as
/// it can fail.
///
/// Once the drain has begun, one worker is booted, and only into a pool with
/// none left `alive`: a boot then runs the application's bootstrap for a
/// server on its way out, and the workers still up serve what is queued. With
/// none up, what is queued would wait out the drain unserved.
fn to_respawn(
    short: usize,
    recycled: usize,
    woke_on_exit: bool,
    alive: usize,
    draining: bool,
) -> usize {
    let wanted = if woke_on_exit {
        short.min(recycled)
    } else {
        short
    };
    match (draining, alive) {
        (false, _) => wanted,
        (true, 0) => wanted.min(1),
        (true, _) => 0,
    }
}

/// Bundles the parameters every spawn call needs, regardless of model.
pub(super) struct SpawnArgs {
    pub id: usize,
    pub rx: crate::executor::handoff::Receiver<WorkerRequest>,
    pub shutdown: Arc<AtomicBool>,
    pub last_active: Arc<LastActive>,
    pub exit: ExitSignal,
}

/// How to spawn a worker thread. Built once in `SapiExecutor::new()` and
/// shared (`Arc<SpawnStrategy>`) with the monitor / scale manager so the
/// respawn / scale-up paths don't branch on worker-mode configuration
/// at every call site.
pub(super) enum SpawnStrategy {
    Traditional {
        loop_mode: WorkerLoopMode,
        /// Worker threads answer a request whose queue budget ran out before
        /// they reached it, and that refusal has to be counted where every
        /// other one is.
        server_metrics: Arc<Metrics>,
    },
    WorkerMode {
        /// Same meaning as in `Traditional`: whether the thread's wait for the
        /// next request has to come up for air to read its shutdown flag.
        loop_mode: WorkerLoopMode,
        config: Arc<WorkerModeConfig>,
        metrics: Arc<WorkerMetrics>,
        server_metrics: Arc<Metrics>,
    },
}

impl SpawnStrategy {
    pub(super) fn spawn(&self, args: SpawnArgs) -> std::thread::JoinHandle<WorkerExit> {
        match self {
            Self::Traditional {
                loop_mode,
                server_metrics,
            } => spawn_worker(args, *loop_mode, Arc::clone(server_metrics)),
            Self::WorkerMode {
                loop_mode,
                config,
                metrics,
                server_metrics,
            } => {
                let slot = args.id % metrics.slots.len();
                let stats = Arc::clone(&metrics.slots[slot]);
                spawn_worker_mode(
                    args,
                    *loop_mode,
                    config.clone(),
                    WorkerModeMetrics {
                        stats,
                        worker: Arc::clone(metrics),
                        server: Arc::clone(server_metrics),
                    },
                )
            }
        }
    }
}

/// Spawn `count` workers and return the initial `ManagedWorker` vector.
pub(super) fn spawn_initial(
    strategy: &SpawnStrategy,
    request_rx: &crate::executor::handoff::Receiver<WorkerRequest>,
    count: usize,
    worker_exit: &Arc<Notify>,
) -> Vec<ManagedWorker> {
    let mut managed = Vec::with_capacity(count);
    for id in 0..count {
        let shutdown = Arc::new(AtomicBool::new(false));
        let last_active = Arc::new(LastActive::now());
        let exit = ExitSignal::new(worker_exit);
        let handle = strategy.spawn(SpawnArgs {
            id,
            rx: request_rx.clone(),
            shutdown: Arc::clone(&shutdown),
            last_active: Arc::clone(&last_active),
            exit: exit.clone(),
        });
        managed.push(ManagedWorker {
            id,
            handle,
            shutdown,
            last_active,
            exit,
        });
    }
    managed
}

/// Seed the worker-count gauges and spawn counters from the initial pool size.
pub(super) fn seed_metrics(metrics: &Metrics, mode: &WorkerMode, initial_count: usize) {
    metrics.set_workers_current(initial_count);
    for _ in 0..initial_count {
        metrics.worker_spawned();
    }
    match mode {
        WorkerMode::Static(n) => {
            metrics.set_workers_min(*n);
            metrics.set_workers_max(*n);
        }
        WorkerMode::Dynamic { min, max } => {
            metrics.set_workers_min(*min);
            metrics.set_workers_max(*max);
        }
    }
}

/// Health monitor for static mode: detects dead workers and respawns to target count.
#[allow(clippy::too_many_arguments)]
pub(super) async fn run_worker_monitor(
    workers: Arc<Mutex<Vec<ManagedWorker>>>,
    request_rx: crate::executor::handoff::Receiver<WorkerRequest>,
    target: usize,
    global_shutdown: Arc<AtomicBool>,
    draining: Arc<AtomicBool>,
    metrics: Arc<Metrics>,
    strategy: Arc<SpawnStrategy>,
    worker_exit: Arc<Notify>,
) {
    let mut interval = tokio::time::interval(Duration::from_millis(500));
    // IDs 0..target are taken by the initial pool; respawned workers
    // pull from this free-list so the WORKERS / metrics slot tables
    // (sized to `target` on startup) always cover the live worker set.
    let mut free_ids: VecDeque<usize> = VecDeque::new();

    loop {
        let woke_on_exit = tokio::select! {
            _ = interval.tick() => false,
            _ = worker_exit.notified() => true,
        };

        let mut guard = workers.lock().unwrap();
        // Under the lock: a stop sets the flag before it empties the list, and
        // a pass that found the list emptied would boot a worker into it.
        if global_shutdown.load(Ordering::Relaxed) {
            break;
        }
        let Reaped { dead, recycled } = reap_finished(&mut guard, &mut free_ids);

        if dead > 0 {
            tracing::warn!(
                dead,
                remaining = guard.len(),
                target,
                "Dead workers detected, respawning"
            );
        }
        if recycled > 0 {
            tracing::info!(
                recycled,
                remaining = guard.len(),
                target,
                "Recycled workers detected"
            );
        }

        // Compute how many to spawn, then drop the Mutex — pthread_create
        // (~10-50μs per thread) must not run under the lock.
        let to_spawn = to_respawn(
            target.saturating_sub(guard.len()),
            recycled,
            woke_on_exit,
            guard.len(),
            draining.load(Ordering::Relaxed),
        );
        drop(guard);

        let mut new = Vec::with_capacity(to_spawn);
        for _ in 0..to_spawn {
            let shutdown = Arc::new(AtomicBool::new(false));
            let last_active = Arc::new(LastActive::now());
            // Free-list invariant: the initial pool occupies 0..target and
            // every worker that ended gave its id back, so free_ids holds one
            // id for each worker the pool is short of `target`.
            let id = free_ids
                .pop_front()
                .expect("free-id underflow: spawning more workers than have ended");
            let exit = ExitSignal::new(&worker_exit);
            let handle = strategy.spawn(SpawnArgs {
                id,
                rx: request_rx.clone(),
                shutdown: Arc::clone(&shutdown),
                last_active: Arc::clone(&last_active),
                exit: exit.clone(),
            });
            new.push(ManagedWorker {
                id,
                handle,
                shutdown,
                last_active,
                exit,
            });
            metrics.worker_spawned();
        }

        let mut guard = workers.lock().unwrap();
        guard.extend(new);
        metrics.set_workers_current(guard.len());
    }
}

#[allow(clippy::too_many_arguments)]
pub(super) async fn run_scale_manager(
    workers: Arc<Mutex<Vec<ManagedWorker>>>,
    request_rx: crate::executor::handoff::Receiver<WorkerRequest>,
    min: usize,
    max: usize,
    idle_timeout_seconds: u64,
    global_shutdown: Arc<AtomicBool>,
    draining: Arc<AtomicBool>,
    metrics: Arc<Metrics>,
    strategy: Arc<SpawnStrategy>,
    worker_exit: Arc<Notify>,
) {
    let mut interval = tokio::time::interval(Duration::from_millis(500));
    let mut last_scale_up = Instant::now();
    let mut last_scale_down = Instant::now();
    let idle_timeout_ms = idle_timeout_seconds * 1000;
    // Free-list of slot IDs in `0..max`. Initial pool occupied 0..min,
    // so the headroom IDs `min..max` are immediately available for
    // scale-up; respawn / scale-down feed ended workers' IDs to the back.
    // Bounded to max workers ⇒ slot tables (WORKERS / metrics) always
    // index into a real slot.
    let mut free_ids: VecDeque<usize> = (min..max).collect();

    loop {
        // A retired worker wakes this too; the early pass finds nothing to
        // reap, and scaling keeps its own pace.
        let woke_on_exit = tokio::select! {
            _ = interval.tick() => false,
            _ = worker_exit.notified() => true,
        };

        let mut workers_guard = workers.lock().unwrap();
        // Under the lock, as in `run_worker_monitor`.
        if global_shutdown.load(Ordering::Relaxed) {
            break;
        }
        let now = now_millis();

        let Reaped { dead, recycled } = reap_finished(&mut workers_guard, &mut free_ids);
        let total = workers_guard.len();

        if dead > 0 {
            tracing::warn!(dead, remaining = total, "Dead workers detected, respawning");
        }
        if recycled > 0 {
            tracing::info!(recycled, remaining = total, "Recycled workers detected");
        }

        // Respawn to maintain minimum, after dead and recycled workers alike.
        // Compute the count, drop the Mutex, spawn OS threads outside the lock,
        // then re-acquire — pthread_create must not run under `workers`.
        let to_spawn_min = to_respawn(
            min.saturating_sub(workers_guard.len()),
            recycled,
            woke_on_exit,
            workers_guard.len(),
            draining.load(Ordering::Relaxed),
        );
        drop(workers_guard);

        let mut new = Vec::with_capacity(to_spawn_min);
        for _ in 0..to_spawn_min {
            let shutdown = Arc::new(AtomicBool::new(false));
            let last_active = Arc::new(LastActive::now());
            let id = free_ids
                .pop_front()
                .expect("free-id underflow in scale-manager respawn");
            let exit = ExitSignal::new(&worker_exit);
            let handle = strategy.spawn(SpawnArgs {
                id,
                rx: request_rx.clone(),
                shutdown: Arc::clone(&shutdown),
                last_active: Arc::clone(&last_active),
                exit: exit.clone(),
            });
            new.push(ManagedWorker {
                id,
                handle,
                shutdown,
                last_active,
                exit,
            });
            metrics.worker_spawned();
        }

        let mut workers_guard = workers.lock().unwrap();
        workers_guard.extend(new);
        let mut total = workers_guard.len();

        // Count idle workers (last_active > 200ms ago).
        let idle_count = workers_guard
            .iter()
            .filter(|w| w.last_active.idle_ms(now) > 200)
            .count();

        // Not once draining, by the rule a replacement follows (`to_respawn`):
        // the pool still has workers, and one booted now is one more for the
        // stop to wait on.
        let needs_scale_up = idle_count == 0
            && total < max
            && last_scale_up.elapsed() >= Duration::from_millis(500)
            && !draining.load(Ordering::Relaxed);

        if needs_scale_up {
            // Prepare Arcs inside the lock, then drop it before spawning the OS thread —
            // pthread_create must not run under `workers`.
            let shutdown = Arc::new(AtomicBool::new(false));
            let last_active = Arc::new(LastActive::now());
            // total<max plus the invariant `len(alive)+len(free_ids)==max`
            // guarantees free_ids has at least one entry here.
            let spawn_id = free_ids.pop_front().expect("free-id underflow in scale-up");
            drop(workers_guard);

            let exit = ExitSignal::new(&worker_exit);
            let handle = strategy.spawn(SpawnArgs {
                id: spawn_id,
                rx: request_rx.clone(),
                shutdown: Arc::clone(&shutdown),
                last_active: Arc::clone(&last_active),
                exit: exit.clone(),
            });

            let mut g = workers.lock().unwrap();
            g.push(ManagedWorker {
                id: spawn_id,
                handle,
                shutdown,
                last_active,
                exit,
            });
            total = g.len();
            last_scale_up = Instant::now();
            metrics.worker_spawned();
            tracing::info!(id = spawn_id, total, "Scale-up: spawned worker");
        } else if total > min && last_scale_down.elapsed() >= Duration::from_secs(5) {
            // Scale-down: retire one worker idle longer than the threshold and
            // holding nothing — an idle stamp says when work last arrived, not
            // whether it has finished, so on its own it would offer up a worker
            // still serving a request that outlasts the threshold.
            if let Some(pos) = workers_guard
                .iter()
                .position(|w| w.last_active.idle_ms(now) > idle_timeout_ms && !worker_busy(w.id))
            {
                let worker = workers_guard.remove(pos);
                let retired_id = worker.id;
                worker.shutdown.store(true, Ordering::Relaxed);
                // Recycle the slot before the thread has finished joining;
                // the slot's per-thread state is re-published the next time
                // a worker spawns into it, so an early reuse is safe.
                free_ids.push_back(retired_id);
                // Join on Tokio's blocking pool so the async runtime isn't blocked
                // and we don't pay pthread_create latency per scale-down event.
                // The log line on the far side is the only trace a retirement
                // that never completes leaves behind: the join itself is silent,
                // and a thread that outlives its retirement keeps taking work
                // off the shared queue as if nothing had happened.
                // `retired_id` names the slot this worker held when it was
                // retired, not one it still owns: the id went back to the free
                // list above, so by the time this prints a replacement may
                // already be serving under it.
                // Bounded once the server stops: the runtime's shutdown waits
                // for this task, and a retired thread still serving a request
                // would otherwise hold the exit for as long as it runs.
                tokio::task::spawn_blocking(move || {
                    if crate::executor::thread_exit::join(worker.handle, None) {
                        tracing::info!(retired_id, "Scale-down: retired worker thread stopped");
                    }
                });
                total -= 1;
                last_scale_down = Instant::now();
                metrics.worker_retired();
                tracing::info!(total, "Scale-down: retired worker");
            }
        }

        // Single gauge publish per tick — scale-up/down/no-op all funnel here.
        metrics.set_workers_current(total);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use futures_util::FutureExt;

    #[test]
    fn a_worker_is_reaped_once_it_raises_its_exit_signal() {
        // The guard raises the signal a moment before the thread returns, and
        // the pool is woken by it then: a scan that waited for `is_finished()`
        // would find nothing and leave the slot empty until its next tick.
        // Id past the end of the worker registry, so the slot wipe is a no-op.
        let wake = Arc::new(Notify::new());
        let exit = ExitSignal::new(&wake);
        let signal = exit.clone();
        let (raised_tx, raised_rx) = std::sync::mpsc::channel();
        let (return_tx, return_rx) = std::sync::mpsc::channel::<()>();
        let handle = std::thread::spawn(move || {
            signal.raise();
            raised_tx.send(()).unwrap();
            let _ = return_rx.recv();
            WorkerExit::Recycled
        });
        raised_rx.recv().unwrap();
        assert!(
            wake.notified().now_or_never().is_some(),
            "raising the signal wakes the pool"
        );
        assert!(!handle.is_finished(), "the thread has not returned yet");

        // Let the thread return only once the scan is under way, so the join
        // inside it has something to wait for.
        let releaser = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(100));
            let _ = return_tx.send(());
        });
        let mut workers = vec![ManagedWorker {
            id: 1000,
            handle,
            shutdown: Arc::new(AtomicBool::new(false)),
            last_active: Arc::new(LastActive::now()),
            exit,
        }];
        let mut free_ids = VecDeque::new();

        let reaped = reap_finished(&mut workers, &mut free_ids);

        assert_eq!(
            reaped,
            Reaped {
                dead: 0,
                recycled: 1
            }
        );
        assert!(workers.is_empty());
        assert_eq!(free_ids, [1000]);
        releaser.join().unwrap();
    }

    #[test]
    fn a_pass_woken_by_an_exit_replaces_only_recycled_workers() {
        assert_eq!(
            to_respawn(3, 1, true, 0, false),
            1,
            "the recycled one is replaced"
        );
        assert_eq!(
            to_respawn(3, 0, true, 0, false),
            0,
            "a death waits for the tick"
        );
        assert_eq!(
            to_respawn(3, 1, false, 0, false),
            3,
            "a tick refills the pool"
        );
        assert_eq!(
            to_respawn(0, 2, true, 2, false),
            0,
            "never past the shortfall"
        );
    }

    #[test]
    fn a_drain_boots_one_worker_and_only_into_an_empty_pool() {
        assert_eq!(
            to_respawn(1, 1, true, 1, true),
            0,
            "a worker still up serves the queue"
        );
        assert_eq!(to_respawn(1, 0, false, 1, true), 0, "on the tick as well");
        assert_eq!(to_respawn(3, 3, true, 0, true), 1, "an empty pool gets one");
        assert_eq!(to_respawn(3, 0, false, 0, true), 1, "on the tick as well");
        assert_eq!(
            to_respawn(3, 0, true, 0, true),
            0,
            "a death still waits for the tick"
        );
    }
}
