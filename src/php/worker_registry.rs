//! Global registry of per-worker cancellation slots. Each worker
//! registers its EG(vm_interrupt) address here on boot so other
//! threads can interrupt it. Each request stores a Weak back-ref
//! to its CancellationState so cross-thread cancellation can
//! find the right worker.

use std::sync::atomic::{AtomicPtr, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Mutex, OnceLock, Weak};

use crate::bridge::cancel::CancellationState;
// Re-exported so the binary crate's shutdown path can name the reason when
// calling `hard_cancel_all` (the `bridge` module itself is crate-private).
pub use crate::bridge::cancel::CancelReason;

/// [`WorkerSlot`]'s serve state for a worker waiting on the queue.
const SERVING: u64 = u64::MAX;

/// How long a worker thread may be unable to take requests — booting the
/// application, or ending after its loop — before it counts as stuck there.
/// A framework boots in seconds; one still booting a minute later, on a
/// connect with no timeout say, is not about to serve, and a pool whose
/// workers are all stuck that way serves nothing. Past this the supervisor
/// counts such a worker idle and a dynamic pool stops counting it as room.
pub const NOT_SERVING_GRACE_US: u64 = 60 * 1_000_000;

pub struct WorkerSlot {
    pub cancel_state: Mutex<Option<Weak<CancellationState>>>,
    pub interrupt_flag_ptr: AtomicPtr<u8>,
    /// Requests currently in flight on this worker. Fiber multiplexing can
    /// hold many at once, and `cancel_state` only ever names the most
    /// recently prepared one — this counter is what `cancel_all` gates the
    /// broadcast vm_interrupt kick on. The gate is an optimization (don't
    /// interrupt an idle worker), not a liveness proof: a serve loop can end
    /// with the counter still positive — an abnormal exit tears down its
    /// scheduler without running each fiber's terminal cleanup — and it reads
    /// so until `end_worker_script` zeroes it as the worker script returns. What
    /// keeps the raw write to `interrupt_flag_ptr` sound is `kick` and
    /// `retire_interrupt`: the address points into the worker's TSRM
    /// interpreter block, which the worker releases with `ts_free_thread()`
    /// as it ends, and it does so only after unpublishing the address and
    /// waiting out every kick that may still hold it.
    ///
    /// A second consumer is far less tolerant of staleness: `total_in_flight`
    /// sums this field across slots to decide when the graceful drain may
    /// stop, so a value that stays positive with no real work behind it holds
    /// shutdown until the drain deadline instead of costing one spurious kick.
    /// A third is stricter still: the scale manager refuses to retire a worker
    /// whose slot reads positive, so a count stuck above zero pins that worker
    /// in a dynamic pool for good — and once more slots are stuck than the
    /// configured minimum, the pool stops shrinking back to it.
    /// Weigh all three readers before changing how this counter is maintained.
    pub active_requests: AtomicUsize,
    pub heartbeat: crate::php::heartbeat::WorkerHeartbeat,
    /// [`SERVING`] while the thread in this slot takes requests: from its
    /// first wait for one in worker mode, from its start in Traditional mode.
    /// Otherwise the `monotonic_us` stamp, never 0, of when it last stopped
    /// taking them — a worker-mode thread's start, or the end of its loop in
    /// either mode — or 0 for no thread, or one not yet attached to PHP.
    serve_state: AtomicU64,
    /// Kicks between loading `interrupt_flag_ptr` and finishing the write
    /// through it. `retire_interrupt` waits for this to reach zero before the
    /// worker frees the memory the pointer names.
    kicks_in_progress: AtomicUsize,
}

impl WorkerSlot {
    pub fn new() -> Self {
        Self {
            cancel_state: Mutex::new(None),
            interrupt_flag_ptr: AtomicPtr::new(std::ptr::null_mut()),
            active_requests: AtomicUsize::new(0),
            heartbeat: crate::php::heartbeat::WorkerHeartbeat::new(),
            serve_state: AtomicU64::new(0),
            kicks_in_progress: AtomicUsize::new(0),
        }
    }

    /// Record that the worker-mode thread in this slot started at `now_us`
    /// and is booting the application.
    pub fn begin_boot_at(&self, now_us: u64) {
        self.serve_state.store(now_us, Ordering::Relaxed);
    }

