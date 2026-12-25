//! Thread-local profiling context — shared infrastructure used by APM and
//! (future) profiler plugins. Tracks open and finished spans for the current
//! request, plus precision timestamps in nanoseconds.

pub mod decorators;
pub mod export;
pub mod flush;

pub use flush::{
    get_profiling_mode, is_profiling_paused, profiler_depth_skipped, profiler_rshutdown_flush,
    profiler_was_truncated, set_profiling_mode, set_profiling_paused, snapshot_open_stack,
    OxSpanEvent,
};

use std::cell::{Cell, RefCell};
use std::sync::atomic::{AtomicU16, Ordering};
use std::sync::Arc;
use std::time::{SystemTime, UNIX_EPOCH};

use futures_util::future::Shared;
use futures_util::FutureExt;
use tokio::sync::oneshot;

/// Process-wide cap on the nesting depth of observer-recorded calls
/// (`PROFILER_MAX_DEPTH`). `0` means "no cap".
///
/// Written once by `ProfilerPlugin::init` at startup and snapshotted by
/// [`ProfilingContext::reset`] into each request's context, so the hot
/// path reads a plain field rather than an atomic.
///
/// Never larger than [`flush::OBSERVER_OPEN_FRAMES_MAX`]: the setter
/// below clamps it, as the observer records no call past that many open
/// ones and a larger cap would be reported but never reached.
static MAX_SPAN_DEPTH: AtomicU16 = AtomicU16::new(0);

/// Install the process-wide call-depth cap. `0` disables it. Values
/// above [`flush::OBSERVER_OPEN_FRAMES_MAX`] are clamped to it.
pub fn set_max_span_depth(cap: u16) {
    MAX_SPAN_DEPTH.store(cap.min(flush::OBSERVER_OPEN_FRAMES_MAX), Ordering::Relaxed);
}

/// Read the process-wide call-depth cap. `0` means "no cap".
pub fn max_span_depth() -> u16 {
    MAX_SPAN_DEPTH.load(Ordering::Relaxed)
}

/// Activation mode for a request's profiling context.
///
/// Set once per request via `ProfilingContext::reset` and read back by
/// consumers. Callers (the trigger in `ox_profiler`) decide which
/// mode to pass using widest-wins selection across interested plugins
/// (`ProfileAll` > `ApmOnly` > `Off`); this type does not perform the
/// selection itself.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum ProfilingMode {
    /// No tracing is happening on this request. Between requests or when
    /// no plugin asked for any span collection.
    #[default]
    Off,
    /// Only explicit hook sites (e.g. `#[Trace]` decorator, SQL / HTTP /
    /// exception emitters in the APM plugin) push spans. Matches the
    /// current pre-PR behaviour of the `ox_apm` plugin.
    ApmOnly,
    /// Every PHP function call — user and internal — pushes spans via the
    /// Observer API. Used by the `ox_profiler` plugin.
    ProfileAll,
}

/// Local span ID visible to PHP. `0` is reserved as no-op/invalid.
pub type SpanLocalId = u32;

/// Hex lookup table for fast byte-to-hex conversion.
const HEX_CHARS: &[u8; 16] = b"0123456789abcdef";

/// Semantic category of an event attached to a span. Exporters use this
/// to filter, group, or highlight events differently.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum SpanEventKind {
    /// User-placed mark from `oxphp_profile_mark` or `#[Mark]`.
    Mark,
    /// Database query (SQL) event, typically emitted by the APM hook.
    Sql,
    /// HTTP client call, typically emitted by the APM hook.
    Http,
    /// Exception thrown inside the span.
    Exception,
    /// Slow-threshold event, set when a decorated span exceeded its ms budget.
    Slow,
    /// Memory-spike event, set when a decorated span allocated beyond its KB budget.
    MemorySpike,
    /// Any event that doesn't fit the above categories.
    #[default]
    Custom,
}

/// A named timestamp with attributes, attached to a span.
#[derive(Debug, Clone)]
pub struct SpanEvent {
    pub name: String,
    pub attributes: Vec<(Arc<str>, Arc<str>)>,
    pub timestamp_ns: u64,
    pub kind: SpanEventKind,
}

/// An open span that has not yet finished.
#[derive(Debug)]
pub struct PendingSpan {
    pub local_id: SpanLocalId,
    pub trace_id: Arc<str>,
    pub span_id: Arc<str>,
    pub parent_span_id: Arc<str>,
    pub name: Arc<str>,
    pub start_ns: u64,
    pub attributes: Vec<(Arc<str>, Arc<str>)>,
    pub events: Vec<SpanEvent>,
    /// 0 = Unset, 1 = Ok, 2 = Error.
    pub status_code: u8,
    pub status_message: Option<String>,
    /// CLOCK_THREAD_CPUTIME_ID at begin. Captured from the
    /// observer event's `cpu_ns`. 0 when the span came from a
    /// non-observer path (APM `TraceDecorator`, manual
    /// `oxphp_apm_start`).
    pub cpu_start_ns: u64,
    /// `zend_memory_usage(0)` at begin. 0 when not captured.
    pub mem_enter: i64,
    /// `zend_memory_peak_usage(0)` at begin. 0 when not captured.
    pub mem_peak_enter: i64,
}

/// A completed span ready for export.
#[derive(Debug, Clone)]
pub struct FinishedSpan {
    pub local_id: SpanLocalId,
    pub trace_id: Arc<str>,
    pub span_id: Arc<str>,
    pub parent_span_id: Arc<str>,
    pub name: Arc<str>,
    pub start_ns: u64,
    pub end_ns: u64,
    /// See [`PendingSpan::attributes`] — `Arc<str>` key/value pairs.
    pub attributes: Vec<(Arc<str>, Arc<str>)>,
    pub events: Vec<SpanEvent>,
    /// 0 = Unset, 1 = Ok, 2 = Error.
    pub status_code: u8,
    pub status_message: Option<String>,
    /// `true` if the span was force-closed (not explicitly popped).
    pub leaked: bool,
    /// Delta `CLOCK_THREAD_CPUTIME_ID` = `cpu_end - cpu_start`.
    /// 0 when no CPU measurement was taken (APM-pushed spans).
    /// Computed via `saturating_sub` so clock regressions never
    /// underflow.
    pub cpu_ns: u64,
    /// `zend_memory_usage(0)` at begin / end. Both 0 when
    /// not captured.
    pub mem_enter: i64,
    pub mem_exit: i64,
    /// Max peak observed across begin and end.
    /// `zend_memory_peak_usage` is monotonically non-decreasing
    /// within a request, so the `.max()` is defensive.
    pub mem_peak: i64,
}

/// Owned snapshot of a request's finished spans.
///
/// Produced by `ProfilingContext::finalize`; sent from the PHP worker
/// thread to the Tokio thread through `Arc<SpanTree>` on the oneshot
/// response channel.
#[derive(Debug, Clone)]
pub struct SpanTree {
    /// Finished spans in completion order (leaf spans first, enclosing
    /// spans after). `leaked` flag on an individual span means it was
    /// force-closed during `finalize` rather than naturally popped.
    pub finished: Vec<FinishedSpan>,

    /// Trace ID for this request, copied from the finalized context.
    pub trace_id: Arc<str>,

    /// Root span ID, copied from the finalized context.
    pub root_span_id: Arc<str>,

    /// Mode that was active during collection.
    pub mode: ProfilingMode,

    /// `true` when the C observer stopped recording spans because
    /// `PROFILER_MAX_SPANS` was reached, so this tree holds only the
    /// calls that started before the cap and not the whole call
    /// graph. Carried on the tree because the bridge flag that
    /// reports it is visible only on the PHP worker thread.
    pub truncated: bool,

    /// Calls not recorded because they were nested past
    /// `PROFILER_MAX_DEPTH`, begun while the observer held its limit of open
    /// calls ([`flush::OBSERVER_OPEN_FRAMES_MAX`]), or made inside a call
    /// that was. Their time is in their nearest recorded caller's.
    pub depth_dropped: u32,
}

impl SpanTree {
    /// True if this tree has no spans.
    pub fn is_empty(&self) -> bool {
        self.finished.is_empty()
    }

    /// Number of finished spans.
    pub fn len(&self) -> usize {
        self.finished.len()
    }

    /// Iterate finished spans in completion order.
    pub fn finished_spans(&self) -> &[FinishedSpan] {
        &self.finished
    }
}

/// The span tree of a request whose response left before its script ended —
/// `oxphp_finish_request()`, or a stream whose headers went out with its first
/// flush. `RequestComplete` fires with that response, while the tree is only
/// finalized when the script ends; this resolves to it then.
///
/// Resolves to `None` when the request recorded no span, and when its script
/// never reached the point where requests are finalized, so the sender was
/// dropped unsent. Cloned for each consumer; every clone resolves to the same
/// tree.
#[derive(Clone)]
pub struct LateSpanTree(Shared<oneshot::Receiver<Option<Arc<SpanTree>>>>);

/// The sending half of a [`LateSpanTree`], kept on the PHP worker thread with
/// the request.
pub struct LateSpanTreeSender(oneshot::Sender<Option<Arc<SpanTree>>>);

impl LateSpanTree {
    /// A connected pair: the sender stays with the request, the tree travels
    /// with its early response.
    pub fn channel() -> (LateSpanTreeSender, LateSpanTree) {
        let (tx, rx) = oneshot::channel();
        (LateSpanTreeSender(tx), LateSpanTree(rx.shared()))
    }

    /// Wait for the request's script to end and take its tree.
    pub async fn get(self) -> Option<Arc<SpanTree>> {
        self.0.await.ok().flatten()
    }
}

impl LateSpanTreeSender {
    /// Hand over the finalized tree. A receiver that is gone is not an error:
    /// nothing asked for the tree.
    pub fn send(self, tree: Option<Arc<SpanTree>>) {
        let _ = self.0.send(tree);
    }
}

impl std::fmt::Debug for LateSpanTree {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("LateSpanTree")
    }
}

/// A request's span tree as a completion handler gets it: finished with the
/// response, or still to come because the response left first.
pub enum CompletedSpanTree {
    Ready(Arc<SpanTree>),
    Late(LateSpanTree),
}

impl CompletedSpanTree {
    /// The tree, once the request's script has ended.
    pub async fn get(self) -> Option<Arc<SpanTree>> {
        match self {
            Self::Ready(tree) => Some(tree),
            Self::Late(late) => late.get().await,
        }
    }
}

