//! Per-second supervisor that scans WorkerHeartbeats and emits
//! observability metrics. No automatic intervention — D only sees;
//! operators react to the metrics.

#[derive(Copy, Clone, Debug, Eq, PartialEq)]
pub enum StuckKind {
    Io,
    CCall,
    Cpu,
}

impl StuckKind {
    pub fn label(&self) -> &'static str {
        match self {
            StuckKind::Io => "io",
            StuckKind::CCall => "c_call",
            StuckKind::Cpu => "cpu",
        }
    }
}

/// `tick_delta` counts the interrupts the worker's VM answered since the
/// previous scan, each scan raising one (see `Supervisor::scan_slot`). The VM
/// answers where it would notice `max_execution_time` — at a loop's back edge,
/// or when an internal call returns — so a thread inside a single C call does
/// not, unless that call invokes a callable: a PHP one answers as it starts
/// running, an internal one when it returns (`usort($a, 'strcmp')` reads as
/// `cpu`).
///
/// `cpu_delta == 0` → stuck on syscall/lock (`io`).
/// `cpu_delta > 0 && tick_delta == 0` → inside C code (`c_call`).
/// `cpu_delta > 0 && tick_delta > 0` → PHP code running (`cpu`).
pub fn classify(cpu_delta: u64, tick_delta: u64) -> StuckKind {
    if cpu_delta == 0 {
        StuckKind::Io
    } else if tick_delta == 0 {
        StuckKind::CCall
    } else {
        StuckKind::Cpu
    }
}

/// Reads cumulative thread CPU time in microseconds. Linux-only in
/// production; Darwin returns None and the supervisor falls back to
/// `kind=Io` classification (Darwin is dev-only — see Cargo features).
pub fn read_thread_cpu_us(tid: u64) -> Option<u64> {
    if tid == 0 {
        return None;
    }
    #[cfg(target_os = "linux")]
    {
        // Uncached fallback used only by tests / non-supervisor callers.
        // The supervisor's hot path uses `CpuStatCache` to keep per-slot
        // fds open across scans (see `Supervisor::scan_once_at`).
        read_thread_cpu_us_linux_uncached(tid)
    }
    #[cfg(not(target_os = "linux"))]
    {
        let _ = tid;
        None
    }
}

#[cfg(target_os = "linux")]
fn parse_cpu_us_from_stat(buf: &str) -> Option<u64> {
    // Format: "<pid> (<comm>) <state> <ppid> ...". `<comm>` may
    // contain spaces and parens, so locate the rightmost ')'.
    let close = buf.rfind(')')?;
    // After `') '` come state, ppid, pgrp, session, tty_nr, tpgid,
    // flags, minflt, cminflt, majflt, cmajflt, utime, stime, ...
    let after = &buf[close + 2..];
    let mut fields = after.split_whitespace();
    for _ in 0..11 {
        fields.next()?;
    }
    let utime: u64 = fields.next()?.parse().ok()?;
    let stime: u64 = fields.next()?.parse().ok()?;
    let ticks_per_sec = unsafe { libc::sysconf(libc::_SC_CLK_TCK) } as u64;
    if ticks_per_sec == 0 {
        return None;
    }
    Some((utime + stime) * 1_000_000 / ticks_per_sec)
}

#[cfg(target_os = "linux")]
fn read_thread_cpu_us_linux_uncached(tid: u64) -> Option<u64> {
    use std::io::Read;
    let path = format!("/proc/self/task/{}/stat", tid);
    let mut buf = String::with_capacity(512);
    std::fs::File::open(&path)
        .ok()?
        .read_to_string(&mut buf)
        .ok()?;
    parse_cpu_us_from_stat(&buf)
}

/// Per-slot fd cache for `/proc/self/task/<tid>/stat`. The supervisor
/// thread is the only reader; one cache instance lives for the
/// supervisor's lifetime. Open is a syscall (~few μs); on a 1 Hz scan
/// across N stuck workers, the cache amortises that to one open per
/// `(slot, tid)` pair. When tid changes (worker respawn), the cached
/// fd is replaced.
#[cfg(target_os = "linux")]
struct CpuStatCache {
    slots: Vec<Option<(u64, std::fs::File)>>,
}

#[cfg(target_os = "linux")]
impl CpuStatCache {
    fn new() -> Self {
        Self { slots: Vec::new() }
    }

    fn read(&mut self, slot_id: usize, tid: u64) -> Option<u64> {
        if tid == 0 {
            return None;
        }
        if slot_id >= self.slots.len() {
            self.slots.resize_with(slot_id + 1, || None);
        }
        let entry = &mut self.slots[slot_id];
        if entry.as_ref().map(|(t, _)| *t) != Some(tid) {
            // Either uncached or tid changed (worker respawn).
            let path = format!("/proc/self/task/{}/stat", tid);
            match std::fs::File::open(&path) {
                Ok(f) => *entry = Some((tid, f)),
                Err(_) => {
                    *entry = None;
                    return None;
                }
            }
        }
        let (_, file) = entry.as_mut()?;
        // /proc files re-evaluate on every read; rewind to start before
        // reading. If seek/read fails, drop the cache so the next scan
        // re-opens.
        use std::io::{Read, Seek, SeekFrom};
        if file.seek(SeekFrom::Start(0)).is_err() {
            *entry = None;
            return None;
        }
        let mut buf = String::with_capacity(512);
        if file.read_to_string(&mut buf).is_err() {
            *entry = None;
            return None;
        }
        parse_cpu_us_from_stat(&buf)
    }
}

use std::sync::Arc;
use std::time::{Duration, Instant};

use crate::metrics::{Metrics, OverloadRefusals};
use crate::php::heartbeat::monotonic_us;
use crate::php::worker_registry::{WorkerSlot, WORKERS};

const DEFAULT_SCAN_PERIOD: Duration = Duration::from_secs(1);
const DEFAULT_STUCK_THRESHOLD_US: u64 = 60 * 1_000_000;

/// Scans a stall keeps quiet between repeats. At the default one-second scan
/// period that is one line a minute — often enough that a wedge which started
/// hours ago is still saying so in the last page of the log, rare enough that
/// it does not bury the traffic around it.
///
/// It is also how long readiness waits before reporting the wedge, since the
/// flag goes up on the first repeat rather than on the first confirmation.
/// Retuning this for log noise retunes that too, and the delay is quoted as
/// "a minute" in the metric's HELP text and in the operations documentation.
const STALL_REPEAT_SCANS: u64 = 60;

/// Scans without the stall shape before an announced state is dropped.
///
/// The state's other exit — a worker getting a request through — cannot be
/// reached from outside once readiness carries the flag: the 503 is exactly
/// what stops requests arriving. Anything the watch got wrong would therefore
/// stay wrong for the life of the process, and the rule reads counters, not
/// the workers themselves: a reading can be wrong. Dropping the state after a
/// minute in which the pool has not looked wedged gives it a way back that
/// needs no traffic.
///
/// It cannot release a pool that is actually wedged. The shape needs work
/// waiting, and the queue of a pool nothing is draining does not empty:
/// requests leave it only when a worker takes one.
const STALL_CLEAR_SCANS: u64 = 60;

/// Scans a shedding episode keeps quiet between repeats.
///
/// One line a minute at the default scan period, chosen for the same reason
/// [`STALL_REPEAT_SCANS`] is: an episode that began hours ago is still saying
/// so in the last page of the log, without burying the traffic around it. An
/// entry line alone would not do that — an operator running `docker logs`
/// during a long incident would find the only mention of it scrolled away.
const SHED_REPEAT_SCANS: u64 = 60;

/// Scans without a single refusal before an episode is called over.
///
/// Not one. Shedding is bursty: a pool sitting at its capacity refuses in one
/// scan, gets a batch through in the next and refuses again in the third, so
/// ending the episode at the first quiet scan would write a pair of lines per
/// burst — the per-request flood this is written to avoid, arrived at by
/// another route. A minute of quiet coalesces such a run into one entry and
/// one exit, and bounds the worst case at two lines a minute.
///
/// It delays the closing line by that minute, which is the price and is worth
/// it: nothing acts on that line, and the duration it carries is measured to
/// the last refusal, so the wait does not distort what it reports.
const SHED_CLEAR_SCANS: u64 = 60;

/// Consecutive stalled scans before the state is announced.
///
/// One is not enough. A request occupies the queue for the microseconds
/// between admission and pickup, so a scan can land on a queue of one with no
/// worker yet marked busy and nothing completed in that second, on a server
/// that is perfectly healthy and merely quiet. A wedge, by contrast, is still
/// there on the next scan and every scan after it, so a second look costs one
/// second of delay and removes the whole class of sampling artefacts.
const STALL_CONFIRM_SCANS: u64 = 2;

/// One scan's reading of the pool, as [`StallWatch`] wants it.
///
/// A struct rather than four positional arguments because two of them are
/// counts of requests and two are counts of workers, and at a call site the
/// compiler would not notice them being swapped.
#[derive(Copy, Clone, Debug)]
pub struct PoolScan {
    /// Requests admitted to the queue and not yet picked up by a worker.
    pub queue_depth: usize,
    /// Cumulative overload refusals.
    pub refused_total: u64,
    /// Cumulative work the pool has got through — see
    /// [`Metrics::pool_progress_total`](crate::metrics::Metrics::pool_progress_total).
    pub progress_total: u64,
    /// Workers waiting on the queue with nothing in flight, and those that
    /// have been booting or ending for longer than the grace.
    pub idle_workers: usize,
}

/// What the admission-stall watch has to say about the scan just taken.
#[derive(Copy, Clone, Debug, Eq, PartialEq)]
pub enum StallTransition {
    /// Nothing worth a line.
    Quiet,
    /// The pool has just started refusing work it has workers for.
    Entered,
    /// It is still doing that, and enough scans have passed to say so again.
    Persisting,
    /// It served a request again.
    Recovered,
    /// It stopped looking wedged without having served anything: the work that
    /// was waiting is no longer waiting, so whatever produced the shape has
    /// passed.
    Subsided,
}

/// Watches for the one state the pool's own metrics each read as healthy: work
/// waiting for a worker while every worker sits idle and nothing completes.
///
/// Each signal is ordinary on its own — a queue has requests in it, workers
/// have headroom, no completions means no traffic — and no existing series
/// pairs them, so the contradiction had to be assembled by hand from a scrape.
/// Held together it is not a load level but a fault: work is waiting, the pool
/// has room, and none of it is getting through.
///
/// Waiting work is counted two ways because the fault presents in two phases.
/// It starts as a queue that nobody is draining, which refuses nothing at all —
/// arrivals are still admitted, they simply pile up. Only once the queue is
/// full does admission start refusing, which is the phase an operator is most
/// likely to see and the one that has a counter. Watching refusals alone would
/// stay silent through the whole first phase, and on a server with modest
/// traffic that phase can last for hours.
///
/// Deliberately a pure state machine over totals: no clock, no logging, no
/// registry. The caller supplies the reading, which is what makes the rule
/// testable without a wedged server to hand.
#[derive(Default)]
pub struct StallWatch {
    /// The first scan has no window behind it — its deltas would be the
    /// server's whole history.
    seeded: bool,
    prev_refused: u64,
    prev_progress: u64,
    /// Scans spent in the stalled state. Cleared by the pool making progress,
    /// and by a non-stalled scan while still below the confirmation threshold;
    /// a lull after the state was announced is neither progress nor a stall
    /// and leaves it standing, which is what keeps a wedged pool with no
    /// traffic on it from reading as recovered.
    stalled_scans: u64,
    /// Consecutive scans since the state was announced in which the pool has
    /// not looked wedged. The state's own exit needs a completed request, and
    /// nothing guarantees one arrives — see [`STALL_CLEAR_SCANS`].
    quiet_scans: u64,
}

