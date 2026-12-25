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
use crate::php::worker_registry::WorkerSlot;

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
    /// Every other end. The scan counts an end it asked for by the request,
    /// not by this — a retired worker is marked `retiring`, and shutdown ends
    /// workers only after the scan has stopped — so this is a worker that
    /// died: the consecutive-error breaker, a panic, a failed startup.
    Ended,
    /// A worker-mode script that ended, by returning or by a fatal error,
    /// without reaching its serve loop. A death too, and one its replacement
    /// is likely to repeat: see [`BootRetry`].
    NeverServed,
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
    /// Scale-down has raised `shutdown` and the thread has not ended yet. The
    /// worker stays in the list, holding its slot id, until [`reap_finished`]
    /// finds it ended: the thread still writes its registry and metrics slots
    /// until then, and a replacement handed the same id would share them.
    pub retiring: bool,
    /// When the thread was spawned, which tells the rounds of [`BootRetry`]
    /// apart.
    pub started: Instant,
}

/// The lock on the pool's list, taken through poison: the list is intact
/// whatever panicked while holding it, and a scan that panicked on it would
/// leave the pool without its monitor for the rest of the process.
pub(super) fn lock_workers(
    workers: &Mutex<Vec<ManagedWorker>>,
) -> std::sync::MutexGuard<'_, Vec<ManagedWorker>> {
    workers
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
}

/// Workers in the list that the pool counts as its own: every one but those
/// scale-down is waiting on.
pub(super) fn serving_count(workers: &[ManagedWorker]) -> usize {
    workers.iter().filter(|w| !w.retiring).count()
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

/// Whether the worker in `slot` must not be retired.
///
/// What scale-down needs to know is whether the thread will act on the flag it
/// is about to raise, and one with work on it will not: the flag is read only
/// while waiting for the next request, which in worker mode means only once
/// the last fiber is gone. Retiring such a worker changes the pool's
/// accounting long before the thread acts on it — the published count drops,
/// and its slot id stays out of reach — while the thread keeps taking requests
/// off the shared queue.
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
/// A thread booting or ending is passed over too: one ending has not raised
/// its exit yet while its worker script runs on or the thread tears down, and
/// retired then, its own exit would be counted as the retirement; a worker-mode
/// thread booting reads the flag only at its first wait, after a whole
/// bootstrap for nothing.
fn must_not_retire(slot: &WorkerSlot) -> bool {
    slot.active_requests.load(Ordering::Relaxed) > 0 || slot.not_serving_since().is_some()
}

/// Whether the worker in `slot` has no room for a request waiting in the
/// queue: it has one in flight, or it has been booting or ending for longer
/// than [`NOT_SERVING_GRACE_US`](crate::php::worker_registry::NOT_SERVING_GRACE_US).
/// One booting within that is about to take work.
fn has_no_room(slot: &WorkerSlot, now_us: u64) -> bool {
    slot.active_requests.load(Ordering::Relaxed) > 0 || slot.stuck_at(now_us)
}

/// Ask `check` of worker `id`'s registry slot. An absent registry answers
/// `false`: only a unit test leaves it absent, as `main` sets it up before any
/// pool exists.
fn slot_is(id: usize, check: impl Fn(&WorkerSlot) -> bool) -> bool {
    crate::php::worker_registry::WORKERS
        .get()
        .and_then(|workers| workers.get(id))
        .is_some_and(check)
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
            slot.clear_serving();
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
    /// Of the dead whose script never reached its serve loop, when the one
    /// started last was started; `None` when there are none.
    pub newest_never_served: Option<Instant>,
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
        newest_never_served: None,
    };
    for w in workers.extract_if(.., |w| w.exit.is_raised() || w.handle.is_finished()) {
        free_ids.push_back(w.id);
        clear_worker_slot(w.id);
        let exit = w.handle.join();
        // Scale-down counted a retired worker out when it asked it to go; one
        // whose thread panicked on the way is a death all the same.
        if w.retiring {
            if exit.is_err() {
                reaped.dead += 1;
            }
            tracing::info!(
                retired_id = w.id,
                "Scale-down: retired worker thread stopped"
            );
            continue;
        }
        match exit {
            Ok(WorkerExit::Recycled) => reaped.recycled += 1,
            Ok(WorkerExit::Ended) | Err(_) => reaped.dead += 1,
            Ok(WorkerExit::NeverServed) => {
                reaped.dead += 1;
                reaped.newest_never_served = reaped.newest_never_served.max(Some(w.started));
            }
        }
    }
    reaped
}