/// Thread-local stack of open spans plus a finished-spans buffer.
///
/// The `spans` Vec acts as a stack: the last element is the "current" span
/// for implicit operations like `oxphp_trace_attribute('key', 'value')`.
pub struct ProfilingContext {
    pub mode: ProfilingMode,
    spans: Vec<PendingSpan>,
    finished: Vec<FinishedSpan>,
    next_id: SpanLocalId,
    /// Unlike any other context of this thread: local ids start over in each.
    number: u32,
    trace_id: Arc<str>,
    root_span_id: Arc<str>,
    /// The sampled flag of the `traceparent` the request hands on: with
    /// OTel on, its sampler's decision.
    sampled: bool,
    /// The open calls the observer recorded: C-side BEGIN seq, the local
    /// id of its span, and its depth in the call chain — 1 for a call with
    /// no recorded caller. Drained by matching END events arriving via
    /// `apply_events`. Inline-allocated for the common 0–32 open calls.
    seq_to_local: smallvec::SmallVec<[(u64, SpanLocalId, u16); 32]>,
    /// Snapshot of [`max_span_depth`] taken at [`reset`](Self::reset).
    /// `0` = no cap. Read on every observer BEGIN, so it is a field
    /// rather than an atomic load per event.
    max_depth: u16,
    /// Observer BEGINs the depth cap kept out of this request.
    depth_dropped: u32,
    /// Unix time minus `CLOCK_MONOTONIC`, read when the context was last
    /// reset. The observer stamps events on the monotonic clock and
    /// exporters read span times as Unix time; every span edge and mark this
    /// context stamps is the monotonic clock plus this, so a wall-clock step
    /// during the request moves none of its spans against the others.
    clock_offset_ns: u64,
}

impl Default for ProfilingContext {
    fn default() -> Self {
        Self::new()
    }
}

impl ProfilingContext {
    /// Create an empty span stack with pre-allocated capacity.
    ///
    /// `finished` starts at 256 so a ProfileAll trace with a few thousand
    /// spans doesn't reallocate the backing storage a dozen times.
    pub fn new() -> Self {
        Self {
            mode: ProfilingMode::Off,
            spans: Vec::with_capacity(8),
            finished: Vec::with_capacity(256),
            next_id: 1,
            number: next_context_number(),
            trace_id: Arc::default(),
            root_span_id: Arc::default(),
            sampled: false,
            seq_to_local: smallvec::SmallVec::new(),
            max_depth: 0,
            depth_dropped: 0,
            clock_offset_ns: clock_offset_ns(),
        }
    }

    /// An empty context with nothing reserved, to stand on the worker thread
    /// while a suspended request's own context is parked elsewhere.
    ///
    /// Deliberately not [`ProfilingContext::new`]. That one reserves room for
    /// 256 finished spans — around 48 KiB — which is right for the single
    /// context a thread used to have and wrong for this one: worker mode parks
    /// at every await and every hooked read, so the reservation would be made
    /// and thrown away on each of them, and each parked fiber would hold one of
    /// its own besides. What the request that lands here actually records is
    /// what it grows.
    fn parked_placeholder() -> Self {
        Self {
            mode: ProfilingMode::Off,
            spans: Vec::new(),
            finished: Vec::new(),
            next_id: 1,
            number: next_context_number(),
            trace_id: Arc::default(),
            root_span_id: Arc::default(),
            sampled: false,
            seq_to_local: smallvec::SmallVec::new(),
            max_depth: 0,
            depth_dropped: 0,
            clock_offset_ns: clock_offset_ns(),
        }
    }

    /// Reset the stack for a new request, clearing all spans and setting
    /// the profiling mode + trace context. `sampled` is what the flags of
    /// the request's `traceparent` say.
    pub fn reset(
        &mut self,
        mode: ProfilingMode,
        trace_id: Arc<str>,
        root_span_id: Arc<str>,
        sampled: bool,
    ) {
        self.mode = mode;
        self.spans.clear();
        self.finished.clear();
        self.seq_to_local.clear();
        self.next_id = 1;
        self.number = next_context_number();
        self.trace_id = trace_id;
        self.root_span_id = root_span_id;
        self.sampled = sampled;
        self.max_depth = max_span_depth();
        self.depth_dropped = 0;
        self.clock_offset_ns = clock_offset_ns();
    }

    /// Now, on the scale this context dates its spans by.
    fn now(&self) -> u64 {
        monotonic_ns().wrapping_add(self.clock_offset_ns)
    }

    /// Push a new child span of the topmost open span, with full metric
    /// capture. `start_ns` is on this context's scale: Unix nanoseconds as
    /// the monotonic clock advances them (see `clock_offset_ns`).
    ///
    /// `name` is an already-interned `Arc<str>` — the observer hot
    /// path reuses names from the thread-local `read_name` cache, so
    /// a BEGIN on a repeat function name is a relaxed refcount bump
    /// with no allocation. Decorator callers wrap a freshly-built
    /// `String` via `Arc::from(s)`.
    pub fn push_with_metrics(
        &mut self,
        name: Arc<str>,
        attributes: Vec<(Arc<str>, Arc<str>)>,
        start_ns: u64,
        cpu_start_ns: u64,
        mem_enter: i64,
        mem_peak_enter: i64,
    ) -> SpanLocalId {
        let parent_span_id = self
            .spans
            .last()
            .map(|s| Arc::clone(&s.span_id))
            .unwrap_or_else(|| Arc::clone(&self.root_span_id));
        self.push_under(
            parent_span_id,
            name,
            attributes,
            start_ns,
            cpu_start_ns,
            mem_enter,
            mem_peak_enter,
        )
    }

    #[allow(clippy::too_many_arguments)]
    fn push_under(
        &mut self,
        parent_span_id: Arc<str>,
        name: Arc<str>,
        attributes: Vec<(Arc<str>, Arc<str>)>,
        start_ns: u64,
        cpu_start_ns: u64,
        mem_enter: i64,
        mem_peak_enter: i64,
    ) -> SpanLocalId {
        let local_id = self.next_id;
        self.next_id = self.next_id.wrapping_add(1);
        if self.next_id == 0 {
            self.next_id = 1;
        }

        let span_id = generate_span_id();

        self.spans.push(PendingSpan {
            local_id,
            trace_id: Arc::clone(&self.trace_id),
            span_id,
            parent_span_id,
            name,
            start_ns,
            attributes,
            events: Vec::new(),
            status_code: 0,
            status_message: None,
            cpu_start_ns,
            mem_enter,
            mem_peak_enter,
        });

        local_id
    }

    /// Push a new child span onto the stack.
    ///
    /// The parent is the topmost open span, or `root_span_id` if the stack
    /// is empty. Returns the local ID assigned to the new span.
    ///
    /// Starts now and zero-inits the CPU / memory fields.
    #[inline]
    pub fn push(&mut self, name: Arc<str>, attributes: Vec<(Arc<str>, Arc<str>)>) -> SpanLocalId {
        let now = self.now();
        self.push_with_metrics(name, attributes, now, 0, 0, 0)
    }

    /// Pop a span by local ID with full metric capture.
    /// Computes `cpu_ns` as `cpu_end_ns - cpu_start_ns` (saturating
    /// to handle clock regressions) and stores `mem_exit` plus
    /// `mem_peak = max(peak_enter, peak_exit)` on the resulting
    /// FinishedSpan.
    ///
    /// `end_ns` is on this context's scale, as `start_ns` is for
    /// [`Self::push_with_metrics`].
    ///
    /// Fast-path: when the topmost open span is the one being popped
    /// (the LIFO common case) this is O(1). Out-of-order closes fall
    /// back to a linear scan + shift which is O(depth) — capped by the
    /// observer's open-call limit.
    ///
    /// Returns `None` if no span with the given `local_id` is found.
    pub fn pop_with_metrics(
        &mut self,
        local_id: SpanLocalId,
        end_ns: u64,
        cpu_end_ns: u64,
        mem_exit: i64,
        mem_peak_exit: i64,
    ) -> Option<()> {
        let pending = if self.spans.last().is_some_and(|s| s.local_id == local_id) {
            self.spans.pop().expect("last() was Some")
        } else {
            let idx = self.spans.iter().position(|s| s.local_id == local_id)?;
            self.spans.remove(idx)
        };
        let cpu_ns = cpu_end_ns.saturating_sub(pending.cpu_start_ns);
        let mem_peak = pending.mem_peak_enter.max(mem_peak_exit);
        self.finished.push(FinishedSpan {
            local_id: pending.local_id,
            trace_id: pending.trace_id,
            span_id: pending.span_id,
            parent_span_id: pending.parent_span_id,
            name: pending.name,
            start_ns: pending.start_ns,
            end_ns,
            attributes: pending.attributes,
            events: pending.events,
            status_code: pending.status_code,
            status_message: pending.status_message,
            leaked: false,
            cpu_ns,
            mem_enter: pending.mem_enter,
            mem_exit,
            mem_peak,
        });
        Some(())
    }

    /// Pop a span by local ID, moving it to the finished list.
    ///
    /// Returns `None` if no span with the given `local_id` is found.
    ///
    /// Ends now and zero-inits CPU / memory.
    #[inline]
    pub fn pop(&mut self, local_id: SpanLocalId) -> Option<()> {
        let now = self.now();
        self.pop_with_metrics(local_id, now, 0, 0, 0)
    }

    /// Returns a mutable reference to the topmost open span.
    pub fn current_mut(&mut self) -> Option<&mut PendingSpan> {
        self.spans.last_mut()
    }

    /// Returns a read-only reference to the topmost open span.
    pub fn current(&self) -> Option<&PendingSpan> {
        self.spans.last()
    }

    /// `local_id` with the context it belongs to, for a holder that can outlive
    /// the request; see [`Self::local_id_of`].
    pub fn span_token(&self, local_id: SpanLocalId) -> u64 {
        u64::from(self.number) << 32 | u64::from(local_id)
    }

    /// The local id a [`Self::span_token`] was made from, or `None` when that
    /// was in another context.
    pub fn local_id_of(&self, token: u64) -> Option<SpanLocalId> {
        (token >> 32 == u64::from(self.number)).then_some(token as u32)
    }

    /// The [`Self::span_token`] of the topmost open span; with none open, one
    /// that names no span.
    pub fn current_token(&self) -> u64 {
        self.span_token(self.current().map_or(0, |span| span.local_id))
    }

    /// Add `event` to the span `token` names, open or finished. Dropped when
    /// that span is of another context.
    pub fn add_event(&mut self, token: u64, event: SpanEvent) {
        let Some(local_id) = self.local_id_of(token) else {
            return;
        };
        if let Some(span) = self.get_mut(local_id) {
            span.events.push(event);
        } else if let Some(span) = self
            .finished
            .iter_mut()
            .rev()
            .find(|span| span.local_id == local_id)
        {
            span.events.push(event);
        }
    }

    /// Find a specific open span by local ID.
    pub fn get_mut(&mut self, local_id: SpanLocalId) -> Option<&mut PendingSpan> {
        self.spans.iter_mut().find(|s| s.local_id == local_id)
    }