impl StallWatch {
    /// Fold one scan into the watch.
    pub fn observe(&mut self, scan: PoolScan) -> StallTransition {
        let refused_delta = scan.refused_total.saturating_sub(self.prev_refused);
        let progress_delta = scan.progress_total.saturating_sub(self.prev_progress);
        self.prev_refused = scan.refused_total;
        self.prev_progress = scan.progress_total;

        if !self.seeded {
            self.seeded = true;
            return StallTransition::Quiet;
        }

        let work_waiting = scan.queue_depth > 0 || refused_delta > 0;
        if work_waiting && progress_delta == 0 && scan.idle_workers > 0 {
            self.stalled_scans += 1;
            self.quiet_scans = 0;
            return match self.stalled_scans {
                n if n < STALL_CONFIRM_SCANS => StallTransition::Quiet,
                n if n == STALL_CONFIRM_SCANS => StallTransition::Entered,
                n if (n - STALL_CONFIRM_SCANS).is_multiple_of(STALL_REPEAT_SCANS) => {
                    StallTransition::Persisting
                }
                _ => StallTransition::Quiet,
            };
        }

        // Below the confirmation threshold nothing was ever said, so there is
        // nothing to take back: drop the count and stay quiet.
        if self.stalled_scans < STALL_CONFIRM_SCANS {
            self.stalled_scans = 0;
            self.quiet_scans = 0;
            return StallTransition::Quiet;
        }

        // Past it, leaving the state takes a worker actually getting through a
        // request rather than merely a scan with nothing waiting. A wedged pool with no
        // traffic on it has an empty queue and refuses nothing, so treating
        // quiet as recovery would clear the state on the first lull and
        // re-announce it on the next arrival — reporting the traffic pattern
        // rather than the fault.
        if progress_delta > 0 {
            self.stalled_scans = 0;
            self.quiet_scans = 0;
            return StallTransition::Recovered;
        }

        // Which leaves the pool that is not getting through anything and no
        // longer has anything waiting either. That is not recovery, and for a
        // wedge it does not happen: the queue empties only as workers take
        // requests off it, so one nothing is draining stays full. What it is,
        // is the way out for a reading that was wrong, or for a pool whose
        // backlog expired unserved. Sitting in the
        // state costs an instance its place in rotation, and the exit above is
        // one the 503 itself prevents anything from reaching.
        self.quiet_scans += 1;
        if self.quiet_scans >= STALL_CLEAR_SCANS {
            self.stalled_scans = 0;
            self.quiet_scans = 0;
            return StallTransition::Subsided;
        }

        StallTransition::Quiet
    }
}

/// What the shedding watch has to say about the scan just taken.
///
/// The numbers travel on the variants rather than through accessors on the
/// watch: the episode's totals are reset by the very scan that ends it, so a
/// caller reading them afterwards would read the next episode's zeroes.
#[derive(Copy, Clone, Debug, Eq, PartialEq)]
pub enum ShedTransition {
    /// Nothing worth a line.
    Quiet,
    /// The server has begun refusing requests for overload.
    Started {
        /// Refused during this scan.
        refused: OverloadRefusals,
    },
    /// It is still doing that, and enough scans have passed to say so again.
    Persisting {
        /// Refused during this scan.
        refused: OverloadRefusals,
        /// Refused since the episode began, this scan included.
        episode_refused: OverloadRefusals,
    },
    /// Nothing has been refused for long enough to call the episode over.
    Stopped {
        /// Refused over the whole episode.
        episode_refused: OverloadRefusals,
        /// From the first refusal to the last, so the quiet minute that proves
        /// the episode over is not counted as part of it.
        duration: Duration,
    },
}

/// One shedding episode as it is being lived through.
struct ShedEpisode {
    /// Refused since it began.
    refused: OverloadRefusals,
    /// Scans since it began, counting the one that began it.
    scans: u64,
    /// `scans` as it stood when a line was last written about this episode.
    reported_at_scan: u64,
    /// Scans at the end of `scans` in which nothing at all was refused.
    quiet_scans: u64,
    started_at: Instant,
    last_shed_at: Instant,
}

/// Watches the one thing a server under overload does that leaves no trace in
/// the log: refuse requests.
///
/// Every refusal is counted — `oxphp_admission_refused_total` breaks them down
/// by reason — and counting them is what an alert reads. A log is read by
/// somebody who is already looking, during the incident, and what they need
/// from it is the moment: a server shedding a fifth of its traffic wrote
/// nothing at all, so the log of an overloaded instance and the log of an idle
/// one were the same log. Per-request logging is not the answer at these rates
/// — the line would become the outage — so the episode is what gets reported:
/// once when it begins, about once a minute while it lasts, once when it ends.
///
/// Like [`StallWatch`], a state machine over totals: the caller supplies the
/// reading, which is what makes the rule testable without an overloaded server
/// to hand. The two [`Instant`]s exist only to put a duration on the closing
/// line — no decision here is taken on a clock, so every transition is
/// reproducible from a sequence of counter readings alone.
#[derive(Default)]
pub struct ShedWatch {
    /// Deliberately starts at zero rather than at the first reading taken.
    ///
    /// A watch that spends its first scan seeding would be protecting against
    /// history the counter cannot hold: it is folded only on the scans that
    /// have a queue to describe, a refusal cannot be counted before the queue
    /// exists, and both are born with the process. So the first fold's delta
    /// is everything shed since the queue appeared, which is an episode worth
    /// a line — and it is the likeliest one, a cold pool still loading its
    /// application while requests pile up in front of it.
    prev_refused: OverloadRefusals,
    /// `None` between episodes.
    episode: Option<ShedEpisode>,
}

impl ShedWatch {
    /// Fold one reading of the overload refusal counters into the watch.
    pub fn observe(&mut self, refused_total: OverloadRefusals) -> ShedTransition {
        let refused = refused_total.since(&self.prev_refused);
        self.prev_refused = refused_total;

        let Some(episode) = self.episode.as_mut() else {
            if refused.total() == 0 {
                return ShedTransition::Quiet;
            }
            // Announced on the first scan that refuses anything, with no
            // confirmation delay. The stall watch waits for a second scan
            // because its shape can be produced by sampling a healthy queue at
            // the wrong microsecond; this one cannot. A refusal is a request
            // that was answered `529`, and a burst shorter than two scans is
            // precisely the episode nothing else would record.
            let now = Instant::now();
            self.episode = Some(ShedEpisode {
                refused,
                scans: 1,
                reported_at_scan: 1,
                quiet_scans: 0,
                started_at: now,
                last_shed_at: now,
            });
            return ShedTransition::Started { refused };
        };

        episode.scans += 1;

        if refused.total() > 0 {
            episode.refused += refused;
            episode.quiet_scans = 0;
            episode.last_shed_at = Instant::now();
            // Due by scans elapsed since the last line, but written only on a
            // scan that is itself refusing: an episode ticking down the quiet
            // minute that will end it must not be announced as still going.
            if episode.scans - episode.reported_at_scan >= SHED_REPEAT_SCANS {
                episode.reported_at_scan = episode.scans;
                return ShedTransition::Persisting {
                    refused,
                    episode_refused: episode.refused,
                };
            }
            return ShedTransition::Quiet;
        }

        episode.quiet_scans += 1;
        if episode.quiet_scans < SHED_CLEAR_SCANS {
            return ShedTransition::Quiet;
        }

        let episode = self
            .episode
            .take()
            .expect("the episode was borrowed on this path");
        ShedTransition::Stopped {
            episode_refused: episode.refused,
            duration: episode
                .last_shed_at
                .saturating_duration_since(episode.started_at),
        }
    }
}

/// Run `scan` once every `period` until `shutdown` is raised; the stopping
/// side unparks the thread so the wait ends at once.
///
/// A scan that panics costs that scan alone. Left to unwind, it would end the
/// thread, and with it every log line and gauge the supervisor keeps — and a
/// stall flag it had raised would stay up, readiness answering 503, until the
/// process restarted.
fn run_scans(shutdown: &std::sync::atomic::AtomicBool, period: Duration, mut scan: impl FnMut()) {
    let stopping = || shutdown.load(std::sync::atomic::Ordering::Acquire);
    loop {
        let due = Instant::now() + period;
        loop {
            if stopping() {
                return;
            }
            let now = Instant::now();
            if now >= due {
                break;
            }
            std::thread::park_timeout(due - now);
        }
        // The scan's state is plain counters and caches: a panic part-way
        // through leaves them stale for a scan, not unsound.
        if std::panic::catch_unwind(std::panic::AssertUnwindSafe(&mut scan)).is_err() {
            tracing::error!("Supervisor scan panicked; carrying on with the next one");
        }
    }
}

pub struct Supervisor {
    pub scan_period: Duration,
    pub stuck_threshold_us: u64,
    pub metrics: Arc<Metrics>,
}

impl Supervisor {
    pub fn production(metrics: Arc<Metrics>) -> Self {
        Self {
            scan_period: DEFAULT_SCAN_PERIOD,
            stuck_threshold_us: DEFAULT_STUCK_THRESHOLD_US,
            metrics,
        }
    }

    /// Test-only constructor. Lets integration tests use a small
    /// threshold to exercise the stuck path without waiting 60 s.
    pub fn with_threshold(metrics: Arc<Metrics>, threshold_us: u64, period: Duration) -> Self {
        Self {
            scan_period: period,
            stuck_threshold_us: threshold_us,
            metrics,
        }
    }

    pub fn spawn(
        self,
        shutdown: Arc<std::sync::atomic::AtomicBool>,
    ) -> std::thread::JoinHandle<()> {
        std::thread::Builder::new()
            .name("oxphp-supervisor".into())
            .spawn(move || self.run(shutdown))
            .expect("spawn oxphp-supervisor thread")
    }

    fn run(self, shutdown: Arc<std::sync::atomic::AtomicBool>) {
        #[cfg(target_os = "linux")]
        let mut cpu_cache = CpuStatCache::new();
        let mut stall = StallWatch::default();
        let mut shed = ShedWatch::default();
        run_scans(&shutdown, self.scan_period, || {
            if let Some(workers) = WORKERS.get() {
                #[cfg(target_os = "linux")]
                self.scan_once_at_with_cache(workers, monotonic_us(), &mut cpu_cache);
                #[cfg(not(target_os = "linux"))]
                self.scan_once(workers);
            }
            let _ = self.report_admission_stall(&mut stall);
            let _ = self.report_shedding(&mut shed);
            crate::php::opcache_restart::report_waiting();
            crate::php::opcache_restart::wake_for_a_free_turn();
        });
    }