/// Spawn up to `count` workers into ids taken from `free_ids`, and return
/// them for the caller to add to the list. Called without the list's lock:
/// `pthread_create` must not run under it.
///
/// Every worker in the list holds one id until it is reaped, so `free_ids`
/// has one for each worker the pool is short of its slot table. A shortfall
/// means that accounting is wrong; it is logged and the spawn stops short
/// rather than panicking, which would take the pool's monitor down with it.
fn spawn_workers(
    count: usize,
    free_ids: &mut VecDeque<usize>,
    strategy: &SpawnStrategy,
    request_rx: &crate::executor::handoff::Receiver<WorkerRequest>,
    worker_exit: &Arc<Notify>,
    metrics: &Metrics,
) -> Vec<ManagedWorker> {
    let mut new = Vec::with_capacity(count);
    for _ in 0..count {
        let Some(id) = free_ids.pop_front() else {
            tracing::error!(
                wanted = count,
                spawned = new.len(),
                "No free worker slot to spawn into; the pool stays short"
            );
            break;
        };
        let shutdown = Arc::new(AtomicBool::new(false));
        let last_active = Arc::new(LastActive::now());
        let exit = ExitSignal::new(worker_exit);
        let started = Instant::now();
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
            retiring: false,
            started,
        });
        metrics.worker_spawned();
    }
    new
}

/// The worker scale-down retires: idle past the threshold, holding nothing,
/// and still running. One that has ended already is left for
/// [`reap_finished`] to count as what it was, and one already retiring is not
/// asked twice.
fn scale_down_candidate(
    workers: &[ManagedWorker],
    now: u64,
    idle_timeout_ms: u64,
    busy: impl Fn(usize) -> bool,
) -> Option<usize> {
    workers.iter().position(|w| {
        !w.retiring
            && !w.exit.is_raised()
            && !w.handle.is_finished()
            && w.last_active.idle_ms(now) > idle_timeout_ms
            && !busy(w.id)
    })
}

/// Whether the pool is saturated: every worker it counts has a request in
/// flight and requests are waiting in the queue. Busy alone is not enough — a
/// worker-mode worker multiplexes, and one client that keeps a single worker
/// busy back to back has no second request for another worker to take.
fn saturated(workers: &[ManagedWorker], queued: usize, busy: impl Fn(usize) -> bool) -> bool {
    queued > 0 && workers.iter().filter(|w| !w.retiring).all(|w| busy(w.id))
}