    /// Force-close all open spans, marking them as leaked.
    ///
    /// Returns the number of spans that were force-closed.
    pub fn force_close_all(&mut self) -> usize {
        let count = self.spans.len();
        let now = self.now();
        // Nothing is open once this returns, so the observer-frame
        // accounting is settled too. Clearing it here rather than
        // leaving it to `reset` keeps a finished request's open frames
        // from being named as parents by whatever runs next on this
        // thread, on any path where `reset` does not run first.
        self.seq_to_local.clear();
        for pending in self.spans.drain(..) {
            self.finished.push(FinishedSpan {
                local_id: pending.local_id,
                trace_id: pending.trace_id,
                span_id: pending.span_id,
                parent_span_id: pending.parent_span_id,
                name: pending.name,
                start_ns: pending.start_ns,
                end_ns: now,
                attributes: pending.attributes,
                events: pending.events,
                status_code: pending.status_code,
                status_message: pending.status_message,
                leaked: true,
                // Leaked spans never had a clean END; emit
                // zero metrics rather than fabricating delta values.
                cpu_ns: 0,
                mem_enter: pending.mem_enter,
                mem_exit: 0,
                mem_peak: pending.mem_peak_enter,
            });
        }
        count
    }

    /// Whether a mark or metric has a profile to go to: under `ApmOnly`
    /// the open spans are APM's, and after `stop()` they are calls the
    /// profile is no longer following.
    fn profiling_now(&self) -> bool {
        self.mode == ProfilingMode::ProfileAll && !is_profiling_paused()
    }

    /// Attach a `Mark`-kind event to the topmost open span. No-op
    /// when no span is open or this request is not being profiled;
    /// see [`attach_mark`] for the call that also drains the observer.
    pub fn attach_mark_on_current(&mut self, name: String, attributes: Vec<(Arc<str>, Arc<str>)>) {
        if !self.profiling_now() {
            return;
        }
        let now = self.now();
        if let Some(span) = self.current_mut() {
            span.events.push(SpanEvent {
                name,
                attributes,
                timestamp_ns: now,
                kind: SpanEventKind::Mark,
            });
        }
    }

    /// Attach a metric attribute (`metric.<name>` = `<value>`) to
    /// the topmost open span. No-op when no span is open or this
    /// request is not being profiled. Value is rendered with the
    /// default `{value}` formatter so integers print as `1234` and
    /// floats as `9.99`.
    pub fn attach_metric_on_current(&mut self, name: &str, value: f64) {
        if !self.profiling_now() {
            return;
        }
        if let Some(span) = self.current_mut() {
            let key: Arc<str> = Arc::from(format!("metric.{name}"));
            let val: Arc<str> = Arc::from(format!("{value}"));
            span.attributes.push((key, val));
        }
    }

    /// The span an observer BEGIN hangs under, as the observer placed it,
    /// and the chain depth of the recorded call it was made in (0 for
    /// none). `None` when that call was not recorded here: the BEGIN is
    /// inside a subtree the depth cap kept out.
    fn observer_parent(&self, ev: &OxSpanEvent) -> Option<(Arc<str>, u16)> {
        let open = |seq: u64| {
            self.seq_to_local
                .iter()
                .rfind(|&&(s, _, _)| s == seq)
                .map(|&(_, local_id, depth)| (local_id, depth))
        };
        let span_or_root = |span: Option<&PendingSpan>| {
            span.map_or_else(
                || Arc::clone(&self.root_span_id),
                |s| Arc::clone(&s.span_id),
            )
        };
        let depth_of_parent = || match ev.parent_seq {
            0 => Some(0),
            seq => open(seq).map(|(_, depth)| depth),
        };
        match ev.parent_kind {
            flush::SPAN_PARENT_SEQ => {
                let (local_id, depth) = open(ev.parent_seq)?;
                let span = self.spans.iter().find(|s| s.local_id == local_id)?;
                Some((Arc::clone(&span.span_id), depth))
            }
            flush::SPAN_PARENT_NONE => Some((
                span_or_root(
                    self.spans
                        .iter()
                        .rev()
                        .find(|s| !self.seq_to_local.iter().any(|&(_, l, _)| l == s.local_id)),
                ),
                0,
            )),
            // The parent is the newest call the observer recorded, and a
            // span opened since — a decorator's — sits between the two.
            _ => Some((span_or_root(self.spans.last()), depth_of_parent()?)),
        }
    }

    /// Apply a batch of `OxSpanEvent`s drained from the C-side observer's
    /// ring buffer. BEGIN events `push` a new span and remember the
    /// `seq → local_id` mapping; END events look up the matching span
    /// by `seq` and `pop` it.
    ///
    /// END events without a matching BEGIN are silently dropped —
    /// nothing counts them. BEGIN events without a matching
    /// END remain open and are force-closed by `finalize` with
    /// `leaked = true`.
    ///
    /// Skipped wholesale when `mode != ProfileAll` — defensive against
    /// a stale flush that arrives after a mode change. Should not
    /// happen because `set_profiling_mode(OFF)` resets `buf_len` on
    /// the C side, but the check is cheap.
    pub fn apply_events(&mut self, events: &[OxSpanEvent]) {
        if self.mode != ProfilingMode::ProfileAll {
            return;
        }
        for ev in events {
            match ev.kind {
                flush::SPAN_EVENT_KIND_BEGIN => {
                    // PROFILER_MAX_DEPTH. A call nested deeper than the cap
                    // is not recorded, and neither is anything it calls:
                    // their parent is not open here. The parent's exclusive
                    // time absorbs the subtree. The call has already been
                    // charged against `PROFILER_MAX_SPANS` by then, upstream
                    // in the observer; `depth_dropped` is what accounts for
                    // it. Depth runs along the call chain, a fiber's first
                    // call one below the call that started or resumed it, so
                    // a suspended fiber's open calls take no level from the
                    // context that resumes it.
                    let parent = self
                        .observer_parent(ev)
                        .filter(|&(_, depth)| self.max_depth == 0 || depth < self.max_depth);
                    let Some((parent_span_id, parent_depth)) = parent else {
                        self.depth_dropped = self.depth_dropped.saturating_add(1);
                        continue;
                    };
                    let name = flush::read_name(ev);
                    let local_id = self.push_under(
                        parent_span_id,
                        name,
                        Vec::new(),
                        ev.ts_ns.wrapping_add(self.clock_offset_ns),
                        ev.cpu_ns,
                        ev.mem,
                        ev.mem_peak,
                    );
                    // Saturating: an overflow would unwind out of the
                    // `extern "C"` flush.
                    self.seq_to_local
                        .push((ev.seq, local_id, parent_depth.saturating_add(1)));
                }
                flush::SPAN_EVENT_KIND_END => {
                    if ev.seq == 0 {
                        // Names no call: the bridge numbers calls from 1.
                        continue;
                    }
                    if let Some(pos) = self.seq_to_local.iter().rposition(|&(s, _, _)| s == ev.seq)
                    {
                        let (_, local_id, _) = self.seq_to_local.swap_remove(pos);
                        let _ = self.pop_with_metrics(
                            local_id,
                            ev.ts_ns.wrapping_add(self.clock_offset_ns),
                            ev.cpu_ns,
                            ev.mem,
                            ev.mem_peak,
                        );
                    }
                    // Otherwise: unmatched END → drop silently.
                }
                _ => {
                    // Unknown kind tag — ignore for forward compat.
                }
            }
        }
    }

    /// [`finalize`](Self::finalize) when the request finished a span, without
    /// building a tree only to drop it when it did not — the usual case under
    /// `ApmOnly`.
    pub fn finalize_nonempty(&mut self) -> Option<Arc<SpanTree>> {
        self.force_close_all();
        if self.finished.is_empty() {
            return None;
        }
        Some(self.finalize())
    }

    /// Close all currently-open spans (marking them `leaked = true`),
    /// drain the finished list, and return an owned `Arc<SpanTree>` ready
    /// to be sent across the Tokio channel.
    ///
    /// After this call the context is left in a "reset-needed" state: its
    /// `spans` and `finished` lists are empty, but `trace_id`, `root_span_id`,
    /// and `mode` are preserved so callers can inspect them.
    pub fn finalize(&mut self) -> Arc<SpanTree> {
        let leaked_count = self.force_close_all();
        let _ = leaked_count; // retained for future metrics

        let finished = std::mem::take(&mut self.finished);
        Arc::new(SpanTree {
            finished,
            trace_id: Arc::clone(&self.trace_id),
            root_span_id: Arc::clone(&self.root_span_id),
            mode: self.mode,
            // Read here rather than at the consumer: the bridge keeps
            // the flag in per-thread profiler state, and finalize is
            // the last point that runs on the PHP worker thread while
            // it still holds this request's value — the executors call
            // `set_profiling_mode(Off)`, which clears it, immediately
            // after.
            truncated: crate::profiling::profiler_was_truncated(),
            depth_dropped: std::mem::take(&mut self.depth_dropped)
                .saturating_add(crate::profiling::profiler_depth_skipped()),
        })
    }

    /// Drain all finished spans for export.
    pub fn take_finished(&mut self) -> Vec<FinishedSpan> {
        std::mem::take(&mut self.finished)
    }

    /// Number of currently open spans.
    pub fn open_count(&self) -> usize {
        self.spans.len()
    }

    /// Number of finished spans waiting to be drained.
    pub fn finished_count(&self) -> usize {
        self.finished.len()
    }

    /// The trace ID for the current request.
    pub fn trace_id(&self) -> &str {
        &self.trace_id
    }

    /// The root span ID for the current request.
    pub fn root_span_id(&self) -> &str {
        &self.root_span_id
    }

    /// The sampled flag of the request's `traceparent`; see [`Self::reset`].
    pub fn sampled(&self) -> bool {
        self.sampled
    }

    /// True when this context holds nothing a request would miss: no mode
    /// was set for it and neither the open stack nor the finished buffer
    /// has anything in it.
    fn is_idle(&self) -> bool {
        self.mode == ProfilingMode::Off && self.spans.is_empty() && self.finished.is_empty()
    }
}

/// Move this thread's profiling context off the thread, leaving an empty one
/// behind. Returns `None` when there was nothing to move: no mode set and
/// nothing recorded.
///
/// That case does not arise in a build that can run PHP. The `php` feature
/// pulls in `plugin-apm`, and with APM compiled every request gets
/// `ProfilingMode::ApmOnly` as its floor — plugins only raise it — so a
/// request's context is never left at `Off` and every suspension parks. The
/// `None` arm is what a thread that has never served a request looks like,
/// and it is why the placeholder left behind reserves nothing: see
/// [`ProfilingContext::parked_placeholder`].
///
/// Paired with [`restore_profiling_context`] by the fiber TLS slot: the context
/// is one per worker thread, and a worker multiplexing requests resets it for
/// each one it admits, so a request parked across another's start would come
/// back to that request's span stack — with its own spans already cleared out
/// of it and its finished ones about to be carried off by whoever finalizes
/// first.
pub fn take_profiling_context() -> Option<ProfilingContext> {
    PROFILING_CONTEXT.with(|cell| {
        let mut ctx = cell.borrow_mut();
        if ctx.is_idle() {
            return None;
        }
        Some(std::mem::replace(
            &mut *ctx,
            ProfilingContext::parked_placeholder(),
        ))
    })
}