    /// Record that the worker in this slot takes requests.
    pub fn mark_serving(&self) {
        if self.serve_state.load(Ordering::Relaxed) != SERVING {
            self.serve_state.store(SERVING, Ordering::Relaxed);
        }
    }

    /// Record that the worker in this slot stopped taking requests at
    /// `now_us`. A stamp already there stays: the worker has been unable to
    /// take any since the earlier one.
    pub fn stop_serving_at(&self, now_us: u64) {
        if self.serve_state.load(Ordering::Relaxed) == SERVING {
            self.serve_state.store(now_us, Ordering::Relaxed);
        }
    }

    pub fn is_serving(&self) -> bool {
        self.serve_state.load(Ordering::Relaxed) == SERVING
    }

    /// Since when the thread in this slot has been unable to take requests,
    /// booting or ending; `None` while it serves, or with no thread in the
    /// slot.
    pub fn not_serving_since(&self) -> Option<u64> {
        match self.serve_state.load(Ordering::Relaxed) {
            0 | SERVING => None,
            since => Some(since),
        }
    }

    /// Whether the thread in this slot has been unable to take requests for
    /// longer than [`NOT_SERVING_GRACE_US`] at `now_us`.
    pub fn stuck_at(&self, now_us: u64) -> bool {
        self.not_serving_since()
            .is_some_and(|since| now_us.saturating_sub(since) > NOT_SERVING_GRACE_US)
    }

    /// Forget the slot's worker: the next one spawned into it records its own
    /// boot.
    pub fn clear_serving(&self) {
        self.serve_state.store(0, Ordering::Relaxed);
    }

    /// Raise vm_interrupt on this slot's worker, if it has published an
    /// address. The count brackets both the load and the write, so a worker
    /// in `retire_interrupt` either sees this kick in progress and waits for
    /// it, or has already unpublished the address and this kick loads null.
    /// Both sides use SeqCst: the argument needs the store of null and the
    /// increment ordered against each other's loads.
    pub(crate) fn kick(&self) {
        kick_through(&self.interrupt_flag_ptr, &self.kicks_in_progress);
    }

    /// Unpublish this slot's interrupt address and wait until no kick can
    /// still write through it. Called by the worker itself as its thread
    /// ends, before `ts_free_thread()` releases the memory the address names.
    pub fn retire_interrupt(&self) {
        retire_through(&self.interrupt_flag_ptr, &self.kicks_in_progress);
    }
}

impl Default for WorkerSlot {
    fn default() -> Self {
        Self::new()
    }
}

/// The `EG(vm_interrupt)` address of one async pool thread. The thread hands
/// it to every task it picks up, so an awaiter that gives up on a task can
/// break it out of a CPU-bound loop cross-thread. The awaiter (an HTTP worker,
/// or another pool thread for a nested task) can outlive the thread, which
/// frees the memory the address names with `ts_free_thread()` as it ends, so
/// the address is kicked and retired under the same protocol as a
/// `WorkerSlot`'s.
// Only the async pool and the await path use it, both behind the `php` feature.
#[cfg_attr(not(feature = "php"), allow(dead_code))]
pub struct InterruptTarget {
    addr: AtomicPtr<u8>,
    kicks_in_progress: AtomicUsize,
}

#[cfg_attr(not(feature = "php"), allow(dead_code))]
impl InterruptTarget {
    pub(crate) fn new() -> Self {
        Self {
            addr: AtomicPtr::new(std::ptr::null_mut()),
            kicks_in_progress: AtomicUsize::new(0),
        }
    }

    /// Publish the owning thread's `EG(vm_interrupt)` address. Called once, by
    /// that thread, before it hands this target to any task.
    pub(crate) fn publish(&self, addr: *mut u8) {
        self.addr.store(addr, Ordering::SeqCst);
    }

    /// Same contract as `WorkerSlot::kick`.
    pub(crate) fn kick(&self) {
        kick_through(&self.addr, &self.kicks_in_progress);
    }

    /// Same contract as `WorkerSlot::retire_interrupt`.
    pub(crate) fn retire(&self) {
        retire_through(&self.addr, &self.kicks_in_progress);
    }
}