/// How many of the `short` missing workers a pass spawns. A pass woken by an
/// exit replaces only the workers that recycled; one that died waits for the
/// tick, or a worker whose bootstrap always fails would be restarted as fast as
/// it can fail. A pass while [`BootRetry`] holds replacements back replaces only
/// those too: a recycled worker reached its serve loop and chose to go, and
/// held back with the deaths, the last one serving in a pool whose other
/// workers cannot boot would leave it empty until the hold ran out.
///
/// Once the drain has begun, one worker is booted, and only into a pool with
/// none left `alive`: a boot then runs the application's bootstrap for a
/// server on its way out, and the workers still up serve what is queued. With
/// none up, what is queued would wait out the drain unserved.
fn to_respawn(
    short: usize,
    recycled: usize,
    woke_on_exit: bool,
    boot_held: bool,
    alive: usize,
    draining: bool,
) -> usize {
    let wanted = if woke_on_exit || boot_held {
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

/// Longest a replacement for a worker whose script never reached its serve
/// loop is held back.
const BOOT_RETRY_MAX_HOLD: Duration = Duration::from_secs(30);

/// Paces the replacement of workers whose script ended before its serve loop.
/// Such a script ends the same way each time — an entry script that never
/// calls `oxphp_worker()`, a bootstrap that cannot reach its database — and
/// replaced at the monitor's pace it reruns the bootstrap twice a second, with
/// a death in the log each time, for as long as that lasts. The first round of
/// such deaths is replaced as any death is, as it may be a blip; each further
/// round holds the replacements back twice as long, from one tick up to
/// [`BOOT_RETRY_MAX_HOLD`]. Any worker reaching its serve loop ends the run.
///
/// A round is the workers started between two steps of the run. Each exit can
/// wake the monitor, so a pool's workers dying a few milliseconds apart reach
/// it in up to as many passes, and counted by pass the run would hit the
/// ceiling within the first round.
#[derive(Debug, Default)]
pub(super) struct BootRetry {
    streak: u32,
    hold_until: Option<Instant>,
    entries_seen: u64,
    stepped_at: Option<Instant>,
}

impl BootRetry {
    /// Take in a pass whose reaped workers that never served include one
    /// started at `newest_never_served`, with `entries` the count of serve
    /// loops reached so far. Returns the hold it started, if any, for the
    /// caller to log.
    pub(super) fn note(
        &mut self,
        newest_never_served: Option<Instant>,
        entries: u64,
        now: Instant,
    ) -> Option<Duration> {
        if entries != self.entries_seen {
            self.entries_seen = entries;
            self.streak = 0;
            self.hold_until = None;
            self.stepped_at = None;
        }
        let started = newest_never_served?;
        if self.stepped_at.is_some_and(|at| started < at) {
            return None;
        }
        self.stepped_at = Some(now);
        self.streak = self.streak.saturating_add(1);
        if self.streak < 2 {
            return None;
        }
        let hold = Duration::from_millis(500)
            .saturating_mul(1u32 << (self.streak - 2).min(16))
            .min(BOOT_RETRY_MAX_HOLD);
        self.hold_until = Some(now + hold);
        Some(hold)
    }

    /// Whether replacements are held back at `now`.
    pub(super) fn holds(&self, now: Instant) -> bool {
        self.hold_until.is_some_and(|until| now < until)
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
        let started = Instant::now();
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
            retiring: false,
            started,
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

/// Feed a pass's reaping to `boot_retry`, and log a hold it starts.
fn note_boot_retry(boot_retry: &mut BootRetry, newest_never_served: Option<Instant>, now: Instant) {
    let entries = crate::php::worker_registry::serve_loops_entered();
    if let Some(hold) = boot_retry.note(newest_never_served, entries, now) {
        tracing::warn!(
            hold_ms = hold.as_millis() as u64,
            "Worker replacements held back: worker scripts keep ending before their serve loop"
        );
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
    let mut boot_retry = BootRetry::default();

    loop {
        let woke_on_exit = tokio::select! {
            _ = interval.tick() => false,
            _ = worker_exit.notified() => true,
        };

        let mut guard = lock_workers(&workers);
        // Under the lock: a stop sets the flag before it empties the list, and
        // a pass that found the list emptied would boot a worker into it.
        if global_shutdown.load(Ordering::Relaxed) {
            break;
        }
        let Reaped {
            dead,
            recycled,
            newest_never_served,
        } = reap_finished(&mut guard, &mut free_ids);
        let now = Instant::now();
        note_boot_retry(&mut boot_retry, newest_never_served, now);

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
            boot_retry.holds(now),
            guard.len(),
            draining.load(Ordering::Relaxed),
        );
        drop(guard);

        // The initial pool occupies 0..target and every worker that ended gave
        // its id back, so free_ids holds one id for each worker short.
        let new = spawn_workers(
            to_spawn,
            &mut free_ids,
            &strategy,
            &request_rx,
            &worker_exit,
            &metrics,
        );

        let mut guard = lock_workers(&workers);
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
    // scale-up; every worker that ends, retired ones included, gives its ID
    // back to the end as it is reaped.
    // Bounded to max workers ⇒ slot tables (WORKERS / metrics) always
    // index into a real slot.
    let mut free_ids: VecDeque<usize> = (min..max).collect();
    let mut boot_retry = BootRetry::default();

    loop {
        // A retired worker wakes this too; the pass reaps it, and scaling
        // keeps its own pace.
        let woke_on_exit = tokio::select! {
            _ = interval.tick() => false,
            _ = worker_exit.notified() => true,
        };

        let mut workers_guard = lock_workers(&workers);
        // Under the lock, as in `run_worker_monitor`.
        if global_shutdown.load(Ordering::Relaxed) {
            break;
        }
        let now = now_millis();
        let now_us = crate::php::heartbeat::monotonic_us();

        let Reaped {
            dead,
            recycled,
            newest_never_served,
        } = reap_finished(&mut workers_guard, &mut free_ids);
        let total = serving_count(&workers_guard);
        let boot_now = Instant::now();
        note_boot_retry(&mut boot_retry, newest_never_served, boot_now);
        let boot_held = boot_retry.holds(boot_now);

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
            min.saturating_sub(total),
            recycled,
            woke_on_exit,
            boot_held,
            total,
            draining.load(Ordering::Relaxed),
        );
        drop(workers_guard);

        let new = spawn_workers(
            to_spawn_min,
            &mut free_ids,
            &strategy,
            &request_rx,
            &worker_exit,
            &metrics,
        );

        let mut workers_guard = lock_workers(&workers);
        workers_guard.extend(new);
        let mut total = serving_count(&workers_guard);

        // Not once draining, by the rule a replacement follows (`to_respawn`):
        // the pool still has workers, and one booted now is one more for the
        // stop to wait on. A retiring worker keeps its id until it ends, so
        // the slot table, not `max` alone, bounds a scale-up.
        let needs_scale_up = total < max
            && !free_ids.is_empty()
            && saturated(&workers_guard, request_rx.len(), |id| {
                slot_is(id, |slot| has_no_room(slot, now_us))
            })
            && last_scale_up.elapsed() >= Duration::from_millis(500)
            && !boot_held
            && !draining.load(Ordering::Relaxed);

        if needs_scale_up {
            drop(workers_guard);
            let spawned = spawn_workers(
                1,
                &mut free_ids,
                &strategy,
                &request_rx,
                &worker_exit,
                &metrics,
            );
            let mut g = lock_workers(&workers);
            for w in spawned {
                let id = w.id;
                g.push(w);
                tracing::info!(id, total = serving_count(&g), "Scale-up: spawned worker");
            }
            total = serving_count(&g);
            last_scale_up = Instant::now();
        } else if total > min && last_scale_down.elapsed() >= Duration::from_secs(5) {
            // Scale-down: retire one worker idle longer than the threshold and
            // holding nothing — an idle stamp says when work last arrived, not
            // whether it has finished, so on its own it would offer up a worker
            // still serving a request that outlasts the threshold.
            if let Some(pos) = scale_down_candidate(&workers_guard, now, idle_timeout_ms, |id| {
                slot_is(id, must_not_retire)
            }) {
                let worker = &mut workers_guard[pos];
                worker.shutdown.store(true, Ordering::Relaxed);
                // Kept in the list with its id until `reap_finished` finds the
                // thread ended: until then the thread still writes the slot
                // the id names. A retirement that never completes leaves the
                // worker listed as retiring, and its id unavailable, for as
                // long as the thread keeps running.
                worker.retiring = true;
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
    use crate::php::worker_registry::NOT_SERVING_GRACE_US;
    use futures_util::FutureExt;

    #[test]
    fn boots_that_keep_failing_hold_their_replacements_back_longer_each_time() {
        let t0 = Instant::now();
        let ms = |n: u64| t0 + Duration::from_millis(n);
        let mut retry = BootRetry::default();

        // A first round of scripts that never served is replaced as any death
        // is.
        assert_eq!(
            retry.note(Some(t0), 0, ms(1)),
            None,
            "a first failed boot may be a blip"
        );
        assert!(!retry.holds(ms(1)));

        // Each further round — workers started after the run last moved —
        // doubles the hold, up to the ceiling.
        let mut holds = Vec::new();
        let mut at = 1;
        for _ in 0..10 {
            let started = ms(at + 1);
            at += 100;
            holds.push(
                retry
                    .note(Some(started), 0, ms(at))
                    .expect("a hold for every round"),
            );
        }
        assert_eq!(holds[0], Duration::from_millis(500));
        assert_eq!(holds[1], Duration::from_secs(1));
        assert_eq!(holds[2], Duration::from_secs(2));
        assert_eq!(*holds.last().unwrap(), BOOT_RETRY_MAX_HOLD);
        assert!(retry.holds(ms(at) + Duration::from_secs(29)));
        assert!(!retry.holds(ms(at) + BOOT_RETRY_MAX_HOLD));

        // A pass with no failed boot neither adds to the run nor ends it.
        assert_eq!(retry.note(None, 0, ms(at)), None);
        assert!(retry.holds(ms(at)), "the hold already started stands");
    }

    #[test]
    fn a_round_of_failed_boots_reaped_over_many_passes_moves_the_run_once() {
        // Each exit wakes the monitor, so eight workers of one round dying a
        // few milliseconds apart reach it in eight passes. Counted by pass,
        // the first round alone held the pool for the full ceiling.
        let t0 = Instant::now();
        let ms = |n: u64| t0 + Duration::from_millis(n);
        let mut retry = BootRetry::default();
        for pass in 0..8 {
            assert_eq!(
                retry.note(Some(t0), 0, ms(10 + pass)),
                None,
                "the first round is replaced as any death is"
            );
        }
        // The replacements of that round, started after its first pass, are
        // the next round: one step, the shortest hold.
        let mut holds = Vec::new();
        for pass in 0..8 {
            holds.extend(retry.note(Some(ms(11)), 0, ms(200 + pass)));
        }
        assert_eq!(holds, [Duration::from_millis(500)]);
    }

    #[test]
    fn a_worker_reaching_its_serve_loop_ends_the_run_of_failed_boots() {
        let t0 = Instant::now();
        let ms = |n: u64| t0 + Duration::from_millis(n);
        let mut retry = BootRetry::default();
        retry.note(Some(t0), 0, ms(1));
        retry.note(Some(ms(2)), 0, ms(3));
        assert!(retry.holds(ms(3)));

        // Some worker served since: the hold is lifted, and the next failed
        // boot counts as a first again rather than where the run had got to.
        assert_eq!(retry.note(None, 1, ms(4)), None);
        assert!(!retry.holds(ms(4)), "lifted at once");
        assert_eq!(
            retry.note(Some(ms(4)), 1, ms(5)),
            None,
            "a first failure again"
        );
        assert_eq!(
            retry.note(Some(ms(6)), 1, ms(7)),
            Some(Duration::from_millis(500))
        );
    }

    #[test]
    fn a_worker_stuck_out_of_its_serve_loop_is_no_room_for_waiting_work() {
        // A dynamic pool grows only once no worker has room. A worker-mode
        // thread booting is about to have some; one that has been booting, or
        // ending, for longer than the grace is not, and counted as room it
        // would hold the pool at its size while requests wait.
        let slot = WorkerSlot::new();
        slot.begin_boot_at(1_000_000);
        assert!(!has_no_room(&slot, 2_000_000), "booting: about to serve");
        assert!(
            has_no_room(&slot, 1_000_000 + NOT_SERVING_GRACE_US + 1),
            "stuck booting past the grace"
        );
        slot.mark_serving();
        assert!(!has_no_room(&slot, u64::MAX / 2), "waiting on the queue");
        slot.stop_serving_at(1_000_000);
        assert!(
            has_no_room(&slot, 1_000_000 + NOT_SERVING_GRACE_US + 1),
            "stuck ending past the grace"
        );
        slot.mark_serving();
        slot.active_requests.store(1, Ordering::Relaxed);
        assert!(has_no_room(&slot, 0), "a request in flight");
    }

    #[test]
    fn scale_down_passes_over_a_worker_booting_or_ending() {
        // A worker past its serve loop has not raised its exit yet while its
        // script and its request shutdown still run; retired then, its own
        // exit is counted as a retirement. One booting reads no flag until its
        // first wait, so a retirement would cost a whole bootstrap for nothing.
        let slot = WorkerSlot::new();
        assert!(!must_not_retire(&slot), "a classic worker holding nothing");
        slot.begin_boot_at(1);
        assert!(must_not_retire(&slot), "booting");
        slot.mark_serving();
        assert!(!must_not_retire(&slot), "waiting on the queue");
        slot.stop_serving_at(2);
        assert!(must_not_retire(&slot), "ending");
        slot.mark_serving();
        slot.active_requests.store(1, Ordering::Relaxed);
        assert!(must_not_retire(&slot), "a request in flight");
    }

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
            retiring: false,
            started: Instant::now(),
        }];
        let mut free_ids = VecDeque::new();

        let reaped = reap_finished(&mut workers, &mut free_ids);

        assert_eq!(
            reaped,
            Reaped {
                dead: 0,
                recycled: 1,
                newest_never_served: None,
            }
        );
        assert!(workers.is_empty());
        assert_eq!(free_ids, [1000]);
        releaser.join().unwrap();
    }

    /// A pool entry whose thread either runs until `shutdown` is raised or
    /// has already ended. Ids past the end of the worker registry, so a reap
    /// wipes no slot another test reads.
    fn worker(id: usize, running: bool) -> ManagedWorker {
        let shutdown = Arc::new(AtomicBool::new(false));
        let flag = Arc::clone(&shutdown);
        let handle = std::thread::spawn(move || {
            while running && !flag.load(Ordering::Relaxed) {
                std::thread::sleep(Duration::from_millis(5));
            }
            WorkerExit::Ended
        });
        while !running && !handle.is_finished() {
            std::thread::yield_now();
        }
        ManagedWorker {
            id,
            handle,
            shutdown,
            last_active: Arc::new(LastActive::now()),
            exit: ExitSignal::new(&Arc::new(Notify::new())),
            retiring: false,
            started: Instant::now(),
        }
    }

    fn stop(workers: Vec<ManagedWorker>) {
        for w in &workers {
            w.shutdown.store(true, Ordering::Relaxed);
        }
        for w in workers {
            let _ = w.handle.join();
        }
    }

    #[test]
    fn scale_down_passes_over_a_worker_that_already_ended() {
        // The reap and the choice run under two takes of the lock, so a worker
        // can end between them. Retiring it then counts its own exit as a
        // retirement and loses the scan's line about how it really ended.
        let workers = vec![worker(1000, false), worker(1001, true)];
        // Idle for ten seconds against a threshold of one millisecond.
        let now = now_millis() + 10_000;
        assert_eq!(
            scale_down_candidate(&workers, now, 1, |_| false),
            Some(1),
            "the live idle worker is chosen, not the one that ended"
        );
        stop(workers);
    }

    #[test]
    fn scale_down_passes_over_a_worker_on_its_way_out() {
        // A worker raises its exit signal as the last thing its thread does,
        // so the signal is up a moment before the thread has ended.
        let workers = vec![worker(1000, true), worker(1001, true)];
        workers[0].exit.raise();
        let now = now_millis() + 10_000;
        assert_eq!(scale_down_candidate(&workers, now, 1, |_| false), Some(1));
        stop(workers);
    }

    #[test]
    fn scale_down_does_not_ask_a_retiring_worker_twice() {
        let mut workers = vec![worker(1000, true), worker(1001, true)];
        workers[0].retiring = true;
        // Idle for ten seconds against a threshold of one millisecond.
        let now = now_millis() + 10_000;
        assert_eq!(scale_down_candidate(&workers, now, 1, |_| false), Some(1));
        assert_eq!(
            scale_down_candidate(&workers, now, 1, |id| id == 1001),
            None,
            "a busy worker is not a candidate either"
        );
        stop(workers);
    }

    #[test]
    fn a_retired_worker_keeps_its_id_until_its_thread_has_ended() {
        // Handing the id to a replacement while the retired thread still runs
        // has both write the same registry and metrics slots.
        let mut workers = vec![worker(1000, true)];
        workers[0].retiring = true;
        let mut free_ids = VecDeque::new();

        // Told to stop, the thread still finishes what it holds: nothing to
        // reap yet. Its stop flag goes up only after this pass, or the thread
        // could end before it.
        reap_finished(&mut workers, &mut free_ids);
        assert_eq!(workers.len(), 1);
        assert!(free_ids.is_empty(), "the id stays with the running thread");
        assert_eq!(
            serving_count(&workers),
            0,
            "but the pool no longer counts it"
        );

        workers[0].shutdown.store(true, Ordering::Relaxed);
        while !workers[0].handle.is_finished() {
            std::thread::sleep(Duration::from_millis(1));
        }
        let reaped = reap_finished(&mut workers, &mut free_ids);
        assert_eq!(
            reaped,
            Reaped {
                dead: 0,
                recycled: 0,
                newest_never_served: None,
            },
            "a retirement is neither a death nor a recycle"
        );
        assert_eq!(free_ids, [1000]);
        assert!(workers.is_empty());
    }

    #[test]
    fn a_retiring_worker_that_panicked_is_counted_dead_as_well() {
        // The pool asked it to go, but a panic is not how it was asked to:
        // left out of the count, the death would leave no warning.
        let handle = std::thread::spawn(|| -> WorkerExit { panic!("worker thread panicked") });
        while !handle.is_finished() {
            std::thread::yield_now();
        }
        let mut workers = vec![ManagedWorker {
            retiring: true,
            started: Instant::now(),
            handle,
            ..worker(1000, false)
        }];
        let mut free_ids = VecDeque::new();
        let reaped = reap_finished(&mut workers, &mut free_ids);
        assert_eq!(
            reaped,
            Reaped {
                dead: 1,
                recycled: 0,
                newest_never_served: None,
            }
        );
        assert_eq!(free_ids, [1000]);
    }

    #[test]
    fn the_pool_grows_only_when_every_worker_is_busy_and_work_waits() {
        let workers = vec![worker(1000, true), worker(1001, true)];
        assert!(saturated(&workers, 1, |_| true));
        assert!(
            !saturated(&workers, 0, |_| true),
            "a client keeping the workers busy back to back leaves nothing for another"
        );
        assert!(
            !saturated(&workers, 3, |id| id == 1000),
            "an idle worker takes what waits"
        );
        stop(workers);
    }

    #[test]
    fn a_retiring_worker_is_not_headroom() {
        let mut workers = vec![worker(1000, true), worker(1001, true)];
        workers[1].retiring = true;
        assert!(
            saturated(&workers, 1, |id| id == 1000),
            "the idle worker on its way out takes nothing"
        );
        stop(workers);
    }

    #[test]
    fn a_spawn_short_of_slot_ids_stops_instead_of_panicking() {
        let strategy = SpawnStrategy::Traditional {
            loop_mode: super::super::traditional::WorkerLoopMode::Static,
            server_metrics: Arc::new(Metrics::new()),
        };
        let (_tx, rx) = crate::executor::handoff::bounded::<WorkerRequest>(1);
        let metrics = Metrics::new();
        let new = spawn_workers(
            2,
            &mut VecDeque::new(),
            &strategy,
            &rx,
            &Arc::new(Notify::new()),
            &metrics,
        );
        assert!(new.is_empty());
    }

    #[test]
    fn the_pool_list_is_read_through_a_poisoned_lock() {
        let workers = Arc::new(Mutex::new(vec![worker(1000, true)]));
        let poisoner = Arc::clone(&workers);
        let _ = std::thread::spawn(move || {
            let _guard = poisoner.lock().unwrap();
            panic!("poisoning the pool lock on purpose");
        })
        .join();
        assert!(workers.is_poisoned());
        let list: Vec<ManagedWorker> = lock_workers(&workers).drain(..).collect();
        assert_eq!(list.len(), 1);
        stop(list);
    }

    #[test]
    fn a_pass_woken_by_an_exit_replaces_only_recycled_workers() {
        assert_eq!(
            to_respawn(3, 1, true, false, 0, false),
            1,
            "the recycled one is replaced"
        );
        assert_eq!(
            to_respawn(3, 0, true, false, 0, false),
            0,
            "a death waits for the tick"
        );
        assert_eq!(
            to_respawn(3, 1, false, false, 0, false),
            3,
            "a tick refills the pool"
        );
        assert_eq!(
            to_respawn(0, 2, true, false, 2, false),
            0,
            "never past the shortfall"
        );
    }

    #[test]
    fn a_pass_inside_a_boot_hold_replaces_only_recycled_workers() {
        assert_eq!(
            to_respawn(2, 1, false, true, 0, false),
            1,
            "the worker that recycled is replaced"
        );
        assert_eq!(
            to_respawn(2, 0, false, true, 0, false),
            0,
            "a death waits for the hold to run out"
        );
        assert_eq!(
            to_respawn(2, 1, true, true, 0, false),
            1,
            "on the exit's own pass as well"
        );
        assert_eq!(
            to_respawn(2, 0, false, false, 0, false),
            2,
            "once it has, the pool is refilled"
        );
    }

    #[test]
    fn a_drain_boots_one_worker_and_only_into_an_empty_pool() {
        assert_eq!(
            to_respawn(1, 1, true, false, 1, true),
            0,
            "a worker still up serves the queue"
        );
        assert_eq!(
            to_respawn(1, 0, false, false, 1, true),
            0,
            "on the tick as well"
        );
        assert_eq!(
            to_respawn(3, 3, true, false, 0, true),
            1,
            "an empty pool gets one"
        );
        assert_eq!(
            to_respawn(3, 0, false, false, 0, true),
            1,
            "on the tick as well"
        );
        assert_eq!(
            to_respawn(3, 0, true, false, 0, true),
            0,
            "a death still waits for the tick"
        );
    }
}