/// Put a parked request's profiling context back on the thread. A `None` —
/// a fiber that parked with nothing to take — installs an empty context:
/// whatever stands on the thread belongs to another request.
pub fn restore_profiling_context(ctx: Option<ProfilingContext>) {
    let ctx = ctx.unwrap_or_else(ProfilingContext::parked_placeholder);
    PROFILING_CONTEXT.with(|cell| {
        *cell.borrow_mut() = ctx;
    });
}

/// Return the current time as Unix epoch nanoseconds.
pub fn now_ns() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos() as u64
}

/// `CLOCK_MONOTONIC` in nanoseconds: the clock the bridge observer stamps
/// its events with.
fn monotonic_ns() -> u64 {
    let mut ts = libc::timespec {
        tv_sec: 0,
        tv_nsec: 0,
    };
    // SAFETY: `ts` is a valid, writable timespec for the duration of the
    // call, and CLOCK_MONOTONIC exists on every target this builds for.
    unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut ts) };
    (ts.tv_sec as u64)
        .wrapping_mul(1_000_000_000)
        .wrapping_add(ts.tv_nsec as u64)
}

/// What to add to a `CLOCK_MONOTONIC` reading to get Unix time.
fn clock_offset_ns() -> u64 {
    now_ns().wrapping_sub(monotonic_ns())
}

/// Draw a fresh 64-bit seed from the OS RNG. Called once per thread
/// by the `SPAN_ID_RNG` initializer.
fn seed_span_rng() -> u64 {
    let mut raw = [0u8; 8];
    getrandom::fill(&mut raw).expect("getrandom failed");
    u64::from_le_bytes(raw)
}

/// Advance a splitmix64 state in place and return the mixed 64-bit
/// output. Canonical constants — golden-ratio increment, two mixing
/// multipliers, and 30/27/31 shifts (pinned by
/// `test_splitmix64_matches_canonical_vectors`). Full 2^64 period,
/// bijective, and robust to a zero state.
#[inline]
fn splitmix64(state: &mut u64) -> u64 {
    *state = state.wrapping_add(0x9E37_79B9_7F4A_7C15);
    let mut z = *state;
    z = (z ^ (z >> 30)).wrapping_mul(0xBF58_476D_1CE4_E5B9);
    z = (z ^ (z >> 27)).wrapping_mul(0x94D0_49BB_1331_11EB);
    z ^ (z >> 31)
}

/// Generate a 16-char lowercase hex span ID from a per-thread PRNG.
///
/// Advances the thread-local splitmix64 state (seeded once from OS
/// entropy) and hex-encodes its 64-bit output. Independent per-thread
/// seeds make child span IDs statistically unique across workers,
/// processes, and hosts participating in one distributed trace —
/// matching the W3C Trace Context recommendation of a random 8-byte
/// span-id, and the source used for root spans
/// (`trace_context::generate_span_id`). The PRNG avoids a syscall on
/// the `ProfileAll` hot path, where every PHP call opens a span.
///
/// One heap allocation — hex-encode straight from the stack buffer
/// into `Arc<str>`.
fn generate_span_id() -> Arc<str> {
    // Advance the per-thread splitmix64 state. It is a full-period
    // bijection, so consecutive draws never repeat within a 2^64 period.
    let raw = SPAN_ID_RNG
        .with(|cell| {
            let mut state = cell.get();
            let out = splitmix64(&mut state);
            cell.set(state);
            out
        })
        .to_be_bytes();

    let mut buf = [0u8; 16];
    for (i, byte) in raw.iter().enumerate() {
        buf[i * 2] = HEX_CHARS[(byte >> 4) as usize];
        buf[i * 2 + 1] = HEX_CHARS[(byte & 0x0f) as usize];
    }
    // SAFETY: HEX_CHARS is ASCII-only, so `buf` is guaranteed valid
    // UTF-8. Going through `from_utf8_unchecked` avoids a redundant
    // validation pass in `Arc::<str>::from`.
    Arc::from(unsafe { std::str::from_utf8_unchecked(&buf) })
}

/// A context never leaves its thread, so counting per thread is enough.
fn next_context_number() -> u32 {
    thread_local! {
        static LAST: std::cell::Cell<u32> = const { std::cell::Cell::new(0) };
    }
    LAST.with(|last| {
        last.set(last.get().wrapping_add(1));
        last.get()
    })
}

/// Runs `f` on the running request's context, for code that opens or closes a
/// span or reads which one is on top. The observer buffers its events, so it is
/// drained first: otherwise the top of the stack is the last call it flushed,
/// not the innermost one open now, and a call still in the buffer hangs under
/// whatever is on top when it leaves it. Not to be called with
/// [`PROFILING_CONTEXT`] borrowed, as the drain borrows it.
pub fn with_drained_context<R>(f: impl FnOnce(&mut ProfilingContext) -> R) -> R {
    profiler_rshutdown_flush();
    PROFILING_CONTEXT.with(|cell| f(&mut cell.borrow_mut()))
}

/// Attach a `Mark` event to the topmost open span, for `OxPHP\Profile\mark()`
/// and `#[Mark]`.
pub fn attach_mark(name: String, attributes: Vec<(Arc<str>, Arc<str>)>) {
    with_drained_context(|ctx| ctx.attach_mark_on_current(name, attributes));
}

/// [`attach_mark`]'s counterpart for `OxPHP\Profile\metric()`.
pub fn attach_metric(name: &str, value: f64) {
    with_drained_context(|ctx| ctx.attach_metric_on_current(name, value));
}