fn kick_through(addr: &AtomicPtr<u8>, kicks_in_progress: &AtomicUsize) {
    kicks_in_progress.fetch_add(1, Ordering::SeqCst);
    raise_interrupt(addr.load(Ordering::SeqCst));
    kicks_in_progress.fetch_sub(1, Ordering::Release);
}

fn retire_through(addr: &AtomicPtr<u8>, kicks_in_progress: &AtomicUsize) {
    addr.store(std::ptr::null_mut(), Ordering::SeqCst);
    while kicks_in_progress.load(Ordering::SeqCst) != 0 {
        std::hint::spin_loop();
    }
}

pub static WORKERS: OnceLock<Vec<WorkerSlot>> = OnceLock::new();

/// Idempotent — only the first call populates the registry.
pub fn init_workers(count: usize) {
    let _ = WORKERS.get_or_init(|| (0..count).map(|_| WorkerSlot::new()).collect());
}

/// Cross-thread cancellation: set the reason on the request's state
/// (first writer wins) and, if a worker holds it, raise vm_interrupt
/// on that worker. Safe to call when no worker holds it: only the
/// reason is recorded; the worker will observe it on receive (B).
pub fn cancel_request(state: &std::sync::Arc<CancellationState>, reason: CancelReason) {
    if !state.set(reason) {
        return;
    }
    if let Some(workers) = WORKERS.get() {
        cancel_request_in(workers, state);
    }
}

/// Raise vm_interrupt on the worker in `workers` holding `state`. Returns
/// whether one did.
fn cancel_request_in(workers: &[WorkerSlot], state: &std::sync::Arc<CancellationState>) -> bool {
    for slot in workers.iter() {
        // Resolve the target's interrupt-flag pointer under the lock,
        // then DROP the guard before writing across threads. Holding
        // the Mutex during the cross-thread store would deadlock the
        // disconnect path if the worker panics and poisons it; the
        // Mutex's job is only to keep the Weak<>→Arc<> upgrade
        // race-free, not to serialise the interrupt write itself.
        // A poisoned slot is skipped: this runs in a connection's drop
        // guard, where a panic during another's unwind aborts the process.
        let matches = {
            let Ok(guard) = slot.cancel_state.lock() else {
                continue;
            };
            matches!(
                guard.as_ref().and_then(Weak::upgrade),
                Some(active) if std::sync::Arc::ptr_eq(&active, state)
            )
            // guard dropped here at end of scope
        };
        if !matches {
            continue;
        }
        slot.kick();
        return true;
    }
    false
}

/// Record that the worker-mode thread `worker_id` has started and is booting
/// the application; called by the thread itself, first thing.
pub fn begin_boot(worker_id: usize) {
    if let Some(slot) = WORKERS.get().and_then(|w| w.get(worker_id)) {
        slot.begin_boot_at(crate::php::heartbeat::monotonic_us());
    }
}

/// Record that worker `worker_id`'s loop has ended: it takes no request from
/// here on — through a Traditional thread's teardown, or the worker script's
/// code that runs on until it enters a serve loop again.
pub fn stop_serving(worker_id: usize) {
    if let Some(slot) = WORKERS.get().and_then(|w| w.get(worker_id)) {
        slot.stop_serving_at(crate::php::heartbeat::monotonic_us());
    }
}

/// Record that worker `worker_id` takes requests: see
/// [`WorkerSlot::mark_serving`].
pub fn mark_serving(worker_id: usize) {
    if let Some(slot) = WORKERS.get().and_then(|w| w.get(worker_id)) {
        slot.mark_serving();
    }
}

/// Register `state` as worker `worker_id`'s most recent in-flight request:
/// publish the Weak for targeted cancellation, count the request for the
/// drain broadcast kick, and stamp the busy heartbeat (capturing the thread
/// id once per worker). Paired with `end_request` at the request's terminal
/// cleanup — keep the two adjacent to any panic-capable code so the counter
/// cannot leak.
pub fn begin_request(worker_id: usize, state: &std::sync::Arc<CancellationState>) {
    if let Some(slot) = WORKERS.get().and_then(|w| w.get(worker_id)) {
        begin_on(slot, state);
    }
}

/// Worker-mode threads that have reached their serve loop, since the process
/// started. Only ever goes up, so a reader that kept an earlier value can tell
/// that some worker booted since.
static SERVE_LOOPS_ENTERED: AtomicU64 = AtomicU64::new(0);