    /// Say out loud when the server starts shedding load, and when it stops.
    ///
    /// Every refusal is already counted, and an alert reads the counter. What
    /// the counter cannot do is put the episode on the same timeline as
    /// everything else that was happening — a deploy, a dependency going away,
    /// the application's own errors — which is the timeline an operator has
    /// open during an incident. Without these lines an instance shedding a
    /// fifth of its traffic writes a log indistinguishable from an idle one's.
    ///
    /// Deliberately nothing but a log. Readiness is left green through an
    /// episode on purpose: a uniform overload would take every replica out of
    /// rotation in turn and make a degradation a total outage. The state this
    /// watch holds drives no probe, no gauge and no decision, so there is no
    /// path by which a wrong reading here can remove the traffic that would
    /// correct it.
    ///
    /// Returns what it decided, so a test can pin the wiring between the
    /// counter and the rule.
    fn report_shedding(&self, watch: &mut ShedWatch) -> ShedTransition {
        // An executor with no queue has no admission to refuse at: every
        // refusal counted anywhere in the server is raised on a path that
        // belongs to the queue this probe publishes, so its absence means
        // there is nothing for an episode to be made of.
        let Some(queue) = self.metrics.queue_snapshot() else {
            return ShedTransition::Quiet;
        };

        // The four overload reasons only. `shutting_down` and
        // `pool_unavailable` move during an ordinary restart and on a dead
        // pool, neither of which is load, and an episode announced on them
        // would report every teardown as an overload.
        let transition = watch.observe(self.metrics.admission_refused_overload());

        // The queue numbers are what makes the line diagnostic rather than
        // merely alarming: a depth at capacity with no slots free is a pool
        // behind on its work, and a wait budget well under its ceiling says
        // the server has already shortened the wait rather than that the
        // operator configured it that way. The ceiling travels with the
        // budget for exactly that reason — the two numbers are the whole of
        // that reading, and the budget alone cannot carry it: a server that
        // has driven a one-second budget down to its floor and one configured
        // with a short budget in the first place print the same figure.
        //
        // They are read at the scan, while `refused` covers the scan that has
        // just passed, so the two are not the same instant and are not meant
        // to be read as one: a burst that is over by the time the scan lands
        // prints a large `refused` beside an empty queue, and that is the
        // shape of a short episode rather than a contradiction.
        //
        // The opening count and the episode's come with their reasons, each
        // prefixed by the count it breaks down; the repeat's per-scan
        // `refused` stays a bare sum. Which reason it is decides the knob —
        // the wait budget, the waiting set's cap in places or in bytes, the
        // queue — and the counter that says so is on `/metrics`, which an
        // instance without an internal listener does not serve. All four are
        // written even at zero: an explicit zero is what rules a reason out.
        match transition {
            ShedTransition::Started { refused } => tracing::warn!(
                refused = refused.total(),
                refused_queue_full = refused.queue_full,
                refused_wait_timeout = refused.wait_timeout,
                refused_waiting_full = refused.waiting_full,
                refused_waiting_bytes = refused.waiting_bytes,
                queue_depth = queue.depth,
                queue_capacity = queue.capacity,
                admission_slots_available = queue.slots_available,
                wait_budget_us = queue.wait_budget_us,
                wait_budget_ceiling_us = queue.wait_budget_ceiling_us,
                "PHP admission has started shedding requests under overload"
            ),
            ShedTransition::Persisting {
                refused,
                episode_refused,
            } => tracing::warn!(
                refused = refused.total(),
                episode_refused = episode_refused.total(),
                episode_refused_queue_full = episode_refused.queue_full,
                episode_refused_wait_timeout = episode_refused.wait_timeout,
                episode_refused_waiting_full = episode_refused.waiting_full,
                episode_refused_waiting_bytes = episode_refused.waiting_bytes,
                queue_depth = queue.depth,
                queue_capacity = queue.capacity,
                admission_slots_available = queue.slots_available,
                wait_budget_us = queue.wait_budget_us,
                wait_budget_ceiling_us = queue.wait_budget_ceiling_us,
                "PHP admission is still shedding requests under overload"
            ),
            ShedTransition::Stopped {
                episode_refused,
                duration,
            } => tracing::info!(
                episode_refused = episode_refused.total(),
                episode_refused_queue_full = episode_refused.queue_full,
                episode_refused_wait_timeout = episode_refused.wait_timeout,
                episode_refused_waiting_full = episode_refused.waiting_full,
                episode_refused_waiting_bytes = episode_refused.waiting_bytes,
                // `u64` rather than the `u128` the duration hands back: only
                // the primitive widths render as JSON numbers, and a `u128`
                // goes out quoted like a string, which is not what an alert
                // rule reading this field expects. The saturation is
                // unreachable — it would take an episode of 584 million years.
                duration_ms = u64::try_from(duration.as_millis()).unwrap_or(u64::MAX),
                queue_depth = queue.depth,
                admission_slots_available = queue.slots_available,
                "PHP admission has stopped shedding requests"
            ),
            ShedTransition::Quiet => {}
        }
        transition
    }

    /// Say out loud when the pool leaves work waiting that it has workers for.
    ///
    /// The state is derivable from series that already exist, and that is
    /// exactly the problem: an operator has to think to pair them, and the
    /// pairing only occurs to someone who already suspects the fault. A pool
    /// wedged this way answers `200` on liveness for good and on readiness
    /// for the first minute — readiness turns only once the state has
    /// persisted that long — and serves static files normally, so this line is
    /// the first thing that will say anything is wrong.
    ///
    /// The numbers on it are what makes the line diagnostic rather than merely
    /// alarming: `queue_depth` short of `queue_capacity` with slots still free
    /// is a queue nobody is consuming and arrivals still being admitted;
    /// `queue_depth` at capacity with no slots free is the same fault once the
    /// queue has filled and admission has started refusing; and `queue_depth`
    /// at zero with no slots free is permits taken and never returned.
    ///
    /// Returns what it decided, so a test can pin the wiring between the
    /// metrics and the rule — which numbers reach which field is the one part
    /// of this the rule's own tests cannot see.
    fn report_admission_stall(&self, watch: &mut StallWatch) -> StallTransition {
        let idle = WORKERS
            .get()
            .map_or(0, |workers| self.idle_workers_in(workers, monotonic_us()));
        self.report_admission_stall_with(watch, idle)
    }

    /// Workers that should be taking requests and have none in flight: those
    /// waiting on the queue, and those that have been unable to take any for
    /// longer than [`NOT_SERVING_GRACE_US`](crate::php::worker_registry::NOT_SERVING_GRACE_US).
    /// A worker re-running the application's bootstrap after a recycle, or
    /// running its script's code after the serve loop, is neither busy nor
    /// idle until then, and counted idle it would wear the wedge's shape on
    /// every recycle.
    fn idle_workers_in(&self, workers: &[WorkerSlot], now_us: u64) -> usize {
        workers
            .iter()
            .filter(|slot| {
                slot.stuck_at(now_us)
                    || slot.is_serving()
                        && slot
                            .active_requests
                            .load(std::sync::atomic::Ordering::Relaxed)
                            == 0
            })
            .count()
    }

    /// Test seam: the same check against an explicit idle count.
    ///
    /// The idle count comes from a process-global registry that other tests
    /// in the same binary mark up and clear again, so a test that took it from
    /// there would pass or fail on what happened to be running beside it.
    /// Passing it in also pins the last piece of the wiring: that the idle
    /// count is what decides whether the pool has headroom.
    fn report_admission_stall_with(
        &self,
        watch: &mut StallWatch,
        workers_idle: usize,
    ) -> StallTransition {
        // An executor without a queue has no admission to stall.
        let Some(queue) = self.metrics.queue_snapshot() else {
            return StallTransition::Quiet;
        };
        // And a pool that does not count what its workers take off the queue
        // cannot be judged: the only number left would be completions, which
        // a storm of client aborts drives to zero on a pool working flat out.
        // Saying nothing is right rather than merely safe — the state this
        // watches for is a worker parked with a request it will never run,
        // which is not reachable where a worker blocks on the queue itself.
        let Some(progress_total) = self.metrics.pool_progress_total() else {
            return StallTransition::Quiet;
        };
        let transition = watch.observe(PoolScan {
            queue_depth: queue.depth,
            refused_total: self.metrics.admission_refused_overload_total(),
            progress_total,
            idle_workers: workers_idle,
        });
        // Published as well as logged: the readiness probe cannot read the
        // log, and it is the only reader that can act on this state on its
        // own. `Quiet` deliberately leaves the flag where it is — the watch
        // holds the state through a lull, and so must the instance's place in
        // rotation.
        //
        // The flag waits for the repeat rather than going up with the first
        // warning. Two scans are enough to say something on a line an
        // operator reads with the rest of the context; they are not enough to
        // take an instance out of rotation. The rule reads counters sampled a
        // second apart, not the workers, and removing a pool from rotation on
        // a misreading takes away the traffic whose completion is what clears
        // the state. For the readings that are wrong anyway, the state also
        // comes down after a minute in which the pool has not looked wedged,
        // which needs no traffic at all.
        match transition {
            StallTransition::Entered | StallTransition::Persisting => {
                if transition == StallTransition::Persisting {
                    self.metrics.set_pool_stalled(true);
                }
                tracing::warn!(
                    queue_depth = queue.depth,
                    queue_capacity = queue.capacity,
                    admission_slots_available = queue.slots_available,
                    workers_idle,
                    "PHP requests are waiting while the pool has idle workers and got nothing done since the last scan"
                );
            }
            StallTransition::Recovered => {
                self.metrics.set_pool_stalled(false);
                tracing::info!(
                    queue_depth = queue.depth,
                    admission_slots_available = queue.slots_available,
                    workers_idle,
                    "PHP pool is reaching workers again"
                );
            }
            StallTransition::Subsided => {
                self.metrics.set_pool_stalled(false);
                tracing::info!(
                    queue_depth = queue.depth,
                    admission_slots_available = queue.slots_available,
                    workers_idle,
                    "PHP pool no longer has work waiting on idle workers; clearing the stall state without a completed request"
                );
            }
            StallTransition::Quiet => {}
        }
        transition
    }

    pub fn scan_once(&self, workers: &[WorkerSlot]) {
        self.scan_once_at(workers, monotonic_us());
    }

    /// Test seam: same as `scan_once` but takes an explicit `now_us`
    /// so tests don't depend on the monotonic-clock warm-up state.
    /// Uses the uncached `read_thread_cpu_us` path; the supervisor's
    /// `run()` loop uses `scan_once_at_with_cache` instead.
    pub fn scan_once_at(&self, workers: &[WorkerSlot], now_us: u64) {
        for (id, slot) in workers.iter().enumerate() {
            self.scan_slot(id, slot, now_us, read_thread_cpu_us, WorkerSlot::kick);
        }
    }

    #[cfg(target_os = "linux")]
    fn scan_once_at_with_cache(
        &self,
        workers: &[WorkerSlot],
        now_us: u64,
        cache: &mut CpuStatCache,
    ) {
        for (id, slot) in workers.iter().enumerate() {
            self.scan_slot(
                id,
                slot,
                now_us,
                |tid| cache.read(id, tid),
                WorkerSlot::kick,
            );
        }
    }