thread_local! {
    /// Per-worker-thread profiling context. One slot, and in worker mode a
    /// thread carries several requests at once — so what stands here is the
    /// context of the request currently running, not of every request the
    /// thread holds. A request that suspends takes its own away with it; see
    /// [`take_profiling_context`].
    pub static PROFILING_CONTEXT: RefCell<ProfilingContext> = RefCell::new(ProfilingContext::new());

    /// Per-thread splitmix64 state for span-ID generation, seeded once
    /// from OS entropy on first use. Independent seeds per thread,
    /// process, and host keep child span IDs statistically unique
    /// across a distributed trace (W3C recommends a random 8-byte
    /// span-id). Not cryptographically unpredictable — span IDs are
    /// join keys, not secrets.
    static SPAN_ID_RNG: Cell<u64> = Cell::new(seed_span_rng());
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_push_pop_basic() {
        let mut stack = ProfilingContext::new();
        stack.reset(
            ProfilingMode::ApmOnly,
            "trace123".into(),
            "root456".into(),
            true,
        );

        let id = stack.push("my-span".into(), vec![]);
        assert_eq!(id, 1);
        assert_eq!(stack.open_count(), 1);

        stack.pop(id).expect("pop should succeed");
        assert_eq!(stack.open_count(), 0);
        assert_eq!(stack.finished_count(), 1);

        let finished = stack.take_finished();
        assert_eq!(finished.len(), 1);
        assert_eq!(finished[0].name.as_ref(), "my-span");
        assert_eq!(finished[0].trace_id.as_ref(), "trace123");
        assert_eq!(finished[0].parent_span_id.as_ref(), "root456");
        assert!(!finished[0].leaked);
    }

    #[test]
    fn test_nested_parent_tracking() {
        let mut stack = ProfilingContext::new();
        stack.reset(
            ProfilingMode::ApmOnly,
            "trace-abc".into(),
            "root-def".into(),
            true,
        );

        let outer = stack.push("outer".into(), vec![]);
        let outer_span_id = Arc::clone(&stack.current().unwrap().span_id);

        let inner = stack.push("inner".into(), vec![]);
        let inner_parent = Arc::clone(&stack.current().unwrap().parent_span_id);

        // Inner's parent should be outer's span_id.
        assert_eq!(inner_parent, outer_span_id);

        stack.pop(inner).unwrap();
        stack.pop(outer).unwrap();

        let finished = stack.take_finished();
        assert_eq!(finished.len(), 2);
        // Inner was popped first.
        assert_eq!(finished[0].name.as_ref(), "inner");
        assert_eq!(finished[0].parent_span_id, outer_span_id);
        assert_eq!(finished[1].name.as_ref(), "outer");
        assert_eq!(finished[1].parent_span_id.as_ref(), "root-def");
    }

    #[test]
    fn test_force_close_marks_leaked() {
        let mut stack = ProfilingContext::new();
        stack.reset(ProfilingMode::ApmOnly, "t1".into(), "r1".into(), true);

        stack.push("span-a".into(), vec![]);
        stack.push("span-b".into(), vec![]);
        assert_eq!(stack.open_count(), 2);

        let closed = stack.force_close_all();
        assert_eq!(closed, 2);
        assert_eq!(stack.open_count(), 0);
        assert_eq!(stack.finished_count(), 2);

        let finished = stack.take_finished();
        assert!(finished[0].leaked);
        assert!(finished[1].leaked);
    }

    #[test]
    fn test_pop_nonexistent_returns_none() {
        let mut stack = ProfilingContext::new();
        stack.reset(ProfilingMode::ApmOnly, "t".into(), "r".into(), true);

        assert!(stack.pop(999).is_none());

        let id = stack.push("s".into(), vec![]);
        assert!(stack.pop(id + 1).is_none());
    }

    #[test]
    fn test_reset_clears_all() {
        let mut stack = ProfilingContext::new();
        stack.reset(ProfilingMode::ApmOnly, "t1".into(), "r1".into(), true);

        let id1 = stack.push("a".into(), vec![]);
        stack.pop(id1).unwrap();
        stack.push("b".into(), vec![]);

        assert_eq!(stack.open_count(), 1);
        assert_eq!(stack.finished_count(), 1);

        stack.reset(ProfilingMode::ApmOnly, "t2".into(), "r2".into(), true);
        assert_eq!(stack.open_count(), 0);
        assert_eq!(stack.finished_count(), 0);
        assert_eq!(stack.trace_id(), "t2");
        assert_eq!(stack.root_span_id(), "r2");
        assert_eq!(stack.mode, ProfilingMode::ApmOnly);
    }

    #[test]
    fn test_default_mode_is_off() {
        let stack = ProfilingContext::new();
        assert_eq!(stack.mode, ProfilingMode::Off);
    }

    #[test]
    fn test_reset_preserves_mode_argument() {
        let mut stack = ProfilingContext::new();
        stack.reset(ProfilingMode::ProfileAll, "t".into(), "r".into(), true);
        assert_eq!(stack.mode, ProfilingMode::ProfileAll);
        stack.reset(ProfilingMode::Off, "t2".into(), "r2".into(), true);
        assert_eq!(stack.mode, ProfilingMode::Off);
    }

    #[test]
    fn test_current_mut() {
        let mut stack = ProfilingContext::new();
        stack.reset(ProfilingMode::ApmOnly, "t".into(), "r".into(), true);

        let id = stack.push("span".into(), vec![]);
        stack
            .current_mut()
            .unwrap()
            .attributes
            .push(("key".into(), "value".into()));

        stack.pop(id).unwrap();
        let finished = stack.take_finished();
        assert_eq!(finished[0].attributes.len(), 1);
        assert_eq!(finished[0].attributes[0].0.as_ref(), "key");
        assert_eq!(finished[0].attributes[0].1.as_ref(), "value");
    }

    #[test]
    fn test_get_mut_specific_span() {
        let mut stack = ProfilingContext::new();
        stack.reset(ProfilingMode::ApmOnly, "t".into(), "r".into(), true);

        let outer_id = stack.push("outer".into(), vec![]);
        let _inner_id = stack.push("inner".into(), vec![]);

        // Modify the outer span by ID while inner is on top.
        stack
            .get_mut(outer_id)
            .unwrap()
            .attributes
            .push(("modified".into(), "yes".into()));

        // Verify it was modified.
        let outer = stack.get_mut(outer_id).unwrap();
        assert_eq!(outer.attributes.len(), 1);
        assert_eq!(outer.attributes[0].0.as_ref(), "modified");
    }

    #[test]
    fn test_span_id_zero_skipped() {
        let mut stack = ProfilingContext::new();
        stack.reset(ProfilingMode::ApmOnly, "t".into(), "r".into(), true);

        // First push should return 1, not 0.
        let id = stack.push("first".into(), vec![]);
        assert_eq!(id, 1);
    }

    #[test]
    fn test_splitmix64_matches_canonical_vectors() {
        // Known-answer test: guards the generator constants and shift
        // amounts against a typo that the randomness check in
        // `test_child_span_ids_are_random_lowercase_hex` cannot detect —
        // a wrong constant still yields random-looking hex. These are the
        // canonical splitmix64 outputs for an initial state of 0.
        let mut state = 0u64;
        assert_eq!(splitmix64(&mut state), 0xe220_a839_7b1d_cdaf);
        assert_eq!(splitmix64(&mut state), 0x6e78_9e6a_a1b9_65f4);
        assert_eq!(splitmix64(&mut state), 0x06c4_5d18_8009_454f);
        assert_eq!(splitmix64(&mut state), 0xf88b_b8a8_724c_81ec);
        assert_eq!(splitmix64(&mut state), 0x1b39_896a_51a8_749b);
    }

    #[test]
    fn test_child_span_ids_are_random_lowercase_hex() {
        // Regression guard: child span_ids must be random 16-hex, not the
        // former sequential counter (0000000000000001, 0000000000000002, …).
        let mut stack = ProfilingContext::new();
        stack.reset(ProfilingMode::ApmOnly, "trace".into(), "root".into(), true);

        let mut seen = std::collections::HashSet::new();
        for _ in 0..64 {
            let id = stack.push("s".into(), vec![]);
            let sid = Arc::clone(&stack.get_mut(id).unwrap().span_id);
            assert_eq!(sid.len(), 16, "span id is 16 hex chars: {sid}");
            assert!(
                sid.chars()
                    .all(|c| c.is_ascii_hexdigit() && !c.is_ascii_uppercase()),
                "span id is lowercase hex: {sid}"
            );
            assert_ne!(
                sid.as_ref(),
                "0000000000000001",
                "span id is not the old sequential counter"
            );
            assert!(seen.insert(sid.to_string()), "span ids are unique: {sid}");
        }
    }

    #[test]
    fn test_attributes_in_push() {
        let mut stack = ProfilingContext::new();
        stack.reset(ProfilingMode::ApmOnly, "t".into(), "r".into(), true);

        let attrs = vec![
            ("db.system".into(), "mysql".into()),
            ("db.name".into(), "users".into()),
        ];
        let id = stack.push("db-query".into(), attrs);
        stack.pop(id).unwrap();

        let finished = stack.take_finished();
        assert_eq!(finished[0].attributes.len(), 2);
        assert_eq!(finished[0].attributes[0].0.as_ref(), "db.system");
        assert_eq!(finished[0].attributes[0].1.as_ref(), "mysql");
        assert_eq!(finished[0].attributes[1].0.as_ref(), "db.name");
        assert_eq!(finished[0].attributes[1].1.as_ref(), "users");
    }

    #[test]
    fn test_finalize_returns_tree_with_finished_spans() {
        let mut stack = ProfilingContext::new();
        stack.reset(
            ProfilingMode::ApmOnly,
            "trace-x".into(),
            "root-y".into(),
            true,
        );
        let a = stack.push("a".into(), vec![]);
        stack.pop(a).unwrap();
        let b = stack.push("b".into(), vec![]);
        stack.pop(b).unwrap();

        let tree = stack.finalize();
        assert_eq!(tree.len(), 2);
        assert_eq!(tree.finished_spans()[0].name.as_ref(), "a");
        assert_eq!(tree.finished_spans()[1].name.as_ref(), "b");
        assert_eq!(tree.trace_id.as_ref(), "trace-x");
        assert_eq!(tree.root_span_id.as_ref(), "root-y");
        assert_eq!(tree.mode, ProfilingMode::ApmOnly);
        assert!(!tree.is_empty());
    }

    #[test]
    fn test_finalize_force_closes_open_spans_as_leaked() {
        let mut stack = ProfilingContext::new();
        stack.reset(ProfilingMode::ApmOnly, "t".into(), "r".into(), true);
        stack.push("still-open".into(), vec![]);

        let tree = stack.finalize();
        assert_eq!(tree.len(), 1);
        assert!(tree.finished_spans()[0].leaked);
    }

    #[test]
    fn test_finalize_empty_tree() {
        let mut stack = ProfilingContext::new();
        stack.reset(ProfilingMode::Off, "t".into(), "r".into(), true);
        let tree = stack.finalize();
        assert!(tree.is_empty());
        assert_eq!(tree.len(), 0);
    }

    #[test]
    fn test_finalize_leaves_context_empty_but_preserves_metadata() {
        let mut stack = ProfilingContext::new();
        stack.reset(
            ProfilingMode::ProfileAll,
            "keep-me".into(),
            "preserved".into(),
            true,
        );
        let id = stack.push("f".into(), vec![]);
        stack.pop(id).unwrap();

        let _tree = stack.finalize();
        assert_eq!(stack.finished_count(), 0);
        assert_eq!(stack.open_count(), 0);
        // Metadata preserved:
        assert_eq!(stack.trace_id(), "keep-me");
        assert_eq!(stack.root_span_id(), "preserved");
        assert_eq!(stack.mode, ProfilingMode::ProfileAll);
    }

    #[test]
    fn test_events_on_span() {
        let mut stack = ProfilingContext::new();
        stack.reset(ProfilingMode::ApmOnly, "t".into(), "r".into(), true);

        let id = stack.push("work".into(), vec![]);
        stack.current_mut().unwrap().events.push(SpanEvent {
            name: "checkpoint".into(),
            attributes: vec![(Arc::from("msg"), Arc::from("halfway"))],
            timestamp_ns: now_ns(),
            kind: SpanEventKind::Mark,
        });

        stack.pop(id).unwrap();
        let finished = stack.take_finished();
        assert_eq!(finished[0].events.len(), 1);
        assert_eq!(finished[0].events[0].name, "checkpoint");
        assert_eq!(finished[0].events[0].attributes[0].0.as_ref(), "msg");
        assert_eq!(finished[0].events[0].attributes[0].1.as_ref(), "halfway");
    }

    #[test]
    fn test_status_on_span() {
        let mut stack = ProfilingContext::new();
        stack.reset(ProfilingMode::ApmOnly, "t".into(), "r".into(), true);

        let id = stack.push("failing".into(), vec![]);
        {
            let span = stack.current_mut().unwrap();
            span.status_code = 2; // Error
            span.status_message = Some("something went wrong".into());
        }

        stack.pop(id).unwrap();
        let finished = stack.take_finished();
        assert_eq!(finished[0].status_code, 2);
        assert_eq!(
            finished[0].status_message.as_deref(),
            Some("something went wrong")
        );
    }

    #[test]
    fn test_span_event_kind_default_is_custom() {
        assert_eq!(SpanEventKind::default(), SpanEventKind::Custom);
    }

    // ── apply_events ───────────────────────────

    fn ev(kind: u8, seq: u64, name: &'static [u8]) -> OxSpanEvent {
        OxSpanEvent {
            kind,
            parent_kind: 0,
            name_len: name.len() as u16,
            reserved1: 0,
            seq,
            ts_ns: seq * 100,
            cpu_ns: seq * 10,
            mem: 0,
            mem_peak: 0,
            name_ptr: name.as_ptr() as *const std::os::raw::c_char,
            parent_seq: 0,
        }
    }

    #[test]
    fn apply_events_well_formed_lifo() {
        // Pins the process-wide cap while this context resets:
        // a neighbour running under a cap would otherwise be
        // snapshotted here and drop spans this test expects.
        let _cap = DepthCap::set(0);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );

        let events = [
            ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"outer"),
            ev(flush::SPAN_EVENT_KIND_BEGIN, 2, b"inner"),
            ev(flush::SPAN_EVENT_KIND_END, 2, b""),
            ev(flush::SPAN_EVENT_KIND_END, 1, b""),
        ];
        ctx.apply_events(&events);

        assert_eq!(ctx.open_count(), 0);
        let tree = ctx.finalize();
        assert_eq!(tree.finished.len(), 2);
        // pop order: inner finishes before outer (LIFO).
        assert_eq!(tree.finished[0].name.as_ref(), "inner");
        assert_eq!(tree.finished[1].name.as_ref(), "outer");
        assert!(!tree.finished[0].leaked);
        assert!(!tree.finished[1].leaked);
        // Parent linkage: inner.parent_span_id == outer.span_id.
        assert_eq!(tree.finished[0].parent_span_id, tree.finished[1].span_id);
    }

    #[test]
    fn apply_events_skips_when_mode_off() {
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ApmOnly, "trace".into(), "root".into(), true);
        let events = [ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"a")];
        ctx.apply_events(&events);
        assert_eq!(ctx.open_count(), 0);
        assert_eq!(ctx.finished_count(), 0);
    }

    #[test]
    fn apply_events_unmatched_end_dropped() {
        // Pins the process-wide cap while this context resets:
        // a neighbour running under a cap would otherwise be
        // snapshotted here and drop spans this test expects.
        let _cap = DepthCap::set(0);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );
        let events = [
            ev(flush::SPAN_EVENT_KIND_END, 99, b""),
            ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"a"),
            ev(flush::SPAN_EVENT_KIND_END, 1, b""),
        ];
        ctx.apply_events(&events);
        let tree = ctx.finalize();
        assert_eq!(tree.finished.len(), 1);
        assert_eq!(tree.finished[0].name.as_ref(), "a");
        assert!(!tree.finished[0].leaked);
    }

    #[test]
    fn apply_events_unmatched_end_zero_seq_dropped() {
        // Pins the process-wide cap while this context resets:
        // a neighbour running under a cap would otherwise be
        // snapshotted here and drop spans this test expects.
        let _cap = DepthCap::set(0);
        // C side emits seq=0 when its open_stack is empty.
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );
        let events = [
            ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"a"),
            ev(flush::SPAN_EVENT_KIND_END, 0, b""),
            ev(flush::SPAN_EVENT_KIND_END, 1, b""),
        ];
        ctx.apply_events(&events);
        let tree = ctx.finalize();
        assert_eq!(tree.finished.len(), 1);
        assert_eq!(tree.finished[0].name.as_ref(), "a");
        assert!(!tree.finished[0].leaked);
    }

    #[test]
    fn apply_events_unmatched_begin_leaked() {
        // Pins the process-wide cap while this context resets:
        // a neighbour running under a cap would otherwise be
        // snapshotted here and drop spans this test expects.
        let _cap = DepthCap::set(0);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );
        let events = [ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"leaks")];
        ctx.apply_events(&events);
        let tree = ctx.finalize();
        assert_eq!(tree.finished.len(), 1);
        assert!(tree.finished[0].leaked);
    }

    // ── PROFILER_MAX_DEPTH ─────────────────────

    /// RAII handle for the process-wide span-depth cap.
    ///
    /// `ProfilerPlugin::init` is the other writer of that static, and
    /// its tests run under the crate-wide env lock; taking the same
    /// lock here is what keeps the two sets from interleaving. The cap
    /// is restored to "no cap" on drop, including on a failed assert.
    struct DepthCap {
        _guard: std::sync::MutexGuard<'static, ()>,
    }

    impl DepthCap {
        fn set(cap: u16) -> Self {
            let guard = crate::config::test_env::ENV_LOCK
                .lock()
                .unwrap_or_else(|e| e.into_inner());
            set_max_span_depth(cap);
            Self { _guard: guard }
        }
    }

    impl Drop for DepthCap {
        fn drop(&mut self) {
            set_max_span_depth(0);
        }
    }

    #[test]
    fn apply_events_stops_recording_below_max_depth() {
        let _cap = DepthCap::set(2);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );

        // d1 → d2 → d3, well-formed LIFO. Only the first two levels
        // fit under the cap.
        let events = [
            ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"d1"),
            begin_under(2, b"d2", flush::SPAN_PARENT_LAST, 1),
            begin_under(3, b"d3", flush::SPAN_PARENT_LAST, 2),
            ev(flush::SPAN_EVENT_KIND_END, 3, b""),
            ev(flush::SPAN_EVENT_KIND_END, 2, b""),
            ev(flush::SPAN_EVENT_KIND_END, 1, b""),
        ];
        ctx.apply_events(&events);

        // The dropped BEGIN must not unbalance the stack: its END is
        // unmatched and goes down the drop path, leaving d1 and d2 to
        // close on their own events.
        assert_eq!(ctx.open_count(), 0);
        let tree = ctx.finalize();
        let names: Vec<&str> = tree.finished.iter().map(|s| s.name.as_ref()).collect();
        assert_eq!(names, vec!["d2", "d1"]);
        assert!(
            tree.finished.iter().all(|s| !s.leaked),
            "spans under the cap close normally, none force-closed"
        );
    }

    #[test]
    fn max_depth_zero_records_every_frame() {
        let _cap = DepthCap::set(0);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );

        let events = [
            ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"d1"),
            ev(flush::SPAN_EVENT_KIND_BEGIN, 2, b"d2"),
            ev(flush::SPAN_EVENT_KIND_BEGIN, 3, b"d3"),
            ev(flush::SPAN_EVENT_KIND_END, 3, b""),
            ev(flush::SPAN_EVENT_KIND_END, 2, b""),
            ev(flush::SPAN_EVENT_KIND_END, 1, b""),
        ];
        ctx.apply_events(&events);

        let tree = ctx.finalize();
        let names: Vec<&str> = tree.finished.iter().map(|s| s.name.as_ref()).collect();
        assert_eq!(names, vec!["d3", "d2", "d1"]);
    }

    #[test]
    fn max_depth_ignores_decorator_spans() {
        // The cap bounds how deep the observer records, and a span a
        // decorator opened is not an observer frame: it neither eats a
        // level nor returns one. An APM trace wrapping the request
        // would otherwise shrink the profile by its own nesting.
        let _cap = DepthCap::set(2);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );
        let manual = ctx.push(Arc::from("manual"), vec![]);

        let events = [
            ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"d1"),
            begin_under(2, b"d2", flush::SPAN_PARENT_LAST, 1),
            begin_under(3, b"d3", flush::SPAN_PARENT_LAST, 2),
            ev(flush::SPAN_EVENT_KIND_END, 3, b""),
            ev(flush::SPAN_EVENT_KIND_END, 2, b""),
            ev(flush::SPAN_EVENT_KIND_END, 1, b""),
        ];
        ctx.apply_events(&events);

        assert_eq!(ctx.open_count(), 1, "only the manual span stays open");
        ctx.pop(manual).expect("manual span pops");
        let tree = ctx.finalize();
        let names: Vec<&str> = tree.finished.iter().map(|s| s.name.as_ref()).collect();
        assert_eq!(names, vec!["d2", "d1", "manual"]);
    }

    #[test]
    fn an_end_naming_no_open_call_closes_nothing() {
        // An END Rust never saw the BEGIN of, such as one of a call the depth
        // cap dropped, must not close the call that is open instead.
        let at = |ts_ns, e: OxSpanEvent| OxSpanEvent { ts_ns, ..e };
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );

        ctx.apply_events(&[
            at(100, ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"outer")),
            at(200, ev(flush::SPAN_EVENT_KIND_END, 99, b"")),
            at(300, begin_under(2, b"inner", flush::SPAN_PARENT_LAST, 1)),
            at(400, ev(flush::SPAN_EVENT_KIND_END, 2, b"")),
            at(900, ev(flush::SPAN_EVENT_KIND_END, 1, b"")),
        ]);

        assert!(ctx.seq_to_local.is_empty());
        let tree = ctx.finalize();
        let outer = tree
            .finished
            .iter()
            .find(|s| s.name.as_ref() == "outer")
            .unwrap();
        assert_eq!(outer.end_ns - outer.start_ns, 800);
        assert_eq!(parent_name(&tree, "inner"), "outer");
        assert!(tree.finished.iter().all(|s| !s.leaked));
        assert_eq!(tree.depth_dropped, 0);
    }

    fn begin_under(seq: u64, name: &'static [u8], parent_kind: u8, parent_seq: u64) -> OxSpanEvent {
        OxSpanEvent {
            parent_kind,
            parent_seq,
            ..ev(flush::SPAN_EVENT_KIND_BEGIN, seq, name)
        }
    }

    fn parent_name<'a>(tree: &'a SpanTree, name: &str) -> &'a str {
        let span = tree
            .finished
            .iter()
            .find(|s| s.name.as_ref() == name)
            .unwrap_or_else(|| panic!("no span {name}"));
        tree.finished
            .iter()
            .find(|s| s.span_id == span.parent_span_id)
            .map_or("<root>", |p| p.name.as_ref())
    }

    #[test]
    fn begin_naming_its_parent_hangs_under_it_past_a_suspended_fibers_calls() {
        // A fiber suspended inside `inner` leaves `closure` and `inner` open
        // above `outer`; the calls its resumer makes meanwhile belong under
        // the resumer's own calls, which the observer names.
        let _cap = DepthCap::set(0);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );
        ctx.apply_events(&[
            ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"main"),
            begin_under(2, b"outer", flush::SPAN_PARENT_LAST, 1),
            begin_under(3, b"closure", flush::SPAN_PARENT_LAST, 2),
            begin_under(4, b"inner", flush::SPAN_PARENT_LAST, 3),
            begin_under(5, b"helper", flush::SPAN_PARENT_SEQ, 2),
            ev(flush::SPAN_EVENT_KIND_END, 5, b""),
            ev(flush::SPAN_EVENT_KIND_END, 2, b""),
            begin_under(6, b"after", flush::SPAN_PARENT_SEQ, 1),
            ev(flush::SPAN_EVENT_KIND_END, 6, b""),
            begin_under(7, b"tail", flush::SPAN_PARENT_LAST, 4),
            ev(flush::SPAN_EVENT_KIND_END, 7, b""),
            ev(flush::SPAN_EVENT_KIND_END, 4, b""),
            ev(flush::SPAN_EVENT_KIND_END, 3, b""),
            ev(flush::SPAN_EVENT_KIND_END, 1, b""),
        ]);
        let tree = ctx.finalize();
        assert!(tree.finished.iter().all(|s| !s.leaked));
        assert_eq!(parent_name(&tree, "helper"), "outer");
        assert_eq!(parent_name(&tree, "after"), "main");
        assert_eq!(parent_name(&tree, "tail"), "inner");
        assert_eq!(parent_name(&tree, "closure"), "outer");
    }

    #[test]
    fn begin_with_no_recorded_parent_hangs_under_the_span_the_observer_did_not_open() {
        let _cap = DepthCap::set(0);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );
        let manual = ctx.push(Arc::from("manual"), vec![]);
        ctx.apply_events(&[
            ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"suspended"),
            begin_under(2, b"later", flush::SPAN_PARENT_NONE, 0),
            ev(flush::SPAN_EVENT_KIND_END, 2, b""),
            ev(flush::SPAN_EVENT_KIND_END, 1, b""),
        ]);
        ctx.pop(manual).expect("manual span pops");
        ctx.apply_events(&[
            ev(flush::SPAN_EVENT_KIND_BEGIN, 3, b"suspended2"),
            begin_under(4, b"later2", flush::SPAN_PARENT_NONE, 0),
            ev(flush::SPAN_EVENT_KIND_END, 4, b""),
            ev(flush::SPAN_EVENT_KIND_END, 3, b""),
        ]);
        let tree = ctx.finalize();
        assert_eq!(parent_name(&tree, "later"), "manual");
        let later2 = tree
            .finished
            .iter()
            .find(|s| s.name.as_ref() == "later2")
            .unwrap();
        assert_eq!(later2.parent_span_id.as_ref(), "root");
    }

    #[test]
    fn depth_dropped_counts_every_call_the_depth_cap_kept_out() {
        // A call under a dropped one is dropped with it, also when calls of
        // another fiber returned meanwhile and freed a level: its parent was
        // never recorded. `too_deep` is a fiber's first call; the fiber it
        // starts suspends in `nested_first`, which is then the mirror's last
        // entry, so the bridge names `too_deep` by seq.
        let _cap = DepthCap::set(2);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );
        ctx.apply_events(&[
            ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"d1"),
            begin_under(2, b"d2", flush::SPAN_PARENT_LAST, 1),
            begin_under(3, b"too_deep", flush::SPAN_PARENT_LAST, 2),
            ev(flush::SPAN_EVENT_KIND_END, 2, b""),
            begin_under(4, b"under_dropped", flush::SPAN_PARENT_LAST, 3),
            ev(flush::SPAN_EVENT_KIND_END, 4, b""),
            begin_under(5, b"nested_first", flush::SPAN_PARENT_LAST, 3),
            begin_under(6, b"under_dropped_too", flush::SPAN_PARENT_SEQ, 3),
            ev(flush::SPAN_EVENT_KIND_END, 6, b""),
            ev(flush::SPAN_EVENT_KIND_END, 3, b""),
            ev(flush::SPAN_EVENT_KIND_END, 1, b""),
        ]);
        let tree = ctx.finalize();
        let names: Vec<&str> = tree.finished.iter().map(|s| s.name.as_ref()).collect();
        assert_eq!(names, vec!["d2", "d1"]);
        assert!(tree.finished.iter().all(|s| !s.leaked));
        assert_eq!(tree.depth_dropped, 4);
    }

    #[test]
    fn a_suspended_fibers_calls_take_no_depth_from_the_context_that_resumes_it() {
        // main → {closure} → inner, suspended; main → a → b, which resumes
        // the fiber and then calls c. Depth runs along each call chain: a
        // and b fit under a cap of 3 although the fiber held three levels
        // open, and c, at the fourth level, is not recorded.
        let _cap = DepthCap::set(3);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );
        ctx.apply_events(&[
            ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"main"),
            begin_under(2, b"closure", flush::SPAN_PARENT_LAST, 1),
            begin_under(3, b"inner", flush::SPAN_PARENT_LAST, 2),
            begin_under(4, b"a", flush::SPAN_PARENT_SEQ, 1),
            begin_under(5, b"b", flush::SPAN_PARENT_LAST, 4),
            ev(flush::SPAN_EVENT_KIND_END, 3, b""),
            ev(flush::SPAN_EVENT_KIND_END, 2, b""),
            begin_under(6, b"c", flush::SPAN_PARENT_LAST, 5),
            ev(flush::SPAN_EVENT_KIND_END, 6, b""),
            ev(flush::SPAN_EVENT_KIND_END, 5, b""),
            ev(flush::SPAN_EVENT_KIND_END, 4, b""),
            ev(flush::SPAN_EVENT_KIND_END, 1, b""),
        ]);
        let tree = ctx.finalize();
        assert_eq!(parent_name(&tree, "a"), "main");
        assert_eq!(parent_name(&tree, "b"), "a");
        assert!(tree.finished.iter().all(|s| s.name.as_ref() != "c"));
        assert_eq!(tree.depth_dropped, 1);
    }

    #[test]
    fn reset_records_whether_the_request_was_sampled() {
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ApmOnly, "trace".into(), "root".into(), true);
        assert!(ctx.sampled());
        ctx.reset(ProfilingMode::ApmOnly, "trace".into(), "root".into(), false);
        assert!(!ctx.sampled());
    }

    #[test]
    fn reset_clears_depth_dropped() {
        let _cap = DepthCap::set(1);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );
        ctx.apply_events(&[
            ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"d1"),
            begin_under(2, b"d2", flush::SPAN_PARENT_LAST, 1),
        ]);
        assert_eq!(ctx.depth_dropped, 1);
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );
        assert_eq!(ctx.finalize().depth_dropped, 0);
    }

    #[test]
    fn uncapped_chain_depth_saturates_rather_than_overflows() {
        // With no cap in force nothing on this side bounds a chain's
        // depth: the observer's mirror does, and that bound is the
        // bridge's to keep. An overflow here would panic in a debug build
        // and unwind out of the `extern "C"` flush that called us, which
        // has no `catch_unwind` above it: the process goes, not the profile.
        let _cap = DepthCap::set(0);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );

        let events: Vec<OxSpanEvent> = (1..=u64::from(u16::MAX) + 16)
            .map(|seq| begin_under(seq, b"f", flush::SPAN_PARENT_LAST, seq - 1))
            .collect();
        ctx.apply_events(&events);

        assert_eq!(
            ctx.seq_to_local.last().map(|&(_, _, depth)| depth),
            Some(u16::MAX),
            "the depth stops at its ceiling instead of wrapping"
        );
    }

    #[test]
    fn finalize_forgets_the_open_calls_without_a_reset() {
        // `reset` is the ordinary place the open-call map is emptied, but
        // a build is free not to reach it: without the APM plugin nothing
        // forces a profiling mode at RINIT, so the reset is skipped and a
        // request started from the PHP SDK inherits whatever the last one
        // left. Closing out a request has to forget its open calls by
        // itself, or they pile up across the requests of this thread.
        let limit = flush::OBSERVER_OPEN_FRAMES_MAX;
        let _cap = DepthCap::set(limit);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );

        // A chain that never returns: every recorded frame stays open.
        let events: Vec<OxSpanEvent> = (1..=u64::from(limit))
            .map(|seq| begin_under(seq, b"f", flush::SPAN_PARENT_LAST, seq - 1))
            .collect();
        ctx.apply_events(&events);
        assert_eq!(
            ctx.open_count(),
            usize::from(limit),
            "the whole chain is recorded"
        );

        let tree = ctx.finalize();
        assert!(tree.finished.iter().all(|s| s.leaked));
        assert!(
            ctx.seq_to_local.is_empty(),
            "closing out the request forgets them"
        );

        // Deliberately no `reset` here.
        ctx.apply_events(&[
            ev(flush::SPAN_EVENT_KIND_BEGIN, 1_000, b"after"),
            ev(flush::SPAN_EVENT_KIND_END, 1_000, b""),
        ]);
        let tree = ctx.finalize();
        let names: Vec<&str> = tree.finished.iter().map(|s| s.name.as_ref()).collect();
        assert_eq!(names, vec!["after"], "recording resumes without a reset");
    }

    #[test]
    fn set_max_span_depth_clamps_to_the_observer_mirror() {
        let _cap = DepthCap::set(u16::MAX);
        assert_eq!(max_span_depth(), flush::OBSERVER_OPEN_FRAMES_MAX);
    }

    #[test]
    fn reset_snapshots_the_process_max_depth() {
        let _cap = DepthCap::set(5);
        let mut ctx = ProfilingContext::new();
        assert_eq!(ctx.max_depth, 0, "a fresh context carries no cap");
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );
        assert_eq!(ctx.max_depth, 5);
    }

    #[test]
    fn apply_events_unknown_kind_ignored() {
        // Pins the process-wide cap while this context resets:
        // a neighbour running under a cap would otherwise be
        // snapshotted here and drop spans this test expects.
        let _cap = DepthCap::set(0);
        let mut ctx = ProfilingContext::new();
        ctx.reset(
            ProfilingMode::ProfileAll,
            "trace".into(),
            "root".into(),
            true,
        );
        let events = [ev(255, 1, b"junk")];
        ctx.apply_events(&events);
        assert_eq!(ctx.open_count(), 0);
        assert_eq!(ctx.finished_count(), 0);
    }

    #[test]
    fn set_profiling_mode_no_op_in_test_build() {
        // Without `feature = "php"` the wrapper is a no-op stub. We
        // call it to make sure the symbol resolves and types match.
        set_profiling_mode(ProfilingMode::ProfileAll);
        set_profiling_mode(ProfilingMode::ApmOnly);
        set_profiling_mode(ProfilingMode::Off);
    }

    // ── attach_mark_on_current / attach_metric_on_current

    #[test]
    fn attach_mark_appends_event_to_current_span() {
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ProfileAll, "t".into(), "r".into(), true);
        let id = ctx.push("outer".into(), vec![]);
        ctx.attach_mark_on_current(
            "checkpoint".into(),
            vec![(Arc::from("user"), Arc::from("42"))],
        );
        let span = ctx.get_mut(id).expect("span open");
        assert_eq!(span.events.len(), 1);
        assert_eq!(span.events[0].name, "checkpoint");
        assert_eq!(span.events[0].kind, SpanEventKind::Mark);
        assert_eq!(
            span.events[0].attributes[0],
            (Arc::from("user"), Arc::from("42"))
        );
    }

    #[test]
    fn attach_mark_with_no_open_span_is_noop() {
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ProfileAll, "t".into(), "r".into(), true);
        ctx.attach_mark_on_current("orphan".into(), vec![]);
        assert_eq!(ctx.open_count(), 0);
        assert_eq!(ctx.finished_count(), 0);
    }

    #[test]
    fn attach_metric_appends_metric_dotted_attribute() {
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ProfileAll, "t".into(), "r".into(), true);
        let id = ctx.push("op".into(), vec![]);
        ctx.attach_metric_on_current("rows", 1234.0);
        ctx.attach_metric_on_current("price", 9.99);
        let span = ctx.get_mut(id).expect("span open");
        assert!(span
            .attributes
            .iter()
            .any(|(k, v)| k.as_ref() == "metric.rows" && v.as_ref() == "1234"));
        assert!(span
            .attributes
            .iter()
            .any(|(k, v)| k.as_ref() == "metric.price" && v.as_ref() == "9.99"));
    }

    #[test]
    fn attach_metric_with_no_open_span_is_noop() {
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ProfileAll, "t".into(), "r".into(), true);
        ctx.attach_metric_on_current("orphan", 1.0);
        assert_eq!(ctx.open_count(), 0);
        assert_eq!(ctx.finished_count(), 0);
    }

    #[test]
    fn attach_mark_and_metric_outside_a_profile_are_noops() {
        // An APM-only request has spans of its own, and a mark or metric meant
        // for a profile must not land on them.
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ApmOnly, "t".into(), "r".into(), true);
        let id = ctx.push("apm-span".into(), vec![]);
        ctx.attach_mark_on_current("checkpoint".into(), vec![]);
        ctx.attach_metric_on_current("rows", 1.0);
        let span = ctx.get_mut(id).expect("span open");
        assert!(span.events.is_empty(), "mark landed on an APM span");
        assert!(span.attributes.is_empty(), "metric landed on an APM span");
    }

    // ── one clock for every span edge ──

    #[test]
    fn observer_spans_are_dated_on_the_wall_clock() {
        // The observer stamps CLOCK_MONOTONIC; what leaves the context is read
        // as Unix time by every exporter, APM included.
        let _cap = DepthCap::set(0);
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ProfileAll, "t".into(), "r".into(), true);
        let t0 = monotonic_ns();
        let mut begin = ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"f");
        begin.ts_ns = t0;
        let mut end = ev(flush::SPAN_EVENT_KIND_END, 1, b"");
        end.ts_ns = t0 + 1_000;
        ctx.apply_events(&[begin, end]);
        let tree = ctx.finalize();
        let s = &tree.finished[0];
        let wall = now_ns();
        assert!(
            wall.abs_diff(s.start_ns) < 60_000_000_000,
            "start {} is not near the wall clock {wall}",
            s.start_ns
        );
        assert_eq!(s.end_ns - s.start_ns, 1_000);
    }

    #[test]
    fn force_closed_observer_span_lasts_until_finalize() {
        let _cap = DepthCap::set(0);
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ProfileAll, "t".into(), "r".into(), true);
        let mut begin = ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"never-returns");
        begin.ts_ns = monotonic_ns();
        ctx.apply_events(&[begin]);
        let tree = ctx.finalize();
        let s = &tree.finished[0];
        assert!(s.leaked);
        assert!(
            s.end_ns >= s.start_ns && s.end_ns - s.start_ns < 60_000_000_000,
            "leaked span runs {}..{}",
            s.start_ns,
            s.end_ns
        );
    }

    #[test]
    fn every_span_edge_keeps_the_clock_of_the_request_start_when_the_wall_clock_steps() {
        // An offset of 0 is a wall clock stepped back to the monotonic reading
        // since `reset`: the spans opened and closed in Rust must stay on the
        // observer's scale, not jump to the new wall time.
        let _cap = DepthCap::set(0);
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ProfileAll, "t".into(), "r".into(), true);
        ctx.clock_offset_ns = 0;
        let t0 = monotonic_ns();
        let mut begin = ev(flush::SPAN_EVENT_KIND_BEGIN, 1, b"observed");
        begin.ts_ns = t0;
        ctx.apply_events(&[begin]);
        let pushed = ctx.push("pushed".into(), vec![]);
        ctx.pop(pushed);
        ctx.push("left-open".into(), vec![]);
        let tree = ctx.finalize();
        for s in &tree.finished {
            for edge in [s.start_ns, s.end_ns] {
                assert!(
                    edge >= t0 && edge - t0 < 60_000_000_000,
                    "{} has an edge {edge} off the request's clock (t0 {t0})",
                    s.name
                );
            }
        }
        assert_eq!(tree.finished.len(), 3);
    }

    // ── data model extension (cpu_ns + mem fields) ──

    #[test]
    fn push_with_metrics_carries_cpu_and_mem_through_pop() {
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ProfileAll, "t".into(), "r".into(), true);
        let id = ctx.push_with_metrics("op".into(), vec![], 100, 1000, 50_000, 75_000);
        ctx.pop_with_metrics(id, 300, 1500, 60_000, 80_000);
        let tree = ctx.finalize();
        assert_eq!(tree.finished.len(), 1);
        let s = &tree.finished[0];
        assert_eq!(s.start_ns, 100);
        assert_eq!(s.end_ns, 300);
        assert_eq!(s.cpu_ns, 500, "delta CPU = end - start");
        assert_eq!(s.mem_enter, 50_000);
        assert_eq!(s.mem_exit, 60_000);
        assert_eq!(s.mem_peak, 80_000, "max(75_000, 80_000)");
    }

    #[test]
    fn legacy_push_pop_zero_init_metrics() {
        // APM / decorator path: push(name, attrs) without metrics.
        // Result span reports zeros — the honest "no measurement"
        // signal that exporters can detect and skip.
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ApmOnly, "t".into(), "r".into(), true);
        let id = ctx.push("trace".into(), vec![]);
        ctx.pop(id);
        let tree = ctx.finalize();
        assert_eq!(tree.finished[0].cpu_ns, 0);
        assert_eq!(tree.finished[0].mem_enter, 0);
        assert_eq!(tree.finished[0].mem_exit, 0);
        assert_eq!(tree.finished[0].mem_peak, 0);
    }

    #[test]
    fn pop_with_metrics_handles_cpu_clock_regression_safely() {
        // CPU time CAN decrease across the pop (clock_gettime returned
        // an earlier sample for end than for begin — rare but possible
        // on virtualised platforms). saturating_sub keeps cpu_ns at 0
        // instead of underflowing to ~u64::MAX.
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ProfileAll, "t".into(), "r".into(), true);
        let id = ctx.push_with_metrics("regress".into(), vec![], 100, 5000, 0, 0);
        ctx.pop_with_metrics(id, 200, 1000, 0, 0);
        let tree = ctx.finalize();
        assert_eq!(tree.finished[0].cpu_ns, 0);
    }

    #[test]
    fn apply_events_carries_metrics_from_observer_events() {
        // Pins the process-wide cap while this context resets:
        // a neighbour running under a cap would otherwise be
        // snapshotted here and drop spans this test expects.
        let _cap = DepthCap::set(0);
        let mut ctx = ProfilingContext::new();
        ctx.reset(ProfilingMode::ProfileAll, "t".into(), "r".into(), true);

        let begin = OxSpanEvent {
            kind: flush::SPAN_EVENT_KIND_BEGIN,
            parent_kind: 0,
            name_len: 4,
            reserved1: 0,
            seq: 1,
            ts_ns: 100,
            cpu_ns: 200,
            mem: 1000,
            mem_peak: 2000,
            name_ptr: b"work".as_ptr() as *const std::os::raw::c_char,
            parent_seq: 0,
        };
        let end = OxSpanEvent {
            kind: flush::SPAN_EVENT_KIND_END,
            parent_kind: 0,
            name_len: 0,
            reserved1: 0,
            seq: 1,
            ts_ns: 500,
            cpu_ns: 350,
            mem: 1200,
            mem_peak: 2500,
            name_ptr: std::ptr::null(),
            parent_seq: 0,
        };
        ctx.apply_events(&[begin, end]);
        let tree = ctx.finalize();
        assert_eq!(tree.finished.len(), 1);
        let s = &tree.finished[0];
        assert_eq!(s.end_ns - s.start_ns, 400);
        assert_eq!(s.cpu_ns, 150);
        assert_eq!(s.mem_enter, 1000);
        assert_eq!(s.mem_exit, 1200);
        assert_eq!(s.mem_peak, 2500);
    }

    // ── Parking the context for a fiber ────────────────────────────

    #[test]
    fn take_profiling_context_moves_the_request_off_the_thread() {
        PROFILING_CONTEXT.with(|cell| {
            let mut ctx = cell.borrow_mut();
            ctx.reset(
                ProfilingMode::ProfileAll,
                "trace-o".into(),
                "root-o".into(),
                true,
            );
            let done = ctx.push("done".into(), vec![]);
            ctx.pop(done).unwrap();
            ctx.push("still-open".into(), vec![]);
        });

        let parked = take_profiling_context().expect("a profiling request parks");

        // What travels: the open stack, the finished pool and the mode.
        assert_eq!(parked.mode, ProfilingMode::ProfileAll);
        assert_eq!(parked.open_count(), 1);
        assert_eq!(parked.finished_count(), 1);
        assert_eq!(parked.trace_id(), "trace-o");
        assert_eq!(parked.root_span_id(), "root-o");

        // What the next request finds: a thread serving nobody.
        PROFILING_CONTEXT.with(|cell| {
            let ctx = cell.borrow();
            assert_eq!(ctx.mode, ProfilingMode::Off);
            assert_eq!(ctx.open_count(), 0);
            assert_eq!(ctx.finished_count(), 0);
        });

        restore_profiling_context(Some(parked));

        PROFILING_CONTEXT.with(|cell| {
            let ctx = cell.borrow();
            assert_eq!(ctx.mode, ProfilingMode::ProfileAll);
            assert_eq!(ctx.open_count(), 1);
            assert_eq!(ctx.finished_count(), 1);
            assert_eq!(ctx.trace_id(), "trace-o");
        });
    }

    #[test]
    fn take_profiling_context_leaves_nothing_reserved_behind() {
        // A worker parks at every await and every hooked read. What stands in
        // for the parked context must not carry ProfilingContext::new's 256-span
        // reservation, or every suspension pays ~48 KiB it throws away on the
        // matching resume, and every parked fiber holds one of its own.
        PROFILING_CONTEXT.with(|cell| {
            let mut ctx = cell.borrow_mut();
            ctx.reset(ProfilingMode::ApmOnly, "t".into(), "r".into(), true);
            let id = ctx.push("s".into(), vec![]);
            ctx.pop(id).unwrap();
        });

        take_profiling_context().expect("a request with spans parks");

        PROFILING_CONTEXT.with(|cell| {
            let ctx = cell.borrow();
            assert_eq!(ctx.finished.capacity(), 0, "no finished-span reservation");
            assert_eq!(ctx.spans.capacity(), 0, "no open-span reservation");
        });
    }

    #[test]
    fn take_profiling_context_skips_a_thread_with_nothing_to_park() {
        assert!(
            take_profiling_context().is_none(),
            "an unprofiled request parks nothing"
        );
    }

    #[test]
    fn take_profiling_context_parks_an_off_context_that_still_holds_spans() {
        // Mode alone does not decide: a request whose profiling was switched
        // off still owns whatever it recorded before that.
        PROFILING_CONTEXT.with(|cell| {
            let mut ctx = cell.borrow_mut();
            ctx.reset(ProfilingMode::ApmOnly, "t".into(), "r".into(), true);
            let id = ctx.push("recorded".into(), vec![]);
            ctx.pop(id).unwrap();
            ctx.mode = ProfilingMode::Off;
        });

        let parked = take_profiling_context().expect("finished spans park even when mode is Off");
        assert_eq!(parked.finished_count(), 1);
    }

    #[test]
    fn take_profiling_context_parks_an_off_context_that_still_has_frames_open() {
        PROFILING_CONTEXT.with(|cell| {
            let mut ctx = cell.borrow_mut();
            ctx.reset(ProfilingMode::ApmOnly, "t".into(), "r".into(), true);
            ctx.push("open".into(), vec![]);
            ctx.mode = ProfilingMode::Off;
        });

        let parked = take_profiling_context().expect("open frames park even when mode is Off");
        assert_eq!(parked.open_count(), 1);
    }

    #[test]
    fn take_profiling_context_parks_a_profiling_request_that_has_recorded_nothing_yet() {
        // Emptiness alone does not decide either: the mode is what the resumed
        // request goes on recording under, and a request that parks before its
        // first span would come back recording nothing.
        PROFILING_CONTEXT.with(|cell| {
            let mut ctx = cell.borrow_mut();
            ctx.reset(ProfilingMode::ProfileAll, "t".into(), "r".into(), true);
        });

        let parked = take_profiling_context().expect("a mode parks with or without spans");
        assert_eq!(parked.mode, ProfilingMode::ProfileAll);
    }

    #[tokio::test]
    async fn late_tree_reaches_every_consumer_and_none_when_the_request_ended_unfinalized() {
        let (tx, late) = LateSpanTree::channel();
        let other = late.clone();
        let tree = Arc::new(ProfilingContext::new().finalize());
        tx.send(Some(Arc::clone(&tree)));
        assert!(Arc::ptr_eq(&late.get().await.expect("sent"), &tree));
        assert!(Arc::ptr_eq(&other.get().await.expect("sent"), &tree));

        let (tx, late) = LateSpanTree::channel();
        drop(tx);
        assert!(late.get().await.is_none());
    }

    #[test]
    fn restore_profiling_context_of_a_fiber_that_parked_nothing_hands_it_nothing() {
        // Whatever stands on the thread when a fiber resumes belongs to some
        // other request. A fiber that parked no context of its own must not
        // go on recording into that one.
        PROFILING_CONTEXT.with(|cell| {
            let mut ctx = cell.borrow_mut();
            ctx.reset(
                ProfilingMode::ProfileAll,
                "neighbour".into(),
                "root".into(),
                true,
            );
            ctx.push("neighbour-open".into(), vec![]);
        });

        restore_profiling_context(None);

        PROFILING_CONTEXT.with(|cell| {
            let ctx = cell.borrow();
            assert_eq!(ctx.mode, ProfilingMode::Off);
            assert_eq!(ctx.trace_id(), "");
            assert_eq!(ctx.open_count(), 0);
            assert_eq!(ctx.finished_count(), 0);
        });
    }
}