thread_local! {
    static SERVE_LOOP_ENTERED_HERE: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

/// Note that this worker-mode thread has reached its serve loop. Counted once
/// per thread: a script can run more than one.
pub fn note_serve_loop_entered() {
    SERVE_LOOP_ENTERED_HERE.with(|here| {
        if !here.replace(true) {
            SERVE_LOOPS_ENTERED.fetch_add(1, Ordering::Relaxed);
        }
    });
}

/// Whether this thread has reached a serve loop, by [`note_serve_loop_entered`].
pub fn serve_loop_entered_here() -> bool {
    SERVE_LOOP_ENTERED_HERE.with(|here| here.get())
}

/// How many worker-mode threads have reached their serve loop so far.
pub fn serve_loops_entered() -> u64 {
    SERVE_LOOPS_ENTERED.load(Ordering::Relaxed)
}

thread_local! {
    /// The requests in flight on this worker thread, oldest first: each one's
    /// start stamp, keyed by its cancellation state. Worker mode runs many at
    /// once on one thread, and the slot's stamp names the oldest of them —
    /// the one the supervisor has to see age, however many start and end
    /// beside it.
    static LIVE: std::cell::RefCell<Vec<(usize, u64)>> = const { std::cell::RefCell::new(Vec::new()) };
}

fn request_key(state: &std::sync::Arc<CancellationState>) -> usize {
    std::sync::Arc::as_ptr(state) as usize
}

fn begin_on(slot: &WorkerSlot, state: &std::sync::Arc<CancellationState>) {
    // Poison-tolerant, like every other slot-lock site: a worker that panicked
    // under its own slot lock must not turn every subsequent request on the
    // recycled slot into a second panic. Losing the Weak only costs targeted
    // cancellation; the counter and the broadcast kick still work.
    if let Ok(mut guard) = slot.cancel_state.lock() {
        *guard = Some(std::sync::Arc::downgrade(state));
    }
    slot.active_requests.fetch_add(1, Ordering::AcqRel);
    let started = crate::php::heartbeat::monotonic_us();
    let oldest = LIVE.with(|live| {
        let mut live = live.borrow_mut();
        live.push((request_key(state), started));
        live[0].1
    });
    slot.heartbeat
        .request_start_us
        .store(oldest, Ordering::Relaxed);
    if slot.heartbeat.tid.load(Ordering::Relaxed) == 0 {
        let tid = crate::php::heartbeat::current_tid();
        if tid != 0 {
            slot.heartbeat.tid.store(tid, Ordering::Relaxed);
        }
    }
}

/// Terminal cleanup for one request on `worker_id`, the one `state` names:
/// drop the slot's Weak (so a stale `cancel_request()` walking the registry
/// can't match a finished request), decrement the in-flight counter, and move
/// the busy heartbeat to the oldest request still in flight, or to idle.
pub fn end_request(worker_id: usize, state: Option<&std::sync::Arc<CancellationState>>) {
    if let Some(slot) = WORKERS.get().and_then(|w| w.get(worker_id)) {
        end_on(slot, state);
    }
}

fn end_on(slot: &WorkerSlot, state: Option<&std::sync::Arc<CancellationState>>) {
    if let Ok(mut guard) = slot.cancel_state.lock() {
        *guard = None;
    }
    // Saturating decrement: `end_worker_script` zeroes the counter as the
    // worker script returns, and a request its serve loop left behind can
    // still end after that; an unchecked fetch_sub would wrap to usize::MAX
    // and mark the slot busy forever.
    let _ = slot
        .active_requests
        .fetch_update(Ordering::AcqRel, Ordering::Acquire, |n| n.checked_sub(1));
    // Without its state the ending request cannot be named; the newest is
    // dropped instead, which keeps the list as long as the count.
    let oldest = LIVE.with(|live| {
        let mut live = live.borrow_mut();
        let ending = state
            .and_then(|st| live.iter().position(|&(key, _)| key == request_key(st)))
            .or_else(|| live.len().checked_sub(1));
        if let Some(pos) = ending {
            live.remove(pos);
        }
        live.first().map_or(0, |&(_, started)| started)
    });
    slot.heartbeat
        .request_start_us
        .store(oldest, Ordering::Relaxed);
}

/// Called by worker `worker_id`'s own thread once its worker script has
/// returned, for any exit: no request is left on it, and it takes no more —
/// stamped here if the serve loop left by a bailout, which skips the loop's
/// own end.
/// A serve loop that ends without ending its fibers one by one would
/// otherwise leave the slot counted busy, and the supervisor reading it,
/// through the worker's whole teardown — shutdown functions and destructors
/// included.
pub fn end_worker_script(worker_id: usize) {
    if let Some(slot) = WORKERS.get().and_then(|w| w.get(worker_id)) {
        end_script_on(slot);
    }
}

fn end_script_on(slot: &WorkerSlot) {
    LIVE.with(|live| live.borrow_mut().clear());
    if let Ok(mut guard) = slot.cancel_state.lock() {
        *guard = None;
    }
    slot.active_requests.store(0, Ordering::Release);
    slot.heartbeat.request_start_us.store(0, Ordering::Relaxed);
    slot.stop_serving_at(crate::php::heartbeat::monotonic_us());
}

/// Worker threads with at least one request in flight — the live source for
/// `oxphp_busy_workers`, and by subtraction for `oxphp_workers_idle`.
///
/// Read from the registry rather than maintained as its own counter, because
/// the registry is the only place that already knows when a *worker* has the
/// request: `begin_request` runs once the worker owns it (past the 499
/// fast path in traditional mode, at pickup in worker mode) and `end_request`
/// at its terminal cleanup, in both modes. Counting at dispatch instead — the
/// obvious place, since that is where the request leaves the connection task —
/// counts everything sitting in the queue as well, which is how a gauge named
/// for worker threads came to read in the hundreds against a pool of seven.
///
/// Slots, not requests: worker mode multiplexes many request fibers onto one
/// thread, so summing `active_requests` would again exceed the thread count.
/// Deriving it at read time also means there is no decrement to miss.
///
/// One inaccuracy is inherited from the counter: a serve loop that ends
/// abnormally leaves `active_requests` positive until its worker script
/// returns, so the gauge can read one high for that window. Bounded and
/// self-healing, unlike a missed decrement.
pub fn busy_workers() -> usize {
    WORKERS.get().map_or(0, |workers| {
        workers
            .iter()
            .filter(|slot| slot.active_requests.load(Ordering::Relaxed) > 0)
            .count()
    })
}

/// Raise Zend's `vm_interrupt` at `interrupt_addr` (a worker's
/// `&EG(vm_interrupt)` byte, published in its slot or, for an async pool
/// thread, in its `InterruptTarget`). No-op on null.
fn raise_interrupt(interrupt_addr: *mut u8) {
    if interrupt_addr.is_null() {
        return;
    }
    // SAFETY: cross-thread Zend interrupt pattern. Routed through the bridge
    // so the underlying `zend_atomic_bool` is mutated via
    // `zend_atomic_bool_store_ex`, not aliased as a plain `uint8_t*`. The
    // byte lives until its thread calls `ts_free_thread()`, which it does
    // only after `retire_through` has waited out every kick.
    unsafe {
        crate::bridge::ffi::oxphp_bridge_request_interrupt_at(
            interrupt_addr as *mut std::os::raw::c_void,
        );
    }
}

/// Deadline-phase shutdown: latch the bridge's hard-drain flag, then
/// broadcast `reason` + a vm_interrupt kick to every busy worker. The flag
/// must be latched first — the kick lands in whatever request each worker is
/// actually executing, and the interrupt handler self-cancels it only when it
/// observes the hard-drain phase (under fiber multiplexing the registry slot
/// cannot name the running request, so no per-request reason reaches it).
pub fn hard_cancel_all(reason: CancelReason) {
    unsafe { crate::bridge::ffi::oxphp_bridge_set_drain_hard() };
    cancel_all(reason);
}

/// Broadcast cancellation to every worker with requests in flight: set
/// `reason` on the request each slot still names (best effort — under fiber
/// multiplexing that is only the most recently prepared one) and raise
/// vm_interrupt on every worker whose `active_requests` counter is nonzero.
///
/// Works directly on each slot instead of delegating to `cancel_request`
/// (which rescans the whole registry per call): O(workers) rather than
/// O(workers^2), and it never locks another slot's mutex. That is what makes
/// it genuinely poison-tolerant — a worker that panicked while holding its
/// slot lock causes only that slot's state write to be skipped (it still
/// gets the kick); it cannot turn the drain path into a second panic. That
/// matters because this runs in the unawaited SIGTERM task, where a panic
/// would silently abort the whole drain.
fn cancel_all(reason: CancelReason) {
    if let Some(workers) = WORKERS.get() {
        cancel_all_in(workers, reason);
    }
}

fn cancel_all_in(workers: &[WorkerSlot], reason: CancelReason) {
    for slot in workers.iter() {
        // A poisoned slot is skipped, never unwrapped. The guard is dropped
        // before the cross-thread interrupt write (same discipline as
        // `cancel_request`).
        if let Ok(guard) = slot.cancel_state.lock() {
            if let Some(state) = guard.as_ref().and_then(Weak::upgrade) {
                state.set(reason);
            }
        }
        // Kick every worker with work in flight, whether or not its slot
        // still names a live request: the interrupt handler reads the
        // per-fiber cell (or self-cancels in the hard-drain phase), not the
        // registry. `kick` keeps the raw write sound — see the field's doc
        // comment.
        if slot.active_requests.load(Ordering::Acquire) > 0 {
            slot.kick();
        }
    }
}

/// Sum of in-flight requests across every worker slot — the drain loop's
/// second gate, next to live connections. A request that ended its response
/// early via `oxphp_finish_request()` drops its connection while its
/// background work keeps running on the worker, so gating the drain on
/// connections alone lets it exit before the deadline ever applies to that
/// work.
///
/// 0 when nothing counts requests: the stub executor never calls
/// `begin_request`, so every slot stays at zero. The `WORKERS` guard is for
/// callers that run before `init_workers` — unit tests and the one-shot CLI
/// path — not for any server mode, where `main` initializes the registry
/// unconditionally.
pub fn total_in_flight() -> usize {
    WORKERS
        .get()
        .map_or(0, |workers| total_in_flight_in(workers))
}

fn total_in_flight_in(workers: &[WorkerSlot]) -> usize {
    workers
        .iter()
        .map(|slot| slot.active_requests.load(Ordering::Acquire))
        .sum()
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Arc;

    #[test]
    fn total_in_flight_sums_every_slot() {
        // Local Vec — the process-global WORKERS is shared with the other
        // tests in this binary.
        let workers: Vec<WorkerSlot> = (0..3).map(|_| WorkerSlot::new()).collect();
        assert_eq!(total_in_flight_in(&workers), 0);

        workers[0].active_requests.store(2, Ordering::Release);
        workers[2].active_requests.store(1, Ordering::Release);
        assert_eq!(total_in_flight_in(&workers), 3);
    }

    #[test]
    fn init_is_idempotent() {
        init_workers(4);
        init_workers(8); // ignored — first call wins
        assert_eq!(WORKERS.get().unwrap().len(), 4);
    }

    #[test]
    fn cancel_with_no_active_worker_records_reason() {
        let state = Arc::new(CancellationState::new());
        cancel_request(&state, CancelReason::ClientAbort);
        assert_eq!(state.get(), CancelReason::ClientAbort);
    }

    #[test]
    fn second_cancel_is_noop() {
        let state = Arc::new(CancellationState::new());
        cancel_request(&state, CancelReason::ClientAbort);
        cancel_request(&state, CancelReason::Timeout);
        assert_eq!(state.get(), CancelReason::ClientAbort);
    }

    #[test]
    fn cancel_all_marks_every_registered_state_shutdown() {
        // On graceful shutdown the server must broadcast `Shutdown` to every
        // registered in-flight request, not just the one worker whose slot
        // happens to be targeted. Register a fresh CancellationState into
        // every worker slot, fire cancel_all(Shutdown), and require each
        // state to observe it.
        init_workers(4);
        let slots = WORKERS.get().unwrap();
        let states: Vec<Arc<CancellationState>> = slots
            .iter()
            .map(|_| Arc::new(CancellationState::new()))
            .collect();
        for (slot, state) in slots.iter().zip(&states) {
            *slot.cancel_state.lock().unwrap() = Some(Arc::downgrade(state));
        }

        cancel_all(CancelReason::Shutdown);

        for state in &states {
            assert_eq!(state.get(), CancelReason::Shutdown);
        }

        // Reset the process-global slots we borrowed, so a later test in this
        // binary does not observe stale Weak references from this one.
        for slot in slots.iter() {
            *slot.cancel_state.lock().unwrap() = None;
        }
    }

    #[test]
    fn cancel_all_tolerates_a_poisoned_slot() {
        // A worker that panics while holding its slot lock poisons that slot.
        // The drain broadcast must skip it and still cancel the healthy slots,
        // never re-panic — it runs in the unawaited SIGTERM task, where a
        // panic would silently abort the whole drain. Uses a local Vec so a
        // poisoned mutex cannot leak into the process-global WORKERS shared by
        // the other tests in this binary.
        let workers: Vec<WorkerSlot> = (0..3).map(|_| WorkerSlot::new()).collect();

        // Poison slot 0.
        let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            let _g = workers[0].cancel_state.lock().unwrap();
            panic!("simulate worker panic under the slot lock");
        }));
        assert!(
            workers[0].cancel_state.lock().is_err(),
            "slot 0 should be poisoned"
        );

        // Healthy in-flight request in slot 2. The poisoned slot also claims
        // in-flight work with no published interrupt address — the kick path
        // must tolerate both (skip the null pointer, never unwrap the lock).
        workers[0].active_requests.store(1, Ordering::Release);
        let state = Arc::new(CancellationState::new());
        *workers[2].cancel_state.lock().unwrap() = Some(Arc::downgrade(&state));
        workers[2].active_requests.store(1, Ordering::Release);

        // Must not panic, and must still cancel the healthy request.
        cancel_all_in(&workers, CancelReason::Shutdown);
        assert_eq!(state.get(), CancelReason::Shutdown);
    }

    #[test]
    fn cancel_request_passes_over_a_poisoned_slot() {
        // The only caller is a connection's drop guard, which can run while
        // another panic unwinds: a second panic there aborts the process.
        let workers: Vec<WorkerSlot> = (0..3).map(|_| WorkerSlot::new()).collect();
        let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            let _g = workers[0].cancel_state.lock().unwrap();
            panic!("simulate worker panic under the slot lock");
        }));
        assert!(workers[0].cancel_state.lock().is_err());

        let state = Arc::new(CancellationState::new());
        *workers[2].cancel_state.lock().unwrap() = Some(Arc::downgrade(&state));

        assert!(
            cancel_request_in(&workers, &state),
            "the worker past the poisoned slot holds the request and is kicked"
        );
    }

    #[test]
    fn the_slot_s_stamp_is_its_oldest_request_in_flight() {
        // Worker mode multiplexes requests on one thread. A request parked for
        // an hour must keep its age while others start and end beside it, or
        // the supervisor never sees it pass the stuck threshold.
        let slot = WorkerSlot::new();
        let stamp = || slot.heartbeat.request_start_us.load(Ordering::Relaxed);
        let (a, b, c) = (
            Arc::new(CancellationState::new()),
            Arc::new(CancellationState::new()),
            Arc::new(CancellationState::new()),
        );

        begin_on(&slot, &a);
        let a_started = stamp();
        assert_ne!(a_started, 0);
        std::thread::sleep(std::time::Duration::from_millis(2));
        begin_on(&slot, &b);
        assert_eq!(
            stamp(),
            a_started,
            "a newer request does not make the slot younger"
        );
        end_on(&slot, Some(&b));
        assert_eq!(
            stamp(),
            a_started,
            "nor does one ending while the old one runs"
        );

        std::thread::sleep(std::time::Duration::from_millis(2));
        begin_on(&slot, &c);
        end_on(&slot, Some(&a));
        assert!(
            stamp() > a_started,
            "with the oldest gone the slot reads its next oldest"
        );
        end_on(&slot, Some(&c));
        assert_eq!(stamp(), 0, "and idle once the last has ended");
        assert_eq!(slot.active_requests.load(Ordering::Relaxed), 0);
    }

    #[test]
    fn a_worker_is_not_serving_since_its_serve_loop_ended() {
        // Application teardown placed after `oxphp_worker()` runs once the
        // loop has ended and before the script returns; the worker takes no
        // requests through it, and the grace runs from the loop's end.
        let slot = WorkerSlot::new();
        slot.begin_boot_at(10);
        slot.mark_serving();
        slot.stop_serving_at(20);
        slot.stop_serving_at(30);
        assert_eq!(
            slot.not_serving_since(),
            Some(20),
            "the loop's end, not the script's"
        );
        assert!(!slot.stuck_at(20 + NOT_SERVING_GRACE_US));
        assert!(slot.stuck_at(21 + NOT_SERVING_GRACE_US));

        let never_served = WorkerSlot::new();
        never_served.begin_boot_at(10);
        never_served.stop_serving_at(30);
        assert_eq!(
            never_served.not_serving_since(),
            Some(10),
            "a script that returns without serving has been unable to since its boot"
        );
    }

    #[test]
    fn a_worker_whose_script_returned_is_neither_busy_nor_idle() {
        let slot = WorkerSlot::new();
        slot.mark_serving();
        let (a, b) = (
            Arc::new(CancellationState::new()),
            Arc::new(CancellationState::new()),
        );
        begin_on(&slot, &a);
        begin_on(&slot, &b);

        end_script_on(&slot);
        assert_eq!(slot.active_requests.load(Ordering::Relaxed), 0);
        assert_eq!(slot.heartbeat.request_start_us.load(Ordering::Relaxed), 0);
        assert!(!slot.is_serving(), "it takes no more requests");
        assert!(
            slot.not_serving_since().is_some(),
            "and since when is recorded, for the supervisor's grace"
        );
        assert!(slot.cancel_state.lock().unwrap().is_none());

        // A request the loop left behind and that ends late finds nothing to
        // undo, and the next request on the thread is the oldest again.
        end_on(&slot, Some(&a));
        assert_eq!(slot.active_requests.load(Ordering::Relaxed), 0);
        let c = Arc::new(CancellationState::new());
        begin_on(&slot, &c);
        let started = slot.heartbeat.request_start_us.load(Ordering::Relaxed);
        end_on(&slot, Some(&c));
        assert_ne!(started, 0);
        assert_eq!(slot.heartbeat.request_start_us.load(Ordering::Relaxed), 0);
    }

    #[test]
    fn retire_interrupt_waits_out_a_kick_in_progress() {
        // The worker frees the memory its published address names right after
        // retire_interrupt returns, so a kick that loaded the address before it
        // was withdrawn must be allowed to finish first. The kick is held open
        // here by its counter alone: a real one would write through a live
        // `EG(vm_interrupt)`, which this binary does not have.
        let slot = Arc::new(WorkerSlot::new());
        let mut flag = 0u8;
        slot.interrupt_flag_ptr
            .store(&mut flag as *mut u8, Ordering::SeqCst);
        slot.kicks_in_progress.fetch_add(1, Ordering::SeqCst);

        let retiring = {
            let slot = Arc::clone(&slot);
            std::thread::spawn(move || slot.retire_interrupt())
        };
        std::thread::sleep(std::time::Duration::from_millis(50));
        assert!(
            !retiring.is_finished(),
            "retire_interrupt returned with a kick still in progress"
        );
        assert!(
            slot.interrupt_flag_ptr.load(Ordering::SeqCst).is_null(),
            "the address must be withdrawn before the wait, so no new kick can load it"
        );

        slot.kicks_in_progress.fetch_sub(1, Ordering::SeqCst);
        retiring.join().unwrap();
    }

    #[test]
    fn interrupt_target_retire_waits_out_a_kick_in_progress() {
        // An async pool thread frees the memory its target names right after
        // retire returns, while an awaiter on another thread may be kicking it.
        // Covers the retire side only: the kick's increment-before-load order
        // needs a controlled interleaving, which no test here has.
        let target = Arc::new(InterruptTarget::new());
        let mut flag = 0u8;
        target.publish(&mut flag as *mut u8);
        target.kicks_in_progress.fetch_add(1, Ordering::SeqCst);

        let retiring = {
            let target = Arc::clone(&target);
            std::thread::spawn(move || target.retire())
        };
        std::thread::sleep(std::time::Duration::from_millis(50));
        assert!(
            !retiring.is_finished(),
            "retire returned with a kick still in progress"
        );
        assert!(
            target.addr.load(Ordering::SeqCst).is_null(),
            "the address must be withdrawn before the wait, so no new kick can load it"
        );

        target.kicks_in_progress.fetch_sub(1, Ordering::SeqCst);
        retiring.join().unwrap();
    }
}