    fn scan_slot(
        &self,
        id: usize,
        slot: &WorkerSlot,
        now_us: u64,
        mut read_cpu_us: impl FnMut(u64) -> Option<u64>,
        kick: impl FnOnce(&WorkerSlot),
    ) {
        let start = slot
            .heartbeat
            .request_start_us
            .load(std::sync::atomic::Ordering::Relaxed);
        if start == 0 {
            self.metrics.observe_age(id, 0);
            return;
        }
        let age_us = now_us.saturating_sub(start);
        self.metrics.observe_age(id, age_us);

        let past_threshold = age_us >= self.stuck_threshold_us;
        if past_threshold {
            self.metrics.observe_long_running(id);
        }

        let tid = slot
            .heartbeat
            .tid
            .load(std::sync::atomic::Ordering::Relaxed);

        // Once per request, on the first scan within a period of the threshold
        // — or past it, if the supervisor ran late — take both baselines and
        // ask the worker whether its VM is moving, so that the next scan has a
        // delta of this request's own and an answer to read. Classification
        // waits for that scan. Whatever the baselines held came from an
        // earlier request on this worker, or is 0 on a fresh one: the thread's
        // whole CPU time would read as this request's, and an interrupt
        // answered for an earlier request as this one's progress.
        let baseline_taken = slot
            .heartbeat
            .baseline_start_us
            .load(std::sync::atomic::Ordering::Relaxed)
            == start;
        if !baseline_taken {
            let period_us = self.scan_period.as_micros() as u64;
            if age_us.saturating_add(period_us) >= self.stuck_threshold_us {
                let cpu_us = read_cpu_us(tid).unwrap_or(0);
                slot.heartbeat
                    .last_cpu_us
                    .store(cpu_us, std::sync::atomic::Ordering::Relaxed);
                let ticks = slot
                    .heartbeat
                    .ticks
                    .load(std::sync::atomic::Ordering::Relaxed);
                slot.heartbeat
                    .last_ticks
                    .store(ticks, std::sync::atomic::Ordering::Relaxed);
                slot.heartbeat
                    .baseline_start_us
                    .store(start, std::sync::atomic::Ordering::Relaxed);
                kick(slot);
            }
            return;
        }
        if !past_threshold {
            return;
        }

        let cpu_us = read_cpu_us(tid).unwrap_or(0);
        let prev_cpu = slot
            .heartbeat
            .last_cpu_us
            .swap(cpu_us, std::sync::atomic::Ordering::Relaxed);
        let cpu_delta = cpu_us.saturating_sub(prev_cpu);

        let ticks = slot
            .heartbeat
            .ticks
            .load(std::sync::atomic::Ordering::Relaxed);
        let prev_ticks = slot
            .heartbeat
            .last_ticks
            .swap(ticks, std::sync::atomic::Ordering::Relaxed);
        let tick_delta = ticks.saturating_sub(prev_ticks);

        let kind = classify(cpu_delta, tick_delta);
        self.metrics.observe_stuck(id, kind);

        // The question the next scan reads the answer to.
        kick(slot);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::php::worker_registry::NOT_SERVING_GRACE_US;

    #[test]
    fn a_panicking_scan_costs_one_scan_and_a_stop_ends_the_loop() {
        // A panic that ended the thread would do so silently: the stall and
        // shedding lines would stop, per-worker gauges freeze, and a stall
        // flag that was up stay up — readiness 503 for the rest of the
        // process.
        use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
        let shutdown = Arc::new(AtomicBool::new(false));
        let scans = Arc::new(AtomicUsize::new(0));
        let handle = {
            let shutdown = Arc::clone(&shutdown);
            let scans = Arc::clone(&scans);
            std::thread::spawn(move || {
                run_scans(&shutdown, Duration::from_millis(1), || {
                    if scans.fetch_add(1, Ordering::SeqCst) == 0 {
                        panic!("a scan that panics");
                    }
                })
            })
        };
        let deadline = Instant::now() + Duration::from_secs(5);
        while scans.load(Ordering::SeqCst) < 3 && Instant::now() < deadline && !handle.is_finished()
        {
            std::thread::sleep(Duration::from_millis(1));
        }
        assert!(
            scans.load(Ordering::SeqCst) >= 3,
            "the scans after the one that panicked still ran"
        );

        // A long period: the stop has to cut the wait short, not sit it out.
        shutdown.store(true, Ordering::SeqCst);
        handle.thread().unpark();
        let stopped_by = Instant::now() + Duration::from_secs(2);
        while !handle.is_finished() && Instant::now() < stopped_by {
            std::thread::sleep(Duration::from_millis(1));
        }
        assert!(handle.is_finished(), "the stop ends the loop");
        handle.join().unwrap();
    }

    #[test]
    fn a_stop_does_not_wait_out_the_scan_period() {
        use std::sync::atomic::{AtomicBool, Ordering};
        let shutdown = Arc::new(AtomicBool::new(false));
        let handle = {
            let shutdown = Arc::clone(&shutdown);
            std::thread::spawn(move || run_scans(&shutdown, Duration::from_secs(60), || {}))
        };
        std::thread::sleep(Duration::from_millis(20));
        shutdown.store(true, Ordering::SeqCst);
        handle.thread().unpark();
        let stopped_by = Instant::now() + Duration::from_secs(2);
        while !handle.is_finished() && Instant::now() < stopped_by {
            std::thread::sleep(Duration::from_millis(1));
        }
        assert!(
            handle.is_finished(),
            "a stop raised mid-period ends the loop at once"
        );
        handle.join().unwrap();
    }

    #[test]
    fn classify_table() {
        assert_eq!(classify(0, 0), StuckKind::Io);
        assert_eq!(classify(0, 5), StuckKind::Io);
        assert_eq!(classify(10, 0), StuckKind::CCall);
        assert_eq!(classify(10, 5), StuckKind::Cpu);
    }

    #[test]
    fn label_round_trip() {
        assert_eq!(StuckKind::Io.label(), "io");
        assert_eq!(StuckKind::CCall.label(), "c_call");
        assert_eq!(StuckKind::Cpu.label(), "cpu");
    }

    #[test]
    fn read_thread_cpu_us_zero_tid_returns_none() {
        assert!(read_thread_cpu_us(0).is_none());
    }

    #[test]
    fn read_thread_cpu_us_unknown_tid_returns_none() {
        // tid 999_999_999 essentially never exists; on Linux we get
        // ENOENT, on Darwin we always return None. Either way: None.
        assert!(read_thread_cpu_us(999_999_999).is_none());
    }

    #[test]
    fn scan_once_writes_age_for_busy_slot_and_zero_for_idle() {
        use crate::metrics::Metrics;
        use crate::php::worker_registry::{init_workers, WORKERS};

        // OnceLock is a single global across the whole test process.
        // Tests pick a slot index of their own and reset it after, so
        // they're order-independent.
        // Use the same N as worker_registry::tests so whichever test
        // wins the OnceLock, the other still sees the expected size.
        init_workers(4);
        let workers = WORKERS.get().unwrap();
        let busy = 0usize;
        let idle = 1usize;

        const FAKE_NOW_US: u64 = 10_000_000;
        const AGE_US: u64 = 500_000;
        workers[busy]
            .heartbeat
            .request_start_us
            .store(FAKE_NOW_US - AGE_US, std::sync::atomic::Ordering::Relaxed);
        workers[idle]
            .heartbeat
            .request_start_us
            .store(0, std::sync::atomic::Ordering::Relaxed);

        let metrics = Arc::new(Metrics::new_with_workers(workers.len()));
        let s = Supervisor::with_threshold(metrics.clone(), 10_000_000, Duration::from_millis(1));
        s.scan_once_at(workers, FAKE_NOW_US);

        let busy_age =
            metrics.worker_request_age_us[busy].load(std::sync::atomic::Ordering::Relaxed);
        assert_eq!(busy_age, AGE_US);
        assert_eq!(
            metrics.worker_request_age_us[idle].load(std::sync::atomic::Ordering::Relaxed),
            0
        );
        assert_eq!(
            metrics.worker_long_running_total[busy].load(std::sync::atomic::Ordering::Relaxed),
            0,
            "below threshold should not bump long_running"
        );

        // Reset so other tests start clean.
        workers[busy]
            .heartbeat
            .request_start_us
            .store(0, std::sync::atomic::Ordering::Relaxed);
    }

    #[test]
    fn scan_once_above_threshold_classifies_stuck() {
        use crate::metrics::Metrics;
        use crate::php::worker_registry::{init_workers, WORKERS};

        // Use the same N as worker_registry::tests so whichever test
        // wins the OnceLock, the other still sees the expected size.
        init_workers(4);
        let workers = WORKERS.get().unwrap();
        let id = 2usize;

        const FAKE_NOW_US: u64 = 10_000_000;
        const AGE_US: u64 = 2_000_000;
        workers[id]
            .heartbeat
            .request_start_us
            .store(FAKE_NOW_US - AGE_US, std::sync::atomic::Ordering::Relaxed);
        // tid=0 → read_thread_cpu_us returns None → cpu_delta=0 → classify==Io.
        workers[id]
            .heartbeat
            .tid
            .store(0, std::sync::atomic::Ordering::Relaxed);

        let metrics = Arc::new(Metrics::new_with_workers(workers.len()));
        let s = Supervisor::with_threshold(metrics.clone(), 500_000, Duration::from_millis(1));
        // The first scan takes the baselines, the second classifies.
        s.scan_once_at(workers, FAKE_NOW_US);
        s.scan_once_at(workers, FAKE_NOW_US + 1_000);

        assert_eq!(
            metrics.worker_long_running_total[id].load(std::sync::atomic::Ordering::Relaxed),
            2
        );
        assert_eq!(
            metrics.worker_stuck_total_io[id].load(std::sync::atomic::Ordering::Relaxed),
            1
        );

        workers[id]
            .heartbeat
            .request_start_us
            .store(0, std::sync::atomic::Ordering::Relaxed);
        workers[id]
            .heartbeat
            .baseline_start_us
            .store(0, std::sync::atomic::Ordering::Relaxed);
    }

    const PROGRESS_THRESHOLD_US: u64 = 10_000_000;
    const PROGRESS_PERIOD: Duration = Duration::from_secs(1);

    /// One scan of a private slot, with the thread CPU reading supplied and
    /// every kick counted instead of delivered.
    fn scan_progress(s: &Supervisor, slot: &WorkerSlot, now_us: u64, cpu_us: u64, kicks: &mut u32) {
        s.scan_slot(0, slot, now_us, |_| Some(cpu_us), |_| *kicks += 1);
    }

    fn progress_supervisor() -> (Arc<Metrics>, Supervisor) {
        let metrics = Arc::new(Metrics::new_with_workers(1));
        let s = Supervisor::with_threshold(metrics.clone(), PROGRESS_THRESHOLD_US, PROGRESS_PERIOD);
        (metrics, s)
    }

    fn stuck_counts(metrics: &Metrics) -> (u64, u64, u64) {
        use std::sync::atomic::Ordering::Relaxed;
        (
            metrics.worker_stuck_total_io[0].load(Relaxed),
            metrics.worker_stuck_total_c_call[0].load(Relaxed),
            metrics.worker_stuck_total_cpu[0].load(Relaxed),
        )
    }

    #[test]
    fn a_request_short_of_the_threshold_is_not_interrupted() {
        use std::sync::atomic::Ordering::Relaxed;
        let (metrics, s) = progress_supervisor();
        let slot = WorkerSlot::new();
        const NOW: u64 = 100_000_000;
        // Three scan periods short: too early to ask the worker.
        slot.heartbeat
            .request_start_us
            .store(NOW - (PROGRESS_THRESHOLD_US - 3_000_000), Relaxed);
        slot.heartbeat.ticks.store(7, Relaxed);
        slot.heartbeat.last_ticks.store(3, Relaxed);

        let mut kicks = 0;
        scan_progress(&s, &slot, NOW, 1_000, &mut kicks);

        assert_eq!(
            kicks, 0,
            "a request below the threshold must not be interrupted"
        );
        assert_eq!(slot.heartbeat.last_ticks.load(Relaxed), 3);
        assert_eq!(stuck_counts(&metrics), (0, 0, 0));
    }

    #[test]
    fn the_scan_before_the_threshold_asks_the_worker_and_takes_the_baseline() {
        use std::sync::atomic::Ordering::Relaxed;
        let (metrics, s) = progress_supervisor();
        let slot = WorkerSlot::new();
        const NOW: u64 = 100_000_000;
        // Half a period short: the next scan is past the threshold.
        slot.heartbeat
            .request_start_us
            .store(NOW - (PROGRESS_THRESHOLD_US - 500_000), Relaxed);
        slot.heartbeat.ticks.store(7, Relaxed);
        slot.heartbeat.last_ticks.store(3, Relaxed);

        let mut kicks = 0;
        scan_progress(&s, &slot, NOW, 1_000, &mut kicks);

        assert_eq!(kicks, 1);
        assert_eq!(slot.heartbeat.last_ticks.load(Relaxed), 7);
        assert_eq!(slot.heartbeat.last_cpu_us.load(Relaxed), 1_000);
        assert_eq!(
            stuck_counts(&metrics),
            (0, 0, 0),
            "nothing is classified yet"
        );
        assert_eq!(metrics.worker_long_running_total[0].load(Relaxed), 0);
    }

    /// A tick left over from before the episode — a kick an earlier request
    /// answered late — must not read as the VM answering this one.
    #[test]
    fn a_stale_tick_does_not_turn_a_c_call_into_cpu() {
        use std::sync::atomic::Ordering::Relaxed;
        let (metrics, s) = progress_supervisor();
        let slot = WorkerSlot::new();
        const START: u64 = 100_000_000;
        slot.heartbeat.request_start_us.store(START, Relaxed);
        slot.heartbeat.ticks.store(5, Relaxed);
        slot.heartbeat.last_ticks.store(4, Relaxed);

        let mut kicks = 0;
        scan_progress(
            &s,
            &slot,
            START + PROGRESS_THRESHOLD_US - 500_000,
            1_000,
            &mut kicks,
        );
        // Burning CPU, and the kick is never answered: inside one C call.
        scan_progress(
            &s,
            &slot,
            START + PROGRESS_THRESHOLD_US + 500_000,
            2_000,
            &mut kicks,
        );

        assert_eq!(stuck_counts(&metrics), (0, 1, 0));
        assert_eq!(kicks, 2, "each scan past the threshold asks again");
    }

    #[test]
    fn an_answered_interrupt_reads_as_cpu() {
        use std::sync::atomic::Ordering::Relaxed;
        let (metrics, s) = progress_supervisor();
        let slot = WorkerSlot::new();
        const START: u64 = 100_000_000;
        slot.heartbeat.request_start_us.store(START, Relaxed);

        let mut kicks = 0;
        scan_progress(
            &s,
            &slot,
            START + PROGRESS_THRESHOLD_US - 500_000,
            1_000,
            &mut kicks,
        );
        // The interrupt handler's increment, on the worker thread.
        slot.heartbeat.ticks.fetch_add(1, Relaxed);
        scan_progress(
            &s,
            &slot,
            START + PROGRESS_THRESHOLD_US + 500_000,
            2_000,
            &mut kicks,
        );
        // Not answered this time: the loop went into a C call.
        scan_progress(
            &s,
            &slot,
            START + PROGRESS_THRESHOLD_US + 1_500_000,
            3_000,
            &mut kicks,
        );

        assert_eq!(stuck_counts(&metrics), (0, 1, 1));
        assert_eq!(kicks, 3);
    }

    /// A supervisor that ran late meets the request already past the
    /// threshold. That scan takes the baselines instead of classifying from
    /// whatever an earlier request left in them.
    #[test]
    fn a_late_first_scan_takes_the_baseline_instead_of_classifying() {
        use std::sync::atomic::Ordering::Relaxed;
        let (metrics, s) = progress_supervisor();
        let slot = WorkerSlot::new();
        const START: u64 = 100_000_000;
        slot.heartbeat.request_start_us.store(START, Relaxed);
        slot.heartbeat.ticks.store(5, Relaxed);
        slot.heartbeat.last_ticks.store(4, Relaxed);

        let mut kicks = 0;
        scan_progress(
            &s,
            &slot,
            START + PROGRESS_THRESHOLD_US + 3_000_000,
            1_000,
            &mut kicks,
        );

        assert_eq!(
            stuck_counts(&metrics),
            (0, 0, 0),
            "nothing is classified yet"
        );
        assert_eq!(metrics.worker_long_running_total[0].load(Relaxed), 1);
        assert_eq!(kicks, 1);
        assert_eq!(slot.heartbeat.last_ticks.load(Relaxed), 5);

        // Inside one C call: CPU moves, the kick is never answered.
        scan_progress(
            &s,
            &slot,
            START + PROGRESS_THRESHOLD_US + 4_000_000,
            2_000,
            &mut kicks,
        );
        assert_eq!(stuck_counts(&metrics), (0, 1, 0));
    }

    /// CPU the thread burned before this request — on an earlier one, or on
    /// its bootstrap when the baseline is still 0 — must not read as this
    /// request's.
    #[test]
    fn a_stale_cpu_baseline_does_not_turn_io_into_c_call() {
        use std::sync::atomic::Ordering::Relaxed;
        let (metrics, s) = progress_supervisor();
        let slot = WorkerSlot::new();
        const START: u64 = 100_000_000;
        slot.heartbeat.request_start_us.store(START, Relaxed);

        let mut kicks = 0;
        // Asleep: the thread's CPU reading does not move between the scans.
        for now in [
            START + PROGRESS_THRESHOLD_US - 500_000,
            START + PROGRESS_THRESHOLD_US + 500_000,
        ] {
            scan_progress(&s, &slot, now, 750_000, &mut kicks);
        }

        assert_eq!(stuck_counts(&metrics), (1, 0, 0));
    }

    /// The baselines belong to one request: the next one on the worker takes
    /// its own, rather than classifying against the last request's.
    #[test]
    fn the_next_request_takes_its_own_baseline() {
        use std::sync::atomic::Ordering::Relaxed;
        let (metrics, s) = progress_supervisor();
        let slot = WorkerSlot::new();
        const FIRST: u64 = 100_000_000;
        slot.heartbeat.request_start_us.store(FIRST, Relaxed);

        let mut kicks = 0;
        scan_progress(
            &s,
            &slot,
            FIRST + PROGRESS_THRESHOLD_US - 500_000,
            1_000,
            &mut kicks,
        );
        scan_progress(
            &s,
            &slot,
            FIRST + PROGRESS_THRESHOLD_US + 500_000,
            1_000,
            &mut kicks,
        );
        assert_eq!(stuck_counts(&metrics), (1, 0, 0));

        // The last kick is answered as the request finishes; another begins.
        slot.heartbeat.ticks.fetch_add(1, Relaxed);
        let second = FIRST + 2 * PROGRESS_THRESHOLD_US;
        slot.heartbeat.request_start_us.store(second, Relaxed);

        scan_progress(
            &s,
            &slot,
            second + PROGRESS_THRESHOLD_US + 500_000,
            9_000,
            &mut kicks,
        );
        assert_eq!(
            stuck_counts(&metrics),
            (1, 0, 0),
            "the first scan of a new request takes its baselines"
        );
        scan_progress(
            &s,
            &slot,
            second + PROGRESS_THRESHOLD_US + 1_500_000,
            9_000,
            &mut kicks,
        );
        assert_eq!(stuck_counts(&metrics), (2, 0, 0));
    }

    /// Where the reproduction's progress counter froze: the pool had handled
    /// 176 438 requests and then stopped, which is the shape the fault takes —
    /// a pool that has been working, not one that never started.
    const HANDLED_BEFORE_WEDGE: u64 = 176_438;

    /// A reading in which the pool is doing nothing with work it has, with its
    /// progress counter frozen where the wedge left it.
    fn wedged_scan(queue_depth: usize, refused: u64, progress_after: u64) -> PoolScan {
        let progress = HANDLED_BEFORE_WEDGE + progress_after;
        PoolScan {
            queue_depth,
            refused_total: refused,
            progress_total: progress,
            idle_workers: 4,
        }
    }

    /// Metrics wired up the way a wedged server presents: `depth` requests
    /// queued in a 512-deep queue with the rest of the permits free, four
    /// workers, none busy, and a progress counter that stands still.
    /// As [`wedged_supervisor`], but the queue depth can be changed afterwards
    /// — the wedge shape has to be able to go away for the clearing path to be
    /// testable at all.
    fn wedged_supervisor_draining(
        depth: usize,
    ) -> (
        Arc<Metrics>,
        Supervisor,
        Arc<std::sync::atomic::AtomicUsize>,
    ) {
        let live_depth = Arc::new(std::sync::atomic::AtomicUsize::new(depth));
        let metrics = Arc::new(Metrics::new_with_workers(4));
        let probe_depth = Arc::clone(&live_depth);
        metrics.set_queue_probe(Box::new(move || {
            let depth = probe_depth.load(std::sync::atomic::Ordering::Relaxed);
            crate::metrics::QueueSnapshot {
                depth,
                capacity: 512,
                slots_available: 512 - depth,
                wait_budget_us: 1_000_000,
                wait_budget_ceiling_us: 1_000_000,
            }
        }));
        metrics.set_workers_current(4);
        let wm = Arc::new(crate::metrics::WorkerMetrics::new(4));
        wm.requests_handled_total
            .fetch_add(176_438, std::sync::atomic::Ordering::Relaxed);
        metrics.set_worker_metrics(Arc::clone(&wm));
        let supervisor =
            Supervisor::with_threshold(Arc::clone(&metrics), 500_000, Duration::from_millis(1));
        (metrics, supervisor, live_depth)
    }

    fn wedged_supervisor(depth: usize) -> (Arc<Metrics>, Supervisor) {
        let metrics = Arc::new(Metrics::new_with_workers(4));
        metrics.set_queue_probe(Box::new(move || crate::metrics::QueueSnapshot {
            depth,
            capacity: 512,
            slots_available: 512 - depth,
            wait_budget_us: 1_000_000,
            wait_budget_ceiling_us: 1_000_000,
        }));
        metrics.set_workers_current(4);
        // Worker mode is the only pool that counts what it takes off the
        // queue, and the watch refuses to judge one that does not.
        let wm = Arc::new(crate::metrics::WorkerMetrics::new(4));
        wm.requests_handled_total
            .fetch_add(176_438, std::sync::atomic::Ordering::Relaxed);
        metrics.set_worker_metrics(Arc::clone(&wm));
        let supervisor =
            Supervisor::with_threshold(Arc::clone(&metrics), 500_000, Duration::from_millis(1));
        (metrics, supervisor)
    }

    #[test]
    fn the_supervisor_reports_the_state_measured_on_a_wedged_server() {
        // The numbers are the ones a live wedged server was caught with: 45
        // requests queued in a 512-deep queue, 467 admission slots still free,
        // four workers, none busy, nothing refused, and a progress counter
        // frozen where it stopped.
        let (_metrics, supervisor) = wedged_supervisor(45);
        let mut watch = StallWatch::default();
        assert_eq!(
            supervisor.report_admission_stall_with(&mut watch, 4),
            StallTransition::Quiet,
            "first scan only seeds the window"
        );
        assert_eq!(
            supervisor.report_admission_stall_with(&mut watch, 4),
            StallTransition::Quiet,
            "one scan is not enough to announce"
        );
        assert_eq!(
            supervisor.report_admission_stall_with(&mut watch, 4),
            StallTransition::Entered
        );
    }

    #[test]
    fn the_supervisor_reads_the_queue_depth_and_not_a_neighbouring_number() {
        // The rule's own tests cannot see which number reaches which field, and
        // every number on a wedged server's probe is non-zero, so a wiring that
        // passed `capacity` or `slots_available` as the depth would satisfy them
        // all. An empty queue is where the three come apart: `capacity` and
        // `slots_available` are both 512 there and would keep announcing a
        // wedge on an idle server for ever, while the depth is 0 and nothing is
        // waiting.
        let (_metrics, supervisor) = wedged_supervisor(0);
        let mut watch = StallWatch::default();
        for scan in 0..5 {
            assert_eq!(
                supervisor.report_admission_stall_with(&mut watch, 4),
                StallTransition::Quiet,
                "scan {scan}: an empty queue with nothing refused is an idle server"
            );
        }
    }

    #[test]
    fn the_supervisor_reads_the_idle_count_as_the_pool_s_headroom() {
        // The third field of the wiring. A pool with no idle worker is at
        // capacity, not wedged, however deep the queue behind it — and an
        // idle count that never reached the rule would turn every overloaded
        // server into a reported fault.
        let (_metrics, supervisor) = wedged_supervisor(45);
        let mut watch = StallWatch::default();
        for scan in 0..5 {
            assert_eq!(
                supervisor.report_admission_stall_with(&mut watch, 0),
                StallTransition::Quiet,
                "scan {scan}: all four workers busy is a pool at capacity"
            );
        }
    }

    #[test]
    fn the_supervisor_clears_the_state_when_the_pool_starts_working() {
        // Pins the other half of the wiring: the progress counter has to be
        // the one that moves. A field wired to something that never changes
        // would leave the pool announced as wedged for the life of the process.
        let (metrics, supervisor) = wedged_supervisor(45);
        let mut watch = StallWatch::default();
        supervisor.report_admission_stall_with(&mut watch, 4);
        supervisor.report_admission_stall_with(&mut watch, 4);
        assert_eq!(
            supervisor.report_admission_stall_with(&mut watch, 4),
            StallTransition::Entered
        );

        metrics
            .worker_metrics()
            .expect("worker metrics were published above")
            .requests_handled_total
            .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        assert_eq!(
            supervisor.report_admission_stall_with(&mut watch, 4),
            StallTransition::Recovered
        );
    }

    #[test]
    fn the_wedge_comes_down_when_the_pool_stops_looking_wedged() {
        // The flag's other way down is a worker getting a request through, and
        // the 503 it causes is what stops requests arriving. A reading the
        // watch got wrong would have no way back from that alone, with
        // liveness answering 200 so nothing restarts the instance either; on
        // a cause shared by every replica, all of them at once.
        let (metrics, supervisor, depth) = wedged_supervisor_draining(45);
        let mut watch = StallWatch::default();

        for _ in 0..=(STALL_CONFIRM_SCANS + STALL_REPEAT_SCANS) {
            supervisor.report_admission_stall_with(&mut watch, 4);
        }
        assert!(
            metrics.pool_stalled(),
            "the shape has to be published before there is anything to clear"
        );

        // Holding the shape is not a lull, however quiet the log has gone: a
        // pool that is still not draining its queue is still wedged.
        for _ in 0..STALL_CLEAR_SCANS {
            supervisor.report_admission_stall_with(&mut watch, 4);
        }
        assert!(
            metrics.pool_stalled(),
            "work is still waiting on idle workers; nothing has changed"
        );

        // The queue drains — requests whose budget expired are refused at
        // pickup, which is not progress — and no traffic follows, so a
        // completed request is a condition the pool cannot meet.
        depth.store(0, std::sync::atomic::Ordering::Relaxed);
        let mut transition = StallTransition::Quiet;
        for _ in 0..STALL_CLEAR_SCANS {
            transition = supervisor.report_admission_stall_with(&mut watch, 4);
        }
        assert_eq!(transition, StallTransition::Subsided);
        assert!(
            !metrics.pool_stalled(),
            "a pool that has not looked wedged for a minute must return to \
             rotation on its own"
        );
    }

    #[test]
    fn the_supervisor_publishes_the_wedge_for_the_readiness_probe() {
        // The log line reaches an operator reading logs. A probe cannot read
        // logs, and the internal listener answers it without going through
        // admission or the connection budget — which is why a wedged instance
        // stayed in rotation while it served nothing. The flag is the only
        // thing that carries the state out of this thread.
        let (metrics, supervisor) = wedged_supervisor(45);
        let mut watch = StallWatch::default();
        assert!(!metrics.pool_stalled(), "nothing seen yet");

        supervisor.report_admission_stall_with(&mut watch, 4);
        supervisor.report_admission_stall_with(&mut watch, 4);
        assert!(
            !metrics.pool_stalled(),
            "a single unconfirmed scan must not take an instance out of rotation"
        );

        assert_eq!(
            supervisor.report_admission_stall_with(&mut watch, 4),
            StallTransition::Entered
        );
        assert!(
            !metrics.pool_stalled(),
            "the first confirmation is worth a warning, not a removal from rotation: \
             the rule reads counters, and a misreading would cost the instance its traffic"
        );

        // Still there a minute later.
        let mut transition = StallTransition::Quiet;
        for _ in 0..STALL_REPEAT_SCANS {
            transition = supervisor.report_admission_stall_with(&mut watch, 4);
        }
        assert_eq!(transition, StallTransition::Persisting);
        assert!(
            metrics.pool_stalled(),
            "the wedge has to be readable from outside the supervisor thread"
        );

        // A lull is neither progress nor a stall: the watch holds the state,
        // and so must the flag — or a wedged pool with no traffic on it would
        // read as recovered and go straight back into rotation.
        assert_eq!(
            supervisor.report_admission_stall_with(&mut watch, 4),
            StallTransition::Quiet
        );
        assert!(metrics.pool_stalled(), "quiet is not recovery");

        metrics
            .worker_metrics()
            .expect("worker metrics were published above")
            .requests_handled_total
            .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        assert_eq!(
            supervisor.report_admission_stall_with(&mut watch, 4),
            StallTransition::Recovered
        );
        assert!(
            !metrics.pool_stalled(),
            "a pool serving again must come back into rotation without a restart"
        );
    }

    #[test]
    fn the_supervisor_says_nothing_for_a_pool_that_counts_no_progress() {
        // Outside worker mode nothing counts what the workers took off the
        // queue, and the only number left — completions — goes to zero under a
        // storm of client aborts on a pool working flat out. That is the shape
        // of the fault, on a healthy server, in the exact traffic that precedes
        // the real one.
        let metrics = Arc::new(Metrics::new_with_workers(4));
        metrics.set_queue_probe(Box::new(|| crate::metrics::QueueSnapshot {
            depth: 45,
            capacity: 512,
            slots_available: 467,
            wait_budget_us: 1_000_000,
            wait_budget_ceiling_us: 1_000_000,
        }));
        metrics.set_workers_current(4);
        metrics.record_queue_wait(120);
        let supervisor = Supervisor::with_threshold(metrics, 500_000, Duration::from_millis(1));
        let mut watch = StallWatch::default();
        for _ in 0..5 {
            assert_eq!(
                supervisor.report_admission_stall_with(&mut watch, 4),
                StallTransition::Quiet
            );
        }
    }

    #[test]
    fn the_supervisor_says_nothing_without_a_queue_to_watch() {
        // The stub executor has no queue. Reading zeros off an absent probe
        // would make every benchmark run report a wedged pool.
        let metrics = Arc::new(Metrics::new_with_workers(4));
        metrics.set_workers_current(4);
        let supervisor = Supervisor::with_threshold(metrics, 500_000, Duration::from_millis(1));
        let mut watch = StallWatch::default();
        for _ in 0..5 {
            assert_eq!(
                supervisor.report_admission_stall_with(&mut watch, 4),
                StallTransition::Quiet
            );
        }
    }

    #[test]
    fn a_worker_still_booting_is_not_idle() {
        // A replacement worker runs the application's bootstrap before it
        // waits for its first request, and until then it can take nothing: a
        // pool whose one worker is booting has no headroom, whatever its
        // registry slot reads. Counted idle, it wears the wedge's shape on
        // every recycle of a one-worker pool.
        let metrics = Arc::new(Metrics::new_with_workers(2));
        metrics.set_workers_current(2);
        let supervisor =
            Supervisor::with_threshold(Arc::clone(&metrics), 500_000, Duration::from_millis(1));
        let workers: Vec<WorkerSlot> = (0..2).map(|_| WorkerSlot::new()).collect();
        let now = 5_000_000;
        for slot in &workers {
            slot.begin_boot_at(now);
        }
        assert_eq!(
            supervisor.idle_workers_in(&workers, now + 1_000_000),
            0,
            "both still booting"
        );

        workers[0].mark_serving();
        assert_eq!(supervisor.idle_workers_in(&workers, now + 1_000_000), 1);

        workers[0]
            .active_requests
            .store(1, std::sync::atomic::Ordering::Relaxed);
        assert_eq!(
            supervisor.idle_workers_in(&workers, now + 1_000_000),
            0,
            "the serving one is busy"
        );
    }

    #[test]
    fn a_worker_that_cannot_take_requests_for_a_minute_counts_as_idle() {
        // A bootstrap that never returns — a read with no timeout — or a
        // teardown that never ends leaves a worker that will take nothing.
        // Counted as booting for good, a one-worker pool stuck there serves
        // nothing while the wedge signal and readiness both say it is fine.
        let metrics = Arc::new(Metrics::new_with_workers(2));
        let supervisor =
            Supervisor::with_threshold(Arc::clone(&metrics), 500_000, Duration::from_millis(1));
        let workers: Vec<WorkerSlot> = (0..2).map(|_| WorkerSlot::new()).collect();
        let start = 5_000_000;
        workers[0].begin_boot_at(start);
        workers[1].mark_serving();
        workers[1].stop_serving_at(start);
        assert_eq!(
            supervisor.idle_workers_in(&workers, start + NOT_SERVING_GRACE_US),
            0,
            "within the grace, booting and ending are not idle"
        );
        assert_eq!(
            supervisor.idle_workers_in(&workers, start + NOT_SERVING_GRACE_US + 1),
            2,
            "past it, neither is booting or ending any more"
        );
        assert_eq!(
            supervisor.idle_workers_in(&[WorkerSlot::new()], u64::MAX / 2),
            0,
            "a slot with no worker-mode thread is never idle"
        );
    }

    #[test]
    fn a_pool_that_is_booting_is_not_wedged() {
        // Worker mode boots the application once per worker, on start and on
        // every recycle, and a booting worker is not idle: a pod taking traffic
        // during a boot that runs into seconds has a filling queue and no
        // progress, but no worker that could take the work and does not.
        let booting = PoolScan {
            queue_depth: 120,
            refused_total: 0,
            progress_total: HANDLED_BEFORE_WEDGE,
            idle_workers: 0,
        };
        let mut watch = StallWatch::default();
        for _ in 0..10 {
            assert_eq!(watch.observe(booting), StallTransition::Quiet);
        }
    }

    #[test]
    fn a_pool_that_wedges_before_serving_anything_is_reported() {
        // Nothing done since the process started is no excuse once a worker
        // has finished booting and sits idle in front of a queue.
        let first = PoolScan {
            queue_depth: 120,
            refused_total: 0,
            progress_total: 0,
            idle_workers: 1,
        };
        let mut watch = StallWatch::default();
        watch.observe(first);
        watch.observe(first);
        assert_eq!(watch.observe(first), StallTransition::Entered);
    }

    #[test]
    fn a_worker_churning_through_aborted_requests_is_not_a_stall() {
        // Under a storm of client aborts the client is gone before any
        // completion can be recorded against a connection, while the workers'
        // own count still sees every request they began end. Judged by
        // completions alone a pool handling thousands of requests a second
        // would read as stalled — and it would read that way in exactly the
        // traffic that precedes the real fault, which is where the two have to
        // stay distinguishable.
        let mut watch = StallWatch::default();
        let mut refused = 0;
        let mut handled = HANDLED_BEFORE_WEDGE;
        let mut storm_scan = || {
            refused += 40;
            handled += 5_000;
            PoolScan {
                queue_depth: 30,
                refused_total: refused,
                progress_total: handled,
                idle_workers: 4,
            }
        };
        watch.observe(storm_scan());
        watch.observe(storm_scan());
        assert_eq!(watch.observe(storm_scan()), StallTransition::Quiet);
    }

    #[test]
    fn stall_reported_while_the_queue_still_has_room() {
        // Measured, not imagined. A wedged pool was caught with 45 requests in
        // a 512-deep queue, four idle workers, and every refusal counter at
        // zero: the queue was nowhere near full, so nothing had been refused
        // and there was nothing to alert on. Watching refusals alone stays
        // silent through this whole first phase of the fault.
        let mut watch = StallWatch::default();
        watch.observe(wedged_scan(0, 0, 0));
        watch.observe(wedged_scan(45, 0, 0));
        assert_eq!(
            watch.observe(wedged_scan(45, 0, 0)),
            StallTransition::Entered
        );
    }

    #[test]
    fn stall_reported_when_idle_workers_refuse_everything() {
        // The later phase: the queue has filled, so arrivals are refused at
        // admission rather than piling up.
        // Same fault, different counter.
        let mut watch = StallWatch::default();
        watch.observe(wedged_scan(0, 0, 0));
        watch.observe(wedged_scan(512, 12, 0));
        assert_eq!(
            watch.observe(wedged_scan(512, 24, 0)),
            StallTransition::Entered
        );
    }

    #[test]
    fn a_single_scan_is_not_enough_to_announce_a_stall() {
        // A request occupies the queue for the microseconds between admission
        // and pickup, so a scan can land on a queue of one with no worker yet
        // busy and nothing completed that second, on a healthy quiet server.
        // Announcing a catastrophic fault on that sample would cry wolf.
        let mut watch = StallWatch::default();
        watch.observe(wedged_scan(0, 0, 0));
        assert_eq!(watch.observe(wedged_scan(1, 0, 0)), StallTransition::Quiet);
        assert_eq!(
            watch.observe(wedged_scan(0, 0, 1)),
            StallTransition::Quiet,
            "picked up and served — nothing was announced, so there is nothing to recover from"
        );
    }

    #[test]
    fn first_scan_seeds_instead_of_reporting() {
        // A supervisor starting against a server that has been up for hours
        // would otherwise read its whole history as one scan's delta.
        let mut watch = StallWatch::default();
        assert_eq!(
            watch.observe(wedged_scan(0, 9_000, 0)),
            StallTransition::Quiet
        );
    }

    #[test]
    fn honest_overload_is_not_a_stall() {
        // A deep queue and climbing refusals while the pool serves is what a
        // bounded queue is for. Reporting it would make the warning worthless
        // exactly where 529s are expected.
        let mut watch = StallWatch::default();
        watch.observe(wedged_scan(0, 0, 0));
        watch.observe(wedged_scan(512, 500, 900));
        assert_eq!(
            watch.observe(wedged_scan(512, 1_000, 1_800)),
            StallTransition::Quiet
        );
    }

    #[test]
    fn a_pool_with_no_free_worker_is_not_a_stall() {
        // Every worker busy with a request that outlasts the scan, and a queue
        // behind them, is a pool at capacity. The contradiction is work waiting
        // *with* headroom.
        let mut watch = StallWatch::default();
        let busy = |queue_depth| PoolScan {
            queue_depth,
            refused_total: 500,
            progress_total: 1,
            idle_workers: 0,
        };
        watch.observe(busy(0));
        watch.observe(busy(512));
        assert_eq!(watch.observe(busy(512)), StallTransition::Quiet);
    }

    #[test]
    fn stall_repeats_on_a_bounded_cadence() {
        // A single line at the moment it broke is gone from the log tail by
        // the time anyone looks; a line per scan buries everything else.
        let mut watch = StallWatch::default();
        watch.observe(wedged_scan(0, 0, 0));
        let mut refused = 0;
        let seen: Vec<_> = (0..STALL_REPEAT_SCANS * 2 + STALL_CONFIRM_SCANS)
            .map(|_| {
                refused += 12;
                watch.observe(wedged_scan(45, refused, 0))
            })
            .collect();
        let announced = seen.iter().position(|t| *t == StallTransition::Entered);
        assert_eq!(
            announced,
            Some(STALL_CONFIRM_SCANS as usize - 1),
            "{seen:?}"
        );
        assert_eq!(
            seen.iter()
                .filter(|t| **t == StallTransition::Persisting)
                .count(),
            2,
            "{seen:?}"
        );
    }

    #[test]
    fn recovery_needs_the_pool_to_serve_again() {
        // A lull is not a recovery: a wedged pool with no traffic on it has an
        // empty queue and refuses nothing, so clearing the state on quiet would
        // re-announce the fault on every arrival — reporting the traffic
        // pattern rather than the fault. Only a request coming back from a
        // worker proves the pool is serving.
        let mut watch = StallWatch::default();
        watch.observe(wedged_scan(0, 0, 0));
        watch.observe(wedged_scan(45, 12, 0));
        assert_eq!(
            watch.observe(wedged_scan(45, 24, 0)),
            StallTransition::Entered
        );
        assert_eq!(
            watch.observe(wedged_scan(0, 24, 0)),
            StallTransition::Quiet,
            "no traffic at all — still wedged, not recovered"
        );
        assert_eq!(
            watch.observe(wedged_scan(45, 36, 0)),
            StallTransition::Quiet,
            "still stalled, not yet due a repeat"
        );
        assert_eq!(
            watch.observe(wedged_scan(0, 36, 1)),
            StallTransition::Recovered
        );
    }

    // ── The shedding episode ──────────────────────────────────────────────

    /// `n` overload refusals, every one of them a spent wait budget. The rule
    /// treats the four reasons alike, so its own tests use one; the tests
    /// that are about the reasons say which.
    fn wt(n: u64) -> OverloadRefusals {
        OverloadRefusals {
            wait_timeout: n,
            ..OverloadRefusals::default()
        }
    }

    /// A wedged pool: seven workers, a queue of 896 full to the brim with no
    /// admission slot free, and the wait budget already driven down.
    /// Deliberately without worker metrics — that makes it a traditional-mode
    /// pool, the default mode.
    fn shedding_supervisor() -> (Arc<Metrics>, Supervisor) {
        let metrics = Arc::new(Metrics::new_with_workers(7));
        metrics.set_queue_probe(Box::new(|| crate::metrics::QueueSnapshot {
            depth: 896,
            capacity: 896,
            slots_available: 0,
            wait_budget_us: 15_625,
            wait_budget_ceiling_us: 1_000_000,
        }));
        metrics.set_workers_current(7);
        let supervisor =
            Supervisor::with_threshold(Arc::clone(&metrics), 500_000, Duration::from_millis(1));
        (metrics, supervisor)
    }

    #[test]
    fn the_very_first_scan_reports_what_has_already_been_shed() {
        // The watch is folded only where there is a queue to describe, and a
        // refusal cannot be counted before that queue exists — so whatever the
        // first fold sees was shed inside the scan that just passed, not
        // inherited from a process that has been up for a week. Seeding the
        // window on that scan would throw away precisely the episode this is
        // for: a pool still loading its application while a second's worth of
        // arrivals piles up in front of it, over before a second scan lands.
        let mut watch = ShedWatch::default();
        assert_eq!(
            watch.observe(wt(5_000)),
            ShedTransition::Started { refused: wt(5_000) }
        );
        assert_eq!(
            watch.observe(wt(5_000)),
            ShedTransition::Quiet,
            "and nothing has been refused since"
        );
    }

    #[test]
    fn an_episode_begins_on_the_first_scan_that_refuses_anything() {
        // No confirmation delay, by contrast with the stall watch: a refusal
        // is a request that was answered 529, not a gauge read at an awkward
        // moment, and a burst shorter than two scans is exactly the episode
        // nothing else in the log would record.
        let mut watch = ShedWatch::default();
        watch.observe(wt(0));
        assert_eq!(
            watch.observe(wt(1)),
            ShedTransition::Started { refused: wt(1) },
            "one refused request is an episode"
        );
    }

    #[test]
    fn an_episode_is_not_over_until_a_whole_minute_without_a_refusal() {
        // The premise the flapping rests on. Shedding is bursty — a pool at
        // its capacity refuses in one scan and gets a batch through in the
        // next — so an episode ended at the first quiet scan would write an
        // entry and an exit per burst, which is the log flood this exists to
        // avoid reached by another road.
        let mut watch = ShedWatch::default();
        watch.observe(wt(0));
        watch.observe(wt(10));
        let mut total = 10;
        for scan in 1..SHED_CLEAR_SCANS {
            assert_eq!(
                watch.observe(wt(total)),
                ShedTransition::Quiet,
                "quiet scan {scan} of {SHED_CLEAR_SCANS} is not the end of the episode"
            );
        }
        assert_eq!(
            watch.observe(wt(total)),
            ShedTransition::Stopped {
                episode_refused: wt(10),
                duration: Duration::ZERO,
            },
            "a minute without a refusal ends it"
        );

        // And the next burst is a new episode rather than a continuation.
        total += 1;
        assert_eq!(
            watch.observe(wt(total)),
            ShedTransition::Started { refused: wt(1) }
        );
    }

    #[test]
    fn a_refusal_inside_the_quiet_minute_keeps_the_episode_open() {
        // The count on the closing line is cumulative over the episode, so an
        // episode that ended and restarted every time the pool got a batch
        // through would report a handful of refusals at a time on a server
        // shedding millions.
        let mut watch = ShedWatch::default();
        watch.observe(wt(0));
        watch.observe(wt(100));
        let mut total = 100;
        for _ in 0..(SHED_CLEAR_SCANS - 2) {
            watch.observe(wt(total));
        }
        total += 5;
        assert_eq!(
            watch.observe(wt(total)),
            ShedTransition::Quiet,
            "still inside the episode, and not yet due a repeat"
        );
        for _ in 0..(SHED_CLEAR_SCANS - 1) {
            watch.observe(wt(total));
        }
        assert!(
            matches!(
                watch.observe(wt(total)),
                ShedTransition::Stopped {
                    episode_refused,
                    ..
                } if episode_refused == wt(105)
            ),
            "one episode of 105, not two of 100 and 5"
        );
    }

    #[test]
    fn the_repeat_waits_a_minute_and_lands_on_a_scan_that_is_shedding() {
        // Two premises at once. The repeat is due by scans elapsed since the
        // last line — an episode running for hours whose only mention is its
        // first line is the same blind spot as no line at all — and it is
        // written only on a scan that is itself refusing, or an episode
        // ticking down the quiet minute that ends it would be announced as
        // still going one scan before it stopped.
        let mut watch = ShedWatch::default();
        watch.observe(wt(0));
        let mut total = 7;
        assert_eq!(
            watch.observe(wt(total)),
            ShedTransition::Started { refused: wt(7) }
        );
        for scan in 1..SHED_REPEAT_SCANS {
            total += 7;
            assert_eq!(
                watch.observe(wt(total)),
                ShedTransition::Quiet,
                "scan {scan}: shedding, but not yet due a repeat"
            );
        }
        total += 7;
        assert_eq!(
            watch.observe(wt(total)),
            ShedTransition::Persisting {
                refused: wt(7),
                episode_refused: wt(7 * (SHED_REPEAT_SCANS + 1)),
            }
        );

        // A third premise, and the one the episode's length rests on: the line
        // just written re-arms the throttle. Without that the repeat condition
        // — due by scans elapsed since the last line — stays true for the rest
        // of the episode, and every refusing scan from here on writes another
        // WARN: a line a second for as long as the overload lasts, which is
        // the flood these two thresholds exist to prevent.
        for scan in 1..SHED_REPEAT_SCANS {
            total += 7;
            assert_eq!(
                watch.observe(wt(total)),
                ShedTransition::Quiet,
                "scan {scan} after a repeat: still shedding, not yet due another"
            );
        }
        total += 7;
        assert_eq!(
            watch.observe(wt(total)),
            ShedTransition::Persisting {
                refused: wt(7),
                episode_refused: wt(7 * (2 * SHED_REPEAT_SCANS + 1)),
            }
        );

        // The next repeat falls due exactly where the quiet minute runs out,
        // and what comes out there is the closing line rather than another
        // "still shedding" — the episode has refused nothing since.
        for scan in 1..SHED_CLEAR_SCANS {
            assert_eq!(
                watch.observe(wt(total)),
                ShedTransition::Quiet,
                "quiet scan {scan} must not be reported as still shedding"
            );
        }
        assert!(
            matches!(
                watch.observe(wt(total)),
                ShedTransition::Stopped {
                    episode_refused, ..
                } if episode_refused == wt(7 * (2 * SHED_REPEAT_SCANS + 1))
            ),
            "a scan that refused nothing ends the episode; it never repeats it"
        );
    }

    #[test]
    fn a_repeat_that_falls_due_inside_a_quiet_stretch_is_not_written() {
        // The repeat is due by scans elapsed since the last line, so where a
        // quiet run outlasts the one before it the due moment lands inside
        // that run rather than at its end. The test above cannot see this:
        // with the two thresholds equal, an episode whose only refusal was its
        // first has its repeat fall due on the very scan that ends it. Here a
        // refusal halfway through restarts the quiet run without moving the
        // repeat, and an episode that has refused nothing for half a minute
        // must not announce itself as still shedding.
        let mut watch = ShedWatch::default();
        watch.observe(wt(0));
        assert_eq!(
            watch.observe(wt(5)),
            ShedTransition::Started { refused: wt(5) }
        );

        for scan in 1..SHED_CLEAR_SCANS / 2 {
            assert_eq!(
                watch.observe(wt(5)),
                ShedTransition::Quiet,
                "quiet scan {scan} of the first stretch"
            );
        }
        // Holds the episode open and restarts its quiet run; far too early to
        // be due a repeat of its own.
        assert_eq!(watch.observe(wt(6)), ShedTransition::Quiet);

        for scan in 1..SHED_CLEAR_SCANS {
            assert_eq!(
                watch.observe(wt(6)),
                ShedTransition::Quiet,
                "quiet scan {scan} of the second stretch, repeat or no repeat"
            );
        }
        assert!(
            matches!(
                watch.observe(wt(6)),
                ShedTransition::Stopped {
                    episode_refused,
                    ..
                } if episode_refused == wt(6)
            ),
            "the episode ends on its quiet minute, carrying both refusals"
        );
    }

    #[test]
    fn the_longest_a_repeat_can_be_delayed_is_one_scan_short_of_two_minutes() {
        // The published cadence — "no more often than once a minute, and the
        // gap can run to almost two" — is two claims, and only the floor of it
        // is pinned elsewhere. This is the ceiling, and it is not a minute: a
        // refusal arriving one scan before the repeat falls due writes nothing
        // and restarts the quiet run the exit is counted on, so the due moment
        // then waits out a whole clear window before a refusing scan comes back
        // to carry it. An operator who reads the doc and sizes an alert's
        // for-duration on one minute of silence would page on a live episode.
        let mut watch = ShedWatch::default();
        let mut total = 1;
        assert_eq!(
            watch.observe(wt(total)),
            ShedTransition::Started { refused: wt(1) }
        );

        // Scans 2..=59: nothing refused, nothing due.
        for scan in 2..SHED_REPEAT_SCANS {
            assert_eq!(
                watch.observe(wt(total)),
                ShedTransition::Quiet,
                "quiet scan {scan}, before the repeat is due"
            );
        }

        // Scan 60, one short of due: written off as an ordinary scan, but the
        // episode's quiet run starts again from here.
        total += 1;
        assert_eq!(watch.observe(wt(total)), ShedTransition::Quiet);

        // Scans 61..=119: the repeat is due throughout and stays unwritten,
        // one scan short of the quiet window that would end the episode.
        for scan in 1..SHED_CLEAR_SCANS {
            assert_eq!(
                watch.observe(wt(total)),
                ShedTransition::Quiet,
                "quiet scan {scan} after the repeat fell due"
            );
        }

        // Scan 120 — the last scan on which a refusal still finds the episode
        // open, and 119 scans after the line that opened it.
        total += 1;
        assert_eq!(
            watch.observe(wt(total)),
            ShedTransition::Persisting {
                refused: wt(1),
                episode_refused: wt(3),
            },
            "the repeat lands on the first refusing scan, however late that is"
        );
    }

    #[test]
    fn the_duration_runs_to_the_last_refusal_and_not_to_the_closing_scan() {
        // Two premises the suite could not tell apart before. That the last
        // refusal moves the end of the episode at all — without it every
        // episode closes as `duration: ZERO`, and an overload lasting an hour
        // reports itself as instantaneous next to the count it refused. And
        // that the quiet minute which proves the episode over stays out of the
        // figure. The single-scan episode elsewhere in this module pins
        // neither: there the first refusal is the last one, and the two
        // instants are equal by construction.
        let opened_at = Instant::now();
        let mut watch = ShedWatch::default();
        assert_eq!(
            watch.observe(wt(1)),
            ShedTransition::Started { refused: wt(1) }
        );

        // A gap worth a figure between the first refusal and the last.
        std::thread::sleep(Duration::from_millis(2));
        assert_eq!(watch.observe(wt(2)), ShedTransition::Quiet);
        let shedding_ended = Instant::now();

        // Then a tail an order of magnitude longer, which must not reach it.
        std::thread::sleep(Duration::from_millis(50));
        for scan in 1..SHED_CLEAR_SCANS {
            assert_eq!(
                watch.observe(wt(2)),
                ShedTransition::Quiet,
                "quiet scan {scan} of the tail"
            );
        }
        let ShedTransition::Stopped { duration, .. } = watch.observe(wt(2)) else {
            panic!("a whole quiet minute ends the episode");
        };

        assert!(
            duration >= Duration::from_millis(2),
            "the episode has to run from its first refusal to its last: {duration:?}"
        );
        // Both instants were taken inside this window, so it bounds the
        // episode however the scheduler behaved — and it excludes the tail,
        // which a duration measured at the closing scan would carry.
        assert!(
            duration <= shedding_ended.duration_since(opened_at),
            "and no further: the quiet minute is not part of it: {duration:?}"
        );
    }

    #[test]
    fn a_drain_and_a_dead_pool_are_not_an_overload_episode() {
        // The wiring between the metric and the rule: the counter read has to
        // be the overload one. `shutting_down` moves on every graceful
        // restart and `pool_unavailable` on a pool that has lost its threads,
        // and an episode announced on either would report a deploy as a
        // traffic spike — and an outage as overload.
        use crate::executor::admission::ShedReason;

        let (metrics, supervisor) = shedding_supervisor();
        let mut watch = ShedWatch::default();
        assert_eq!(
            supervisor.report_shedding(&mut watch),
            ShedTransition::Quiet
        );

        metrics.request_admission_refused(ShedReason::ShuttingDown);
        metrics.request_admission_refused(ShedReason::PoolUnavailable);
        assert_eq!(
            supervisor.report_shedding(&mut watch),
            ShedTransition::Quiet,
            "a drain and a dead pool are not load"
        );

        metrics.request_admission_refused(ShedReason::QueueFull);
        assert_eq!(
            supervisor.report_shedding(&mut watch),
            ShedTransition::Started {
                refused: OverloadRefusals {
                    queue_full: 1,
                    ..OverloadRefusals::default()
                }
            },
            "and the overload reasons still count"
        );
    }

    #[test]
    fn every_overload_reason_opens_an_episode() {
        // Four reasons answer 529 and all four are shed load: a queue full
        // with no budget to wait, a budget spent, a waiting set full in
        // places, and one full in the bytes the parked bodies hold. An
        // episode that only knew about one of them would stay silent through
        // the overloads the other three describe.
        //
        // And each is reported as itself. The line names the reason because
        // the reason names the knob, so one filed under another's name sends
        // the operator to the wrong one with every total still correct.
        use crate::executor::admission::ShedReason;

        let none = OverloadRefusals::default();
        for (reason, refused) in [
            (
                ShedReason::QueueFull,
                OverloadRefusals {
                    queue_full: 1,
                    ..none
                },
            ),
            (
                ShedReason::WaitTimeout,
                OverloadRefusals {
                    wait_timeout: 1,
                    ..none
                },
            ),
            (
                ShedReason::WaitingFull,
                OverloadRefusals {
                    waiting_full: 1,
                    ..none
                },
            ),
            (
                ShedReason::WaitingBytes,
                OverloadRefusals {
                    waiting_bytes: 1,
                    ..none
                },
            ),
        ] {
            let (metrics, supervisor) = shedding_supervisor();
            let mut watch = ShedWatch::default();
            supervisor.report_shedding(&mut watch);
            metrics.request_admission_refused(reason);
            assert_eq!(
                supervisor.report_shedding(&mut watch),
                ShedTransition::Started { refused },
                "{} is shed load, and is reported as itself",
                reason.as_str()
            );
        }
    }

    #[test]
    fn an_episode_keeps_its_reasons_apart_from_scan_to_scan() {
        // The episode is folded one scan at a time, and a fold that crossed
        // the reasons over — a delta taken against another reason's previous
        // reading, a scan added into the wrong field — would leave every
        // total right and the reasons wrong. So each reason here moves on a
        // scan of its own, by an amount no other one does.
        let mut total = OverloadRefusals {
            queue_full: 1,
            ..OverloadRefusals::default()
        };
        let mut watch = ShedWatch::default();
        assert_eq!(
            watch.observe(total),
            ShedTransition::Started { refused: total }
        );
        for _ in 1..SHED_REPEAT_SCANS {
            total.waiting_bytes += 2;
            assert_eq!(watch.observe(total), ShedTransition::Quiet);
        }
        total.wait_timeout += 4;
        let episode = OverloadRefusals {
            queue_full: 1,
            wait_timeout: 4,
            waiting_full: 0,
            waiting_bytes: 2 * (SHED_REPEAT_SCANS - 1),
        };
        assert_eq!(
            watch.observe(total),
            ShedTransition::Persisting {
                refused: OverloadRefusals {
                    wait_timeout: 4,
                    ..OverloadRefusals::default()
                },
                episode_refused: episode,
            }
        );
        total.waiting_full += 8;
        assert_eq!(watch.observe(total), ShedTransition::Quiet);
        for _ in 1..SHED_CLEAR_SCANS {
            assert_eq!(watch.observe(total), ShedTransition::Quiet);
        }
        assert!(
            matches!(
                watch.observe(total),
                ShedTransition::Stopped {
                    episode_refused,
                    ..
                } if episode_refused == OverloadRefusals { waiting_full: 8, ..episode }
            ),
            "the closing line carries every reason the episode refused for"
        );
    }

    #[test]
    fn the_supervisor_reports_no_shedding_without_a_queue_to_watch() {
        // The stub executor has no queue and no admission, so nothing can be
        // refused at one. Reading the counter regardless would be harmless
        // today and a silent dependency on that tomorrow.
        let metrics = Arc::new(Metrics::new_with_workers(4));
        metrics.set_workers_current(4);
        let supervisor =
            Supervisor::with_threshold(Arc::clone(&metrics), 500_000, Duration::from_millis(1));
        let mut watch = ShedWatch::default();

        metrics.request_admission_refused(crate::executor::admission::ShedReason::WaitTimeout);
        assert_eq!(
            supervisor.report_shedding(&mut watch),
            ShedTransition::Quiet
        );

        // Twice, and the second time is the one that matters: a watch folded
        // here would carry the first refusal into `prev_refused` and could
        // only be caught on a later scan. Nothing about this pool changes
        // between the two, so both readings have to be silent.
        metrics.request_admission_refused(crate::executor::admission::ShedReason::WaitTimeout);
        assert_eq!(
            supervisor.report_shedding(&mut watch),
            ShedTransition::Quiet
        );
    }
}
