use std::cell::RefCell;
use std::ffi::{CStr, CString};
use std::os::raw::{c_char, c_int, c_long, c_uint, c_void};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, LazyLock, OnceLock};
use std::time::{Instant, SystemTime};

use bytes::Bytes;
use http::header;
use http::{HeaderMap, HeaderName, HeaderValue};
use tokio::sync::oneshot;

use crate::async_types::{await_timeout, AsyncResult, AsyncTask, CancelShared, PromiseCleanup};
use crate::executor::handoff;
use crate::executor::idle_clock::LastActive;
use crate::metrics::{WorkerMetrics, WorkerStats};
use crate::php::bindings::{self, *};
use crate::php::request_buffers::{reset_string, take_output, PackedPairs, RawPairs, ReusedCStr};
use crate::php::request_decode::{header_field_value, parse_cookie_pairs, value_ptr};
use crate::php::response_spool::{self, Spool, Spooled};
use crate::php::stream_wait::{NoRoom, StreamSender};
use crate::plugin::php::{PluginNativeFunction, PluginNativeFunctionDef};
use crate::plugin::{PhpLogEntry, PhpLogSource, PhpLogTrace};
use crate::request_origin;
use crate::types::{ScriptRequest, ScriptResponse};

/// Per-request response state consolidated in a single thread-local
/// to avoid 3 separate TLS lookups + RefCell borrows on the hot path.
#[derive(Default)]
pub(crate) struct ResponseBuffers {
    pub(crate) output: Vec<u8>,
    pub(crate) headers: PackedPairs,
    pub(crate) status_code: u16,
    /// Whether the start of `output` has moved to a spool file.
    pub(crate) spooled: Spooled,
    /// Whether the request failed: a fatal error, or an exception that left
    /// the script or the worker handler. Kept apart from `status_code`, which
    /// a stream has already sent and which the script may have set.
    pub(crate) failed: bool,
    /// The request's route template, as the script last set it.
    pub(crate) route: Option<Box<str>>,
}

impl ResponseBuffers {
    fn new() -> Self {
        Self {
            output: Vec::with_capacity(8192),
            headers: PackedPairs::default(),
            status_code: 200,
            spooled: Spooled::InMemory,
            failed: false,
            route: None,
        }
    }
}

/// A pending worker-mode request received from the channel.
pub struct WorkerIncomingRequest {
    pub script: ScriptRequest,
    pub response_tx: oneshot::Sender<ScriptResponse>,
    /// Queue-slot permit taken before the request entered the channel. Dropped
    /// when a worker picks the request up, which is what frees the slot for
    /// the next waiter — so it must not be held for the duration of script
    /// execution. Worker mode gets that for free (this struct dies inside
    /// `setup_request_tls`); the traditional loop drops it explicitly.
    pub permit: tokio::sync::OwnedSemaphorePermit,
    /// When the request stops being worth starting, or `None` in fail-fast
    /// mode. Set once on arrival from the wait budget in force — at most
    /// `QUEUE_WAIT_TIMEOUT_MS`, less where the server has shortened it — and
    /// shared with the wait for a queue slot, so it bounds the whole time the
    /// request spends not executing rather than the admission half of it. Once
    /// stamped it does not move: a budget that shortened under a waiting
    /// request would be cutting short a wait it had already been promised.
    pub deadline: Option<Instant>,
}

/// What a worker must do with a request it has just taken off the channel.
#[derive(Debug, Eq, PartialEq)]
pub enum Pickup {
    /// Run it.
    Run,
    /// Its queue budget ran out before this worker reached it: answer it, and
    /// count the refusal.
    Expired,
    /// Its client left while it waited: answer it as a closed request, and do
    /// not run it. The handler's output has nowhere to go, and running it
    /// anyway spends the worker on nobody while the requests queued behind it
    /// wait.
    ///
    /// Neither form counts a refusal, including the one whose budget also ran
    /// out: a refusal nobody receives is not one the pool handed out, and
    /// `oxphp_admission_refused_total{reason="wait_timeout"}` is read as the
    /// case for shortening `QUEUE_WAIT_TIMEOUT_MS` — an argument about the
    /// pool, which a client's own patience has no business making. The
    /// cancellation itself is counted where it happened, by the dispatch
    /// side's abort guard, which is what filled the cell read here — a
    /// best-effort read, nothing ordering it against that write, and a stale
    /// `None` simply leaves the request whatever it would have had.
    ///
    /// `expired` is what the two forms do not share, and it decides one
    /// thing: `oxphp_queue_wait_us`. A request this worker reached inside its
    /// budget has a pickup latency worth recording; one reached after the
    /// budget ran out has the budget itself, which is not a pickup latency
    /// and stays out of the histogram exactly as `Expired` does — hence
    /// `client_closed_unpicked()` there and a plain `client_closed()` here.
    Cancelled { expired: bool },
    /// The waiting side reached the same deadline first and has already
    /// answered it. Drop it, silently: answering again writes to a channel
    /// nobody is reading, counting again reports one refusal as two, and
    /// running it spends a worker on a client that is gone.
    Abandoned,
}

impl WorkerIncomingRequest {
    /// Take this request out of the queue, and say what may be done with it.
    ///
    /// Refusing an expired request costs nothing and executing one costs a
    /// worker: with a queue `worker_count × 128` deep, a pool serving 200 ms
    /// handlers takes some 25 seconds to reach the tail, and every request in
    /// it is answered later than any budget the operator set.
    ///
    /// Claiming the request and reading its deadline are one call because they
    /// must not drift apart. The waiting side enforces the same deadline, and
    /// the two sides can reach one request in the same instant; the claim is
    /// what decides between them, so a pickup that read the deadline without
    /// claiming could run work whose client was already answered. The pool
    /// tick is bumped here for the same reason: every request a worker begins
    /// passes through this method, and none of them can pass through it
    /// unnoticed.
    ///
    /// The tick moves on `Run` alone. The other outcomes are a worker finding
    /// a request that is already answered, or answering one itself — the
    /// channel moves and nothing runs, and a wait that overlapped it was no
    /// closer to a worker for it.
    ///
    /// The cancel cell is read on both sides of the deadline, and decides
    /// something different on each. Inside the budget any reason at all drops
    /// the request, because whoever wrote it wanted the work stopped. Past the
    /// budget only a client's own departure changes the answer, from the `529`
    /// this request has earned to a `499` nobody will read: every other reason
    /// is written by the worker holding a request, and this one has not
    /// reached one.
    #[must_use = "a request taken off the queue must not be executed unless this says it may be"]
    pub fn take_from_queue(&self) -> Pickup {
        // Fail-fast mode arms no timer on the waiting side, so there is nobody
        // to race and nothing to claim.
        if let Some(at) = self.deadline {
            if !self.script.cancel_state.claim_from_queue() {
                return Pickup::Abandoned;
            }
            // The wait `oxphp_queue_wait_us` measures ends here, whatever the
            // deadline below makes of it: whether it is recorded is decided by
            // how the request is answered, not by whether it was taken.
            self.script.cancel_state.mark_taken();
            if Instant::now() > at {
                // `ClientAbort` specifically — it is the absent client that
                // makes the refusal pointless. Every other reason is written
                // by the worker holding the request, and this one is still in
                // the queue.
                return if self.script.cancel_state.get()
                    == crate::bridge::cancel::CancelReason::ClientAbort
                {
                    Pickup::Cancelled { expired: true }
                } else {
                    Pickup::Expired
                };
            }
        } else {
            self.script.cancel_state.mark_taken();
        }
        if self.script.cancel_state.get() != crate::bridge::cancel::CancelReason::None {
            return Pickup::Cancelled { expired: false };
        }
        crate::metrics::pool_start();
        Pickup::Run
    }
}

thread_local! {
    pub(crate) static RESPONSE: RefCell<ResponseBuffers> = RefCell::new(ResponseBuffers::new());
    static REQUEST_DATA: RefCell<RequestData> = RefCell::new(RequestData::new());
    /// Holds the oneshot sender + request start time for early response delivery
    /// via `oxphp_finish_request()`. Set before script execution, consumed when early send triggers.
    static EARLY_TX: RefCell<Option<(Instant, oneshot::Sender<ScriptResponse>)>> = const { RefCell::new(None) };
    /// Strong Arc to the request's CancellationState held for the worker's
    /// view of the request. Set in setup_request_tls, cleared in
    /// worker_send_callback's terminal cleanup, so the bridge's raw pointer
    /// stays valid even if the tokio dispatch future is dropped early.
    static WORKER_CANCEL_STATE: RefCell<Option<std::sync::Arc<crate::bridge::cancel::CancellationState>>> = const { RefCell::new(None) };
    /// Streaming body chunk sender — the PHP thread sends chunks through `flush_stream_chunk()`.
    /// Created lazily in `send_streaming_headers()` to avoid heap alloc for non-streaming requests.
    static STREAM_TX: RefCell<Option<StreamSender>> = const { RefCell::new(None) };
    /// The sending half of the span tree of a request whose response already
    /// left (`oxphp_finish_request()`, a stream). Set when the response leaves,
    /// taken when the request's script ends and its profile is finalized.
    static LATE_TREE_TX: RefCell<Option<crate::profiling::LateSpanTreeSender>> = const { RefCell::new(None) };
    /// Worker mode: channel receiver for incoming requests.
    static WORKER_RX: RefCell<Option<handoff::Receiver<WorkerIncomingRequest>>> = const { RefCell::new(None) };
    /// Worker mode: the end of this thread's `PhpThreadWaker` the wait for the
    /// next request also listens on. See `set_worker_wake_rx`.
    static WORKER_WAKE_RX: RefCell<Option<crossbeam_channel::Receiver<()>>> = const { RefCell::new(None) };
    /// Worker mode: this worker's retirement flag, set only for a dynamic pool.
    /// Its presence is what makes the wait loop poll — a static pool leaves it
    /// unset and keeps sleeping on a plain `recv()`. See `set_worker_shutdown`.
    static WORKER_SHUTDOWN: RefCell<Option<Arc<AtomicBool>>> = const { RefCell::new(None) };
    /// Worker mode: shared last_active timestamp for scale manager idle detection.
    static WORKER_LAST_ACTIVE: RefCell<Option<Arc<LastActive>>> = const { RefCell::new(None) };
    /// Worker mode: per-worker stats (memory, requests_done, uptime).
    static WORKER_STATS: RefCell<Option<Arc<WorkerStats>>> = const { RefCell::new(None) };
    /// Worker mode: global worker metrics (counters, histogram).
    static WORKER_METRICS_TLS: RefCell<Option<Arc<WorkerMetrics>>> = const { RefCell::new(None) };
    /// Worker mode: server-wide metrics, for refusals decided on this thread.
    static SERVER_METRICS: RefCell<Option<Arc<crate::metrics::Metrics>>> = const { RefCell::new(None) };
    /// Worker mode: request start time for duration histogram.
    static WORKER_REQUEST_START: std::cell::Cell<Option<Instant>> = const { std::cell::Cell::new(None) };
    /// Sub-design A: whether &EG(vm_interrupt) has been captured for this worker thread.
    static VM_INTERRUPT_CAPTURED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
    /// Pending request from non-blocking try_recv, awaiting prepare_received_request().
    static PENDING_REQUEST: RefCell<Option<WorkerIncomingRequest>> = const { RefCell::new(None) };
    /// Worker mode: whether the current request started with profiling enabled
    /// (mode != Off at RINIT). Captured by `setup_request_tls` and read by
    /// `worker_send_callback` for `finalize_request_profiling` — the
    /// `profiling_active` local of `traditional.rs`, carried across the split
    /// RINIT/RSHUTDOWN callbacks that worker mode uses.
    static PROFILING_WAS_ACTIVE: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

/// Per-promise pending state: oneshot receiver paired with a cancellation flag.
type PromiseEntry = (
    tokio::sync::oneshot::Receiver<AsyncResult>,
    std::sync::Arc<CancelShared>,
);

/// A finished fiber's orphaned promise awaiting non-blocking drain. Moved out of
/// the promise maps by `cleanup_promises_for_fiber_callback` so neither the
/// worker's finalize path nor the end of an async task blocks in `block_on`;
/// the scheduler tick polls `rx` and, once the task settles (or `deadline`
/// passes and `drain_budget_releases` agrees), runs `cleanup` to release the
/// frozen/borrowed captures. `deadline`
/// is `None` once the budget has run out on a task the drain must wait for.
/// Neither worker mode nor an async pool thread frees request memory when a
/// handler or a task ends, so deferring the unfreeze past the response send is
/// safe.
struct DeferredDrain {
    id: u64,
    /// The fiber whose end deferred it. On an async pool thread that is a task,
    /// whose result the driver holds while this entry blocks it (see
    /// `orphans_hold_result`).
    owner: u64,
    rx: tokio::sync::oneshot::Receiver<AsyncResult>,
    cleanup: Option<PromiseCleanup>,
    deadline: Option<Instant>,
}

thread_local! {
    /// Promise ID -> (oneshot receiver, cancellation flag). HTTP worker threads only.
    static PROMISE_MAP: RefCell<HashMap<u64, PromiseEntry>> = RefCell::new(HashMap::new());

    /// Promise ID -> fiber_id of the request fiber that created it (0 = created
    /// outside fiber context: traditional mode, CLI, worker boot code). The
    /// promise maps above are shared by every request fiber multiplexed on
    /// this worker thread, so the per-request cleanup must drain only the ids
    /// owned by the finishing fiber — draining thread-wide would cancel
    /// sibling fibers' live promises and stall their awaits to timeout.
    /// First-writer-wins: ownership is fixed at creation and never reassigned
    /// while the promise lives (a re-registration into CLEANUP/STRANDED runs on
    /// the same fiber anyway). Entries are removed on cleanup, and IDs are
    /// monotonic, so a live entry is never a stale record for a reused id.
    static PROMISE_OWNER: RefCell<HashMap<u64, u64>> = RefCell::new(HashMap::new());

    /// Per-thread monotonic promise ID counter.
    static PROMISE_COUNTER: std::cell::Cell<u64> = const { std::cell::Cell::new(0) };

    /// Async task channel sender. Set once per HTTP/worker-mode thread.
    static ASYNC_TX: RefCell<Option<crossbeam_channel::Sender<AsyncTask>>>
        = const { RefCell::new(None) };

    /// Per-promise freeze/borrow cleanup state.
    static PROMISE_CLEANUP: RefCell<HashMap<u64, PromiseCleanup>>
        = RefCell::new(HashMap::new());

    /// Receivers for promises stranded by an awaiter that gave up on them:
    /// the losers of an `await_race` / `await_any` timeout, the members an
    /// `await_all` abandons, and the task a single `oxphp_async_await()`
    /// timed out on. These rxs are no longer in PROMISE_MAP — but the
    /// workers may still be running and still touching frozen captures.
    /// RSHUTDOWN drains this map first, block_on'ing each rx
    /// (5 s budget) before the matching PROMISE_CLEANUP entry unfreezes
    /// the zvals — closing the UAF window between cancel-flag signal and
    /// vm_interrupt observation.
    static PROMISE_STRANDED: RefCell<HashMap<u64, PromiseEntry>>
        = RefCell::new(HashMap::new());

    /// Orphaned promises of finished request fibers and async tasks, awaiting
    /// non-blocking drain by the scheduler tick (see `DeferredDrain`). Per
    /// thread: what a task leaves is on the thread whose driver holds its
    /// result, so `orphans_hold_result` needs no other thread's list.
    static DEFERRED_DRAIN: RefCell<Vec<DeferredDrain>> = const { RefCell::new(Vec::new()) };

    /// True on async worker threads, false on HTTP workers.
    static IS_ASYNC_WORKER: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };

    /// Pre-fetched async results waiting to be consumed by `take_ready_result`.
    /// Populated by `await_is_ready` when a non-blocking poll finds a completed promise.
    /// An await unwound between that poll and its take leaves its entry behind;
    /// the promise cleanups discard it (see `take_ready_results`).
    static READY_RESULTS: RefCell<HashMap<u64, AsyncResult>>
        = RefCell::new(HashMap::new());
}

thread_local! {
    /// PHP errors captured during the current request's script execution.
    /// Drained into ScriptResponse at request completion; cleared at request boundaries.
    pub(crate) static REQUEST_ERRORS: RefCell<Vec<crate::types::PhpScriptError>> = const { RefCell::new(Vec::new()) };
}

/// Take all captured PHP errors for the current request, leaving the Vec empty.
pub fn take_request_errors() -> Vec<crate::types::PhpScriptError> {
    REQUEST_ERRORS.with(|errors| std::mem::take(&mut *errors.borrow_mut()))
}

/// Restore a request's captured PHP errors (the counterpart of
/// `take_request_errors`, used by the per-fiber TLS save/restore so a suspended
/// worker request's errors are not lost to — or mixed with — the errors of
/// another request that runs on the same worker thread while it is parked).
pub fn restore_request_errors(errors: Vec<crate::types::PhpScriptError>) {
    REQUEST_ERRORS.with(|slot| *slot.borrow_mut() = errors);
}

/// Take the streaming chunk sender out of TLS (per-fiber save). A streaming
/// worker request that suspends mid-stream must not leave `STREAM_TX` in the
/// thread-global slot: another fiber's request running on the same worker thread
/// would overwrite it, and this request's later chunks would then flow to the
/// other client's body channel (and vice versa).
pub fn take_stream_tx() -> Option<StreamSender> {
    STREAM_TX.with(|s| s.borrow_mut().take())
}

/// Restore a fiber's streaming chunk sender (counterpart of `take_stream_tx`).
pub fn restore_stream_tx(tx: Option<StreamSender>) {
    STREAM_TX.with(|s| *s.borrow_mut() = tx);
}

/// Take the span-tree sender of a request whose response already left
/// (per-fiber save): another request finishing on this thread while it is
/// parked would hand its own tree to this one's response.
pub(crate) fn take_late_tree_tx() -> Option<crate::profiling::LateSpanTreeSender> {
    LATE_TREE_TX.with(|s| s.borrow_mut().take())
}

/// Restore a fiber's span-tree sender (counterpart of `take_late_tree_tx`).
pub(crate) fn restore_late_tree_tx(tx: Option<crate::profiling::LateSpanTreeSender>) {
    LATE_TREE_TX.with(|s| *s.borrow_mut() = tx);
}

/// The receiving half of the span tree for a response leaving before its
/// script ends. The sending half stays on this thread until the script ends;
/// see [`finalize_request_profiling`].
fn open_late_profile_tree() -> Option<crate::profiling::LateSpanTree> {
    #[cfg(any(feature = "plugin-apm", feature = "plugin-profiler"))]
    {
        let (tx, tree) = crate::profiling::LateSpanTree::channel();
        LATE_TREE_TX.with(|s| *s.borrow_mut() = Some(tx));
        Some(tree)
    }
    #[cfg(not(any(feature = "plugin-apm", feature = "plugin-profiler")))]
    None
}

/// End the request's profile at the end of its script: drain what the
/// observer still buffers, finalize the span context and put the bridge back
/// to `Off`. Both executors call this once per request, whether the response
/// is still to be sent — the tree then goes with it — or already left, when
/// the tree goes to the [`crate::profiling::LateSpanTree`] that response
/// carries.
///
/// `profiling_active` is whether the request started with a mode other than
/// `Off`; the bridge's own mode covers a request `OxPHP\Profile\start()`
/// raised mid-way.
#[cfg(any(feature = "plugin-apm", feature = "plugin-profiler"))]
pub(crate) fn finalize_request_profiling(
    profiling_active: bool,
) -> Option<Arc<crate::profiling::SpanTree>> {
    #[cfg(feature = "plugin-profiler")]
    let do_finalize = profiling_active
        || crate::profiling::get_profiling_mode()
            != crate::profiling::flush::PROFILING_MODE_OFF_RAW;
    #[cfg(not(feature = "plugin-profiler"))]
    let do_finalize = profiling_active;
    if !do_finalize {
        return None;
    }
    #[cfg(feature = "plugin-profiler")]
    crate::profiling::profiler_rshutdown_flush();
    let tree = crate::profiling::PROFILING_CONTEXT.with(|ctx| ctx.borrow_mut().finalize_nonempty());
    // After finalize, which reads the bridge's truncation flag that this
    // clears.
    #[cfg(feature = "plugin-profiler")]
    crate::profiling::set_profiling_mode(crate::profiling::ProfilingMode::Off);
    tree
}

/// Hand a finalized tree to the response that left without it. Nothing to do
/// when the response did not leave early.
pub(crate) fn send_late_profile_tree(tree: Option<Arc<crate::profiling::SpanTree>>) {
    if let Some(tx) = LATE_TREE_TX.with(|s| s.borrow_mut().take()) {
        tx.send(tree);
    }
}

/// Pop a worker-mode unhandled-exception capture (set by the fiber catch site in
/// `oxphp_fiber.c`) into a synthetic terminal `PhpScriptError`. `None` when no
/// capture is pending. The `exception_class` field lets the downstream parser use
/// the real class without re-parsing a formatted message.
unsafe fn pop_worker_unhandled_exception() -> Option<crate::types::PhpScriptError> {
    let mut cls_len: usize = 0;
    let cls_ptr = bindings::oxphp_bridge_pop_unhandled_class(&mut cls_len);
    if cls_ptr.is_null() {
        return None;
    }

    // Copy a length-delimited C buffer into an owned String (lossy for non-UTF-8)
    // and free the C allocation. NULL/empty → None.
    let take = |ptr: *mut std::os::raw::c_char, len: usize| -> Option<String> {
        if ptr.is_null() {
            return None;
        }
        let s = if len == 0 {
            None
        } else {
            let bytes = unsafe { std::slice::from_raw_parts(ptr as *const u8, len) };
            Some(String::from_utf8_lossy(bytes).into_owned())
        };
        unsafe { libc::free(ptr as *mut std::os::raw::c_void) };
        s
    };

    let class = take(cls_ptr, cls_len).unwrap_or_default();
    let mut m_len: usize = 0;
    let message = take(
        bindings::oxphp_bridge_pop_unhandled_message(&mut m_len),
        m_len,
    );
    let mut t_len: usize = 0;
    let stacktrace = take(
        bindings::oxphp_bridge_pop_unhandled_trace(&mut t_len),
        t_len,
    );
    let mut f_len: usize = 0;
    let file = take(bindings::oxphp_bridge_pop_unhandled_file(&mut f_len), f_len);
    let line = bindings::oxphp_bridge_get_unhandled_line();

    Some(crate::types::PhpScriptError {
        level: "error",
        error_type: "E_ERROR",
        message: message.unwrap_or_default(),
        file: file.unwrap_or_default(),
        line,
        stacktrace,
        exception_class: Some(class),
    })
}

/// Per-request data stored in thread-local for SAPI callbacks to access.
/// Reused across requests: every buffer keeps its capacity up to the limits in
/// `request_buffers`, and past them gives it back when the slot is next filled
/// or cleared, whichever comes first. A worker clears its slot only on exit.
///
/// Under worker-mode fiber multiplexing this travels with the request rather
/// than with the thread: a suspended request's copy is parked in its fiber's
/// TLS slot (`take_request_data` / `restore_request_data`) so the request the
/// worker serves in the window gets a slot of its own to fill.
pub(crate) struct RequestData {
    /// Pre-built $_SERVER key-value pairs (must outlive php_request_shutdown).
    server_vars: PackedPairs,
    /// Raw Cookie header string for read_cookies callback (must outlive request).
    cookie_string: ReusedCStr,
    /// Request method for SG(request_info) — must outlive php_request_shutdown.
    method_cstr: ReusedCStr,
    /// Query string for SG(request_info) — must outlive php_request_shutdown.
    query_string: ReusedCStr,
    /// Content-Type string for SG(request_info) — must outlive php_request_shutdown.
    content_type_string: ReusedCStr,
    /// Body length declared by the request, for SG(request_info).
    content_length: i64,
    /// Request ID, re-installed on the bridge when a parked fiber resumes.
    request_id_cstr: ReusedCStr,
    /// Request body for read_post callback.
    body: Bytes,
    /// How many bytes of body have been read so far.
    body_offset: usize,
    /// Whether this slot has been populated for the current request.
    active: bool,
    /// The worker request in the slot has been answered. The slot stays
    /// filled until the next one, but what PHP logs from then on belongs to
    /// no request.
    answered: bool,
    /// Which request the slot holds while `active`, unique in the process.
    /// A Request object keeps the value it was created under and refuses to
    /// answer once the slot holds another.
    seq: u64,
    /// Whether $_SERVER superglobal population is enabled for this request.
    sg_enabled: bool,

    // ── Object API: lazily accessed via bridge callbacks ──
    /// HTTP method string (e.g. "GET", "POST").
    method_str: String,
    /// URI path (e.g. "/users/42").
    path_str: String,
    /// Full URI (e.g. "https://example.com/users/42?page=2").
    full_uri_str: String,
    /// Scheme ("http" or "https").
    scheme_str: String,
    /// Host from Host header, or empty string.
    host_str: String,
    /// Port number (from Host header or scheme default).
    port_val: u16,
    /// Raw query string (without leading '?').
    query_string_raw: String,
    /// Remote address string (IP).
    remote_addr_str: String,
    /// HTTP protocol version (e.g. "1.1").
    protocol_version_str: String,
    /// Whether TLS is active.
    is_secure: bool,
    /// Raw headers as (lowercase_name, value) pairs.
    headers_raw: PackedPairs,
    /// Parsed cookies as (raw name, decoded value) byte pairs.
    cookies_parsed: PackedPairs,
    /// SCRIPT_NAME. Whatever fills this and the fields below pushes the
    /// `$_SERVER` keys from them, so the two cannot disagree.
    script_name_str: String,
    /// SCRIPT_FILENAME.
    script_filename_str: String,
    /// PATH_INFO, read only while `has_path_info`: a present PATH_INFO may
    /// be empty.
    path_info_str: String,
    has_path_info: bool,
    /// The deny pattern that matched, read only while `denied`.
    denied_pattern_str: String,
    denied: bool,
    /// REMOTE_PORT.
    remote_port: u16,
    /// Trace ids; all three empty with trace context off, and the parent also
    /// when no `traceparent` came in.
    trace_id_str: String,
    span_id_str: String,
    parent_span_id_str: String,
    /// The `traceparent` this hop hands on; empty with trace context off.
    traceparent_str: String,
}

impl RequestData {
    /// Allocates nothing: a request parked on a fiber leaves one of these in
    /// its place, and the next request may never come before it resumes.
    pub(crate) fn new() -> Self {
        Self {
            server_vars: PackedPairs::default(),
            cookie_string: ReusedCStr::default(),
            method_cstr: ReusedCStr::default(),
            query_string: ReusedCStr::default(),
            content_type_string: ReusedCStr::default(),
            content_length: 0,
            request_id_cstr: ReusedCStr::default(),
            body: Bytes::new(),
            body_offset: 0,
            active: false,
            answered: false,
            seq: 0,
            sg_enabled: true,
            method_str: String::new(),
            path_str: String::new(),
            full_uri_str: String::new(),
            scheme_str: String::new(),
            host_str: String::new(),
            port_val: 0,
            query_string_raw: String::new(),
            remote_addr_str: String::new(),
            protocol_version_str: String::new(),
            is_secure: false,
            headers_raw: PackedPairs::default(),
            cookies_parsed: PackedPairs::default(),
            script_name_str: String::new(),
            script_filename_str: String::new(),
            path_info_str: String::new(),
            has_path_info: false,
            denied_pattern_str: String::new(),
            denied: false,
            remote_port: 0,
            trace_id_str: String::new(),
            span_id_str: String::new(),
            parent_span_id_str: String::new(),
            traceparent_str: String::new(),
        }
    }

    /// Mark the slot as holding a request that no Request object has seen yet.
    fn activate(&mut self) {
        static NEXT_SEQ: AtomicU64 = AtomicU64::new(1);
        self.active = true;
        self.answered = false;
        self.seq = NEXT_SEQ.fetch_add(1, Ordering::Relaxed);
    }
}

const SERVER_SOFTWARE: &str = concat!("OxPHP/", env!("CARGO_PKG_VERSION"));

/// Snapshot of process environment variables captured once at startup.
/// Avoids per-request `std::env::vars()` overhead (mutex, UTF-8 validation,
/// allocations) and eliminates a potential data race with PHP `putenv()`.
static ENV_SNAPSHOT: OnceLock<Vec<(CString, CString)>> = OnceLock::new();

fn env_snapshot() -> &'static [(CString, CString)] {
    ENV_SNAPSHOT.get_or_init(|| {
        std::env::vars()
            .filter_map(|(k, v)| Some((CString::new(k).ok()?, CString::new(v).ok()?)))
            .collect()
    })
}

/// The snapshot as the bridge reads it: names, values, value lengths.
struct EnvForBridge {
    keys: Vec<*const c_char>,
    vals: Vec<*const c_char>,
    val_lens: Vec<usize>,
}

// SAFETY: the pointers are into `ENV_SNAPSHOT`, which is never changed or
// dropped once made, and they are only read.
unsafe impl Send for EnvForBridge {}
// SAFETY: as for `Send`.
unsafe impl Sync for EnvForBridge {}

static ENV_FOR_BRIDGE: OnceLock<EnvForBridge> = OnceLock::new();

/// Hand the environment snapshot to the bridge, which interns it in MINIT and
/// folds it into every `$_SERVER`. Call before `php_module_startup()`.
pub fn install_env_snapshot() {
    let env = ENV_FOR_BRIDGE.get_or_init(|| {
        let snapshot = env_snapshot();
        EnvForBridge {
            keys: snapshot.iter().map(|(k, _)| k.as_ptr()).collect(),
            vals: snapshot.iter().map(|(_, v)| v.as_ptr()).collect(),
            val_lens: snapshot.iter().map(|(_, v)| v.to_bytes().len()).collect(),
        }
    });
    // SAFETY: the three arrays hold `keys.len()` entries each and live in a
    // static, as do the strings they point to; the bridge only reads them.
    unsafe {
        bindings::oxphp_bridge_set_env(
            env.keys.as_ptr(),
            env.vals.as_ptr(),
            env.val_lens.as_ptr(),
            env.keys.len(),
        );
    }
}

/// Push a server variable, skipping entries with embedded null bytes.
#[inline]
fn push_server_var(vars: &mut PackedPairs, key: &str, val: &str) {
    vars.push_c_with(
        |out| out.extend_from_slice(key.as_bytes()),
        |out| out.extend_from_slice(val.as_bytes()),
    );
}

/// [`push_server_var`] for a value that has to be built: it is formatted
/// straight into the list, with no string of its own.
#[inline]
fn push_server_var_fmt(vars: &mut PackedPairs, key: &str, val: std::fmt::Arguments<'_>) {
    vars.push_c_with(
        |out| out.extend_from_slice(key.as_bytes()),
        |out| {
            // Writing to a `Vec` cannot fail.
            let _ = std::io::Write::write_fmt(out, val);
        },
    );
}

/// Where `req` was addressed, as `$_SERVER` and the request object give it.
fn request_origin(req: &ScriptRequest) -> request_origin::Origin<'_> {
    let forwarded = request_origin::Forwarded {
        proto: req.forwarded_proto.as_deref(),
        host: req.forwarded_host.as_deref(),
        port: req.forwarded_port,
    };
    let host = req.headers.get(header::HOST).and_then(|v| v.to_str().ok());
    request_origin::resolve(forwarded, host, req.is_tls)
}

/// Set minimal $_SERVER variables for the worker mode boot phase.
/// Called once before php_request_startup() so the worker script
/// sees SCRIPT_FILENAME, DOCUMENT_ROOT, etc. during bootstrap. Under
/// `SUPERGLOBALS_ENABLED=false` it registers none of them and no process
/// environment, as for a request; the request object's script fields are
/// filled either way.
pub fn set_boot_server_vars(script_path: &std::path::Path, document_root: &std::path::Path) {
    REQUEST_DATA.with(|rd| {
        let mut guard = rd.borrow_mut();
        // Through a plain reference, or the fields could not be borrowed apart.
        let data = &mut *guard;
        data.server_vars.clear();
        // A `Request` built before `oxphp_worker()` is live for the boot.
        reset_string(&mut data.script_name_str);
        data.script_name_str.push('/');
        reset_string(&mut data.script_filename_str);
        data.script_filename_str
            .push_str(&script_path.to_string_lossy());

        // SAFETY: reads one process-wide flag, set before any worker thread runs.
        data.sg_enabled = unsafe { bindings::oxphp_bridge_get_superglobals_enabled() };
        if data.sg_enabled {
            let vars = &mut data.server_vars;

            // NOTE: Process environment variables are registered directly from the
            // static snapshot in oxphp_register_server_variables() (zero-clone path).

            push_server_var(vars, "SCRIPT_FILENAME", &data.script_filename_str);
            push_server_var(vars, "DOCUMENT_ROOT", &document_root.to_string_lossy());
            push_server_var(vars, "SERVER_SOFTWARE", SERVER_SOFTWARE);
            push_server_var(vars, "SERVER_PROTOCOL", "HTTP/1.1");
            push_server_var(vars, "REQUEST_METHOD", "GET");
            push_server_var(vars, "REQUEST_URI", "/");
            push_server_var(vars, "SCRIPT_NAME", &data.script_name_str);
            push_server_var(vars, "PHP_SELF", &data.script_name_str);
            push_server_var(vars, "SERVER_NAME", "localhost");
            push_server_var(vars, "SERVER_PORT", "80");
            push_server_var(vars, "REMOTE_ADDR", "127.0.0.1");
            push_server_var(vars, "REMOTE_PORT", "0");
            push_server_var(vars, "QUERY_STRING", "");
            push_server_var(vars, "GATEWAY_INTERFACE", "CGI/1.1");
        }

        data.activate();
    });
}

/// Populate `$_SERVER` for the one-shot CLI role (`oxphp run`). Mirrors the
/// variable set of PHP's own CLI SAPI: PHP_SELF / SCRIPT_NAME are `php_self`,
/// SCRIPT_FILENAME / PATH_TRANSLATED are `script_filename` (both the script's
/// path, or "Standard input code" and "" for code from standard input or `-r`),
/// DOCUMENT_ROOT is empty. This script-identity skeleton is registered unconditionally; the
/// process-environment fold is gated by `sg_enabled` (the shared
/// `oxphp_register_server_variables` callback folds env only when set). The
/// flag is read back from the bridge — the single source of truth that the
/// CLI frontend already populated from `SUPERGLOBALS_ENABLED` before MINIT —
/// so the request side and the bridge always agree. `$argv` / `$argc` are NOT
/// set here, and are unaffected by the flag: PHP builds those from
/// `SG(request_info).argc/argv` during `php_request_startup`. Must be called
/// before `php_request_startup()`.
pub fn set_cli_request_data(php_self: &str, script_filename: &str) {
    REQUEST_DATA.with(|rd| {
        let mut data = rd.borrow_mut();
        data.server_vars.clear();

        let vars = &mut data.server_vars;
        push_server_var(vars, "PHP_SELF", php_self);
        push_server_var(vars, "SCRIPT_NAME", php_self);
        push_server_var(vars, "SCRIPT_FILENAME", script_filename);
        push_server_var(vars, "PATH_TRANSLATED", script_filename);
        push_server_var(vars, "DOCUMENT_ROOT", "");

        data.sg_enabled = unsafe { bindings::oxphp_bridge_get_superglobals_enabled() };
        data.activate();
    });
}

/// Store a oneshot sender for early response delivery.
/// Called from the worker thread before `execute_request()`.
pub fn set_early_tx(start: Instant, tx: oneshot::Sender<ScriptResponse>) {
    EARLY_TX.with(|slot| {
        *slot.borrow_mut() = Some((start, tx));
    });
}

/// Restore EARLY_TX into TLS (for per-fiber restore).
pub(crate) fn restore_early_tx(val: Option<(Instant, oneshot::Sender<ScriptResponse>)>) {
    EARLY_TX.with(|slot| {
        *slot.borrow_mut() = val;
    });
}

/// Take WORKER_REQUEST_START from TLS (for per-fiber save).
pub(crate) fn take_request_start() -> Option<Instant> {
    WORKER_REQUEST_START.with(|cell| cell.take())
}

/// Restore WORKER_REQUEST_START into TLS (for per-fiber restore).
pub(crate) fn restore_request_start(val: Option<Instant>) {
    WORKER_REQUEST_START.with(|cell| cell.set(val));
}

/// Take the worker's strong ref to the current request's CancellationState
/// (for per-fiber save). Parking the Arc in the fiber's TLS slot keeps the
/// cell the C side points at (`fiber->request_cancel_ptr`) alive across the
/// suspension: the per-thread slot below only ever protects the most recently
/// prepared request.
pub(crate) fn take_worker_cancel_state(
) -> Option<std::sync::Arc<crate::bridge::cancel::CancellationState>> {
    WORKER_CANCEL_STATE.with(|slot| slot.borrow_mut().take())
}

/// Restore the request's CancellationState strong ref into TLS (for per-fiber
/// restore).
pub(crate) fn restore_worker_cancel_state(
    val: Option<std::sync::Arc<crate::bridge::cancel::CancellationState>>,
) {
    WORKER_CANCEL_STATE.with(|slot| *slot.borrow_mut() = val);
}

/// Parse the headers a script set into typed `HeaderName`/`HeaderValue` pairs,
/// leaving out what HTTP cannot carry. `None` once the script has set more
/// than [`MAX_SCRIPT_HEADER_NAMES`](crate::types::MAX_SCRIPT_HEADER_NAMES)
/// distinct names.
pub fn parse_raw_headers(raw: &PackedPairs) -> Option<HeaderMap> {
    let mut headers = HeaderMap::new();
    let _ = headers.try_reserve(
        raw.len().min(crate::types::MAX_SCRIPT_HEADER_NAMES)
            + crate::types::HEADERS_ADDED_AFTER_SCRIPT,
    );
    for (name, value) in raw.iter_shared_values() {
        // PHP's own header, on every response while `expose_php` is on, and
        // not a standard name the `http` crate would hold without a copy.
        let name = if name.eq_ignore_ascii_case(b"x-powered-by") {
            HeaderName::from_static("x-powered-by")
        } else {
            let Ok(name) = HeaderName::from_bytes(name) else {
                continue;
            };
            name
        };
        if let Ok(value) = HeaderValue::from_maybe_shared(value) {
            let _ = headers.try_append(name, value);
            if headers.keys_len() > crate::types::MAX_SCRIPT_HEADER_NAMES {
                return None;
            }
        }
    }
    Some(headers)
}

/// How a stream ends for its client.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ResponseEnd {
    Complete,
    /// The transfer fails where the body stops: HTTP/1.1 closes the
    /// connection before the terminating chunk, HTTP/2 resets the stream.
    Cut,
}

/// Attempt to send the response early if `oxphp_bridge_is_finished()` is true
/// and the sender hasn't been consumed yet. Returns true if response was sent.
pub fn try_early_send() -> bool {
    let finished = unsafe { bindings::oxphp_bridge_is_finished() };
    if !finished {
        return false;
    }

    // If streaming is active, finish_request means "end the stream", as the
    // request's end would: one a shutdown function finishes after a failure, or
    // after the drain ended it, is cut.
    if unsafe { bindings::oxphp_bridge_is_streaming() } {
        // SAFETY: reads the cancel cell the bridge holds for this thread's
        // request, which the request keeps alive while its code runs; a null
        // cell reads as no reason.
        let reason = unsafe { bindings::oxphp_bridge_get_cancel_reason() };
        finish_stream(stream_end_at_request_end(reason, request_failed()));
        return true;
    }

    EARLY_TX.with(|slot| {
        let entry = slot.borrow_mut().take();
        if let Some((start, tx)) = entry {
            // `http_response_code()` sets only `SG`, and this response is
            // taken before the request's end collects it.
            collect_response_code();
            // A shutdown function finishing the response of a worker request
            // whose handler threw: the request's end takes the exception only
            // after this response has gone.
            // SAFETY: on the PHP thread running the request, which is the
            // thread whose capture this reads.
            unsafe { take_worker_unhandled_exception() };
            let (body, headers, status, spool, route) = take_response();
            let _ = tx.send(ScriptResponse {
                status,
                headers,
                body,
                spool,
                execution_time_us: start.elapsed().as_micros() as u64,
                stream_rx: None,
                errors: take_request_errors(),
                profile_tree: None,
                late_profile_tree: open_late_profile_tree(),
                cancel_reason: unsafe { bindings::oxphp_bridge_get_cancel_reason() },
                refused: false,
                shed_reason: None,
                route,
            });
            true
        } else {
            false
        }
    })
}

/// Returns true if the early sender has been consumed (response already sent).
pub fn was_early_sent() -> bool {
    EARLY_TX.with(|slot| slot.borrow().is_none())
}

/// Take the early sender from TLS (for panic recovery in the worker thread).
pub fn take_early_tx() -> Option<(Instant, oneshot::Sender<ScriptResponse>)> {
    EARLY_TX.with(|slot| slot.borrow_mut().take())
}

/// Send streaming headers via the EARLY_TX oneshot.
/// Creates the streaming channel on-demand (lazy — avoids heap alloc for non-streaming requests).
/// Takes EARLY_TX from TLS, builds a ScriptResponse with stream_rx, and sends it.
/// Stores the chunk sender in STREAM_TX for subsequent flush_stream_chunk() calls.
/// Returns true if headers were sent.
///
/// A response answered with something in its place — output the spool
/// refused, more header names than a response may carry — goes out whole
/// instead, without a stream, and the script, with nowhere left to write, is
/// stopped as when its client leaves. One ending its response with
/// `oxphp_finish_request()` goes on, as after any answer sent that way.
pub fn send_streaming_headers() -> bool {
    EARLY_TX.with(|slot| {
        let entry = slot.borrow_mut().take();
        if let Some((start, tx)) = entry {
            // In worker mode an exception that left the request's closure is
            // the request's failure, as it is for a buffered early send: a
            // shutdown function that opens the stream gets the 500 with it.
            // SAFETY: on the PHP thread running the request, which is the
            // thread whose capture this reads.
            unsafe { take_worker_unhandled_exception() };

            // Sync the status a script set via `http_response_code()` before it
            // started streaming — that call updates `SG(sapi_headers)` only, and
            // for a streaming response the headers go out now (there is no later
            // `collect_response_code()` at completion to pick it up). Without this
            // a streamed `http_response_code(500)` would ship as 200.
            collect_response_code();

            let (body, headers, status, spool, route) = take_response();
            let answered_instead = RESPONSE.with(|r| r.borrow().spooled.answered_instead());
            let stream_rx = (!answered_instead).then(|| {
                // Create streaming channel on-demand — only when streaming actually starts.
                // This avoids a heap allocation for the vast majority of non-streaming requests.
                let (chunk_tx, chunk_rx) = crate::php::stream_wait::stream_queue();
                STREAM_TX.with(|s| {
                    *s.borrow_mut() = Some(chunk_tx);
                });
                if SCRIPT_ENDED.get() {
                    // SAFETY: on the request's thread, inside its flush; this only
                    // sets a flag the flush reads once it is back in C.
                    unsafe { bindings::oxphp_bridge_wrap_exception_handler_after_flush() };
                }
                chunk_rx
            });
            let _ = tx.send(ScriptResponse {
                status,
                headers,
                body,
                spool,
                execution_time_us: start.elapsed().as_micros() as u64,
                stream_rx,
                // Streaming: errors accumulate on the worker thread for the rest
                // of the stream and are not delivered to the dispatch side — a
                // fatal thrown after these headers is a documented streaming
                // boundary, not attached to the root span.
                errors: Vec::new(),
                profile_tree: None,
                late_profile_tree: open_late_profile_tree(),
                cancel_reason: 0,
                refused: false,
                shed_reason: None,
                route,
            });
            // SAFETY: reads this thread's bridge context; no preconditions.
            let finishing = unsafe { bindings::oxphp_bridge_is_finishing() };
            if answered_instead && !finishing {
                // Not logged as a departure: the answer that took the
                // response's place was.
                abort_as_client_gone();
            }
            true
        } else {
            false
        }
    })
}

/// How long a stream's flush waiting for room on its own thread goes without
/// asking whether it should stop: whether its client has gone, its request is
/// being ended, or the server has begun to drain. Room is not waited for in
/// steps — it wakes the wait as soon as there is some.
const STREAM_WAIT_CHECK: std::time::Duration = std::time::Duration::from_millis(16);

/// Drain the output buffer and send it as a chunk via STREAM_TX.
///
/// The chunk queue is bounded in bytes. With no room in it, the output is left
/// where it is and `true` returned, unless `wait_here`, in which case the room
/// is waited for on this thread — until there is some, or until the request is
/// to stop: its client has gone, it has been cancelled, the engine has an
/// interrupt pending that ends it, or the server has begun to drain and
/// oxphp_finish_request() is not ending the response (see
/// `cancel_stream_for_drain`). `true` then means
/// the wait stopped short of room. The bridge's flush makes the other kind of
/// wait, parking the request in between, and asks for this one only where it
/// cannot park: for the park, a `true` returned without `wait_here` stores in
/// `room_fd` the descriptor that turns readable once there may be room, or -1
/// where there is none to offer and the park has to be timed.
///
/// A receiver found dropped (client disconnected) drops the output, marks the
/// request's cancel cell and raises the interrupt, so the flush that called
/// this asks again on its way out and, where the request is ended when its
/// client leaves, ends it there.
fn flush_stream_chunk(wait_here: bool, room_fd: &mut c_int) -> bool {
    STREAM_TX.with(|slot| {
        let mut slot = slot.borrow_mut();
        let Some(stream) = slot.as_mut() else {
            return false;
        };
        let len = RESPONSE.with(|r| r.borrow().output.len());
        // A flush with no output (heartbeat comment, or the buffer was already
        // drained) is not an error but must still see the drain check.
        if len > 0 {
            let room = if wait_here {
                stream.wait_here(len, STREAM_WAIT_CHECK, stream_wait_should_stop)
            } else {
                stream.try_room(len)
            };
            let room = match room {
                Ok(room) => room,
                Err(NoRoom::Closed) => {
                    // Nobody is left to take it, and a request that writes on
                    // after its client left would otherwise keep all of it.
                    RESPONSE.with(|r| r.borrow_mut().output.clear());
                    mark_stream_client_gone();
                    return false;
                }
                Err(NoRoom::Full(fd)) => {
                    *room_fd = fd.unwrap_or(-1);
                    return true;
                }
                Err(NoRoom::Stopped) => return true,
            };
            let chunk = RESPONSE.with(|r| take_output(&mut r.borrow_mut().output));
            room.send(chunk);
        }
        cancel_stream_for_drain();
        false
    })
}

/// The stream's receiver is gone: its client has disconnected.
fn mark_stream_client_gone() {
    if abort_as_client_gone() {
        tracing::warn!("Stream client disconnected during flush");
    }
}

/// Record on this streaming request that its client is gone, unless a
/// cancellation is recorded already: `connection_aborted()` then answers 1,
/// and the flush it is in ends the request, or else its next write, unless it
/// called `ignore_user_abort(true)`. Whether it was recorded now.
fn abort_as_client_gone() -> bool {
    // SAFETY: on the request's thread; the cancel cell is the one the bridge
    // holds for this request, which keeps it alive while its code runs, and
    // the interrupt is this thread's engine's.
    unsafe {
        if bindings::oxphp_bridge_get_cancel_reason() != 0 {
            return false;
        }
        let _ = bindings::oxphp_bridge_set_cancel_reason(1 /* CLIENT_ABORT */);
        bindings::oxphp_bridge_request_interrupt();
    }
    true
}

/// Server is draining: end the stream on the next opcode even if this flush
/// carried no output (heartbeat comment, or the buffer was already drained).
/// Catches tight flush loops that never suspend, so the fiber scheduler's drain
/// sweep — which only reaches suspended fibers — cannot see them, and a flush
/// waiting for room on its thread, which the sweep cannot reach either.
///
/// The `is_finishing` guard excludes the flushes oxphp_finish_request()
/// makes on a streaming request, those of the output buffers it closes
/// included: they complete the response, and the script's post-response work
/// is an ordinary request for drain purposes — it gets the window, not an
/// immediate cancel.
///
/// Returns whether it cancelled the stream.
fn cancel_stream_for_drain() -> bool {
    // SAFETY: on the request's thread; reads its bridge context and the cancel
    // cell the bridge holds for the request, and raises this thread's engine's
    // interrupt.
    unsafe {
        if bindings::oxphp_bridge_is_draining()
            && bindings::oxphp_bridge_get_cancel_reason() == 0
            && !bindings::oxphp_bridge_is_finishing()
        {
            let _ = bindings::oxphp_bridge_set_cancel_reason(3 /* SHUTDOWN */);
            bindings::oxphp_bridge_request_interrupt();
            return true;
        }
    }
    false
}

/// Whether a flush waiting for room on its thread should stop waiting: the
/// engine has an interrupt pending that ends the request — its time limit, a
/// cancellation, or a drain past its deadline — or the server has begun to
/// drain, which ends a stream unless oxphp_finish_request() is ending it.
fn stream_wait_should_stop() -> bool {
    let ending = unsafe { crate::bridge::ffi::oxphp_bridge_request_end_pending() != 0 };
    ending || cancel_stream_for_drain()
}

/// Whether this thread's request has a stream whose end is not decided yet.
pub fn stream_open() -> bool {
    STREAM_TX.with(|slot| slot.borrow().is_some())
}

thread_local! {
    /// The classic request's script has ended; its shutdown functions and
    /// destructors are what is left. Cleared with the request's data.
    static SCRIPT_ENDED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

/// Call once a classic request's script has ended, before
/// `php_request_shutdown()`. An exception that leaves a shutdown function or a
/// destructor goes to the handler set with `set_exception_handler()`, and PHP
/// counts it as handled; so that it still cuts a stream, the handler is
/// wrapped while a stream is open — now, or when one opens later.
pub fn script_ended() {
    SCRIPT_ENDED.set(true);
    if stream_open() {
        // SAFETY: on the request's thread, between the end of its script and
        // `php_request_shutdown()`: the executor is alive, and no PHP call is
        // under way for a bailout to unwind.
        unsafe { bindings::oxphp_bridge_wrap_exception_handler() };
    }
}

/// Send the output not flushed yet as the stream's last chunk, then end the
/// stream as `end` says: complete, or cut. Called where the request does not
/// wait for its client: once it is over — outside its fiber, on the
/// scheduler's own stack in worker mode — and where the script ends its
/// response and goes on without it. So the last chunk does not wait for room
/// in the queue: it is output the request holds already. Without a stream it
/// does nothing.
pub fn finish_stream(end: ResponseEnd) {
    let unsent = flush_stream_chunk(false, &mut -1);
    let Some(stream) = STREAM_TX.with(|slot| slot.borrow_mut().take()) else {
        return;
    };
    let tail = unsent.then(|| RESPONSE.with(|r| take_output(&mut r.borrow_mut().output)));
    stream.finish(tail, end == ResponseEnd::Cut);
}

/// How a stream still open when its request ends ends for its client: cut
/// short when the request failed or the server ended it by draining, complete
/// otherwise. A failure before the headers went out gets an error status
/// instead; once they have, the cut is all that keeps the client from taking
/// what it received for the whole response.
pub fn stream_end_at_request_end(cancel_reason: u8, failed: bool) -> ResponseEnd {
    if failed || cancel_reason == crate::bridge::cancel::CancelReason::Shutdown as u8 {
        ResponseEnd::Cut
    } else {
        ResponseEnd::Complete
    }
}

/// Whether the request on this thread has failed: `ResponseBuffers::failed`, or
/// in worker mode an exception that left the closure, which the request's end
/// records only once its shutdown functions have run.
pub fn request_failed() -> bool {
    // SAFETY: reads this thread's own capture slot; no preconditions.
    RESPONSE.with(|r| r.borrow().failed) || unsafe { bindings::oxphp_bridge_has_unhandled() }
}

/// Build request data from a ScriptRequest and store in thread-local.
/// Reuses the existing Vec capacity from previous requests.
/// Must be called BEFORE php_request_startup().
pub fn set_request_data(req: &ScriptRequest) {
    fill_request_data(req);
    crate::php::php_log::EchoMark::clear();

    // Set SG(request_info) so PHP parses $_GET, $_POST, $_FILES, $_COOKIE.
    // This MUST happen before php_request_startup().
    // When superglobals disabled, still set method/content-type for php://input.
    //
    // Projected under the borrow and handed on without it, as
    // `restore_request_data` does: the pointers name strings the slot owns.
    let (method_cstr, qs_ptr, ct_ptr, content_length) =
        REQUEST_DATA.with(|rd| request_info_ptrs(&rd.borrow()));
    unsafe {
        bindings::oxphp_bridge_set_request_info(method_cstr, qs_ptr, ct_ptr, content_length);
    }
}

/// Fill the script fields of `data`: SCRIPT_NAME, SCRIPT_FILENAME, PATH_INFO
/// and the deny metadata.
fn fill_script_fields(data: &mut RequestData, req: &ScriptRequest) {
    reset_string(&mut data.script_name_str);
    reset_string(&mut data.path_info_str);
    reset_string(&mut data.denied_pattern_str);

    if let Some(meta) = &req.denied_meta {
        // Deny-fallback: a different script runs than the URI requested.
        // SCRIPT_NAME must identify the fallback script (CGI contract), not
        // the attacker-requested URI. PATH_INFO carries the original sanitized
        // URI (with leading `/` per CGI/1.1 §4.1.6) so the fallback can route
        // on it.
        //
        // `fallback_script_uri` is precomputed at config load using the
        // canonical DOCUMENT_ROOT — deriving it here via
        // `strip_prefix(&req.document_root)` would be wrong because the raw
        // `DOCUMENT_ROOT` may differ from its canonical form (e.g. `/tmp` vs
        // `/private/tmp` on macOS, or any symlinked deployment), causing a
        // silent fallback to the attacker URI.
        data.script_name_str.push_str(&meta.fallback_script_uri);
        // `meta.path` is stored without the leading slash.
        data.path_info_str.reserve(1 + meta.path.len());
        data.path_info_str.push('/');
        data.path_info_str.push_str(&meta.path);
        data.has_path_info = true;
        data.denied_pattern_str.push_str(&meta.pattern);
        data.denied = true;
    } else {
        // SCRIPT_NAME is the resolved script path relative to the document
        // root — both decoded, since `script_path` is built by joining the
        // *decoded* sanitized URI onto `document_root`, so it cannot be sliced
        // out of the percent-encoded URI.
        let script_name = req
            .script_path
            .strip_prefix(&*req.document_root)
            .ok()
            .map(|rel| rel.to_string_lossy())
            .unwrap_or_else(|| {
                // Worker script configured outside the document root — fall
                // back to its basename.
                req.script_path
                    .file_name()
                    .map(|f| f.to_string_lossy())
                    .unwrap_or_default()
            });
        data.script_name_str.reserve(1 + script_name.len());
        data.script_name_str.push('/');
        data.script_name_str.push_str(&script_name);
        data.has_path_info = req.path_info.is_some();
        if let Some(path_info) = &req.path_info {
            data.path_info_str.push_str(path_info);
        }
        data.denied = false;
    }

    reset_string(&mut data.script_filename_str);
    data.script_filename_str
        .push_str(&req.script_path.to_string_lossy());
}

/// Everything [`set_request_data`] does short of writing `SG(request_info)` —
/// the one step that needs the engine started on the calling thread.
fn fill_request_data(req: &ScriptRequest) {
    use std::fmt::Write as _;

    REQUEST_DATA.with(|rd| {
        let mut guard = rd.borrow_mut();
        // Through a plain reference, or the fields could not be borrowed apart.
        let data = &mut *guard;
        let query_string = req.query_string();

        // Extract cookie string for read_cookies callback
        data.cookie_string.reset();
        if let Some(cookie) = req
            .headers
            .get(header::COOKIE)
            .and_then(|v| v.to_str().ok())
        {
            data.cookie_string.set(cookie.as_bytes());
        }

        let sg_enabled = unsafe { bindings::oxphp_bridge_get_superglobals_enabled() };
        data.sg_enabled = sg_enabled;

        data.server_vars.reset();

        // Format remote IP once — reused for both server_vars and object API
        data.remote_addr_str.clear();
        let _ = write!(data.remote_addr_str, "{}", req.remote_addr.ip());
        data.remote_port = req.remote_addr.port();

        fill_script_fields(data, req);

        data.trace_id_str.clear();
        data.trace_id_str.push_str(&req.trace_id);
        data.span_id_str.clear();
        data.span_id_str.push_str(&req.span_id);
        data.parent_span_id_str.clear();
        data.parent_span_id_str.push_str(&req.parent_span_id);
        data.traceparent_str.clear();
        data.traceparent_str.push_str(&req.traceparent);

        if !sg_enabled {
            // Skip server_vars population — object API fields below are always populated.
        } else {
            let vars = &mut data.server_vars;

            // The process environment is not among these:
            // oxphp_register_server_variables() adds it from the static snapshot.

            // CGI/1.1 standard variables
            push_server_var(vars, "REQUEST_METHOD", req.method.as_str());
            push_server_var(
                vars,
                "REQUEST_URI",
                req.uri
                    .path_and_query()
                    .map(|pq| pq.as_str())
                    .unwrap_or("/"),
            );
            push_server_var(vars, "QUERY_STRING", query_string);
            let protocol = match req.version {
                http::Version::HTTP_10 => "HTTP/1.0",
                http::Version::HTTP_11 => "HTTP/1.1",
                http::Version::HTTP_2 => "HTTP/2",
                http::Version::HTTP_3 => "HTTP/3",
                _ => "HTTP/1.1",
            };
            push_server_var(vars, "SERVER_PROTOCOL", protocol);

            push_server_var(vars, "SCRIPT_NAME", &data.script_name_str);
            push_server_var(vars, "DOCUMENT_URI", &data.script_name_str);
            if data.has_path_info {
                push_server_var_fmt(
                    vars,
                    "PHP_SELF",
                    format_args!("{}{}", data.script_name_str, data.path_info_str),
                );
                push_server_var(vars, "PATH_INFO", &data.path_info_str);
            } else {
                push_server_var(vars, "PHP_SELF", &data.script_name_str);
            }
            if data.denied {
                push_server_var(vars, "OXPHP_DENIED_PATH", &data.path_info_str);
                push_server_var(vars, "OXPHP_DENIED_PATTERN", &data.denied_pattern_str);
            }

            push_server_var(vars, "SCRIPT_FILENAME", &data.script_filename_str);

            // DOCUMENT_ROOT
            push_server_var(vars, "DOCUMENT_ROOT", &req.document_root.to_string_lossy());

            // Server identification
            push_server_var(vars, "SERVER_SOFTWARE", SERVER_SOFTWARE);
            push_server_var(vars, "GATEWAY_INTERFACE", "CGI/1.1");

            // Connection info
            push_server_var(vars, "REMOTE_ADDR", &data.remote_addr_str);
            push_server_var_fmt(vars, "REMOTE_PORT", format_args!("{}", data.remote_port));

            let origin = request_origin(req);
            // HTTPS indicator (CGI/1.1: "on" when TLS is active)
            if origin.secure {
                push_server_var(vars, "HTTPS", "on");
            }

            // REQUEST_SCHEME: "http" or "https" (PHP-FPM / nginx convention)
            push_server_var(vars, "REQUEST_SCHEME", origin.scheme());

            push_server_var(vars, "SERVER_NAME", origin.host.unwrap_or("localhost"));
            push_server_var_fmt(vars, "SERVER_PORT", format_args!("{}", origin.port));

            // CONTENT_TYPE and CONTENT_LENGTH (no HTTP_ prefix per CGI spec)
            if let Some(ct) = header_field_value(&req.headers, &header::CONTENT_TYPE) {
                push_server_var(vars, "CONTENT_TYPE", &ct);
            }
            if let Some(cl) = req.headers.get(header::CONTENT_LENGTH) {
                if let Ok(cl_str) = cl.to_str() {
                    push_server_var(vars, "CONTENT_LENGTH", cl_str);
                }
            }

            // Request headers as HTTP_{UPPER_SNAKE_CASE}, one key per name
            // (except Content-Type and Content-Length which are handled above without HTTP_ prefix,
            // and names with `_` or `.`, skipped below)
            for name in req.headers.keys() {
                if name == header::CONTENT_TYPE || name == header::CONTENT_LENGTH {
                    continue;
                }
                // `X_Forwarded_For` would land on HTTP_X_FORWARDED_FOR, the key of
                // the `X-Forwarded-For` a proxy in front may have set. A name with
                // a `.` would get a key no PHP setup makes: the registration below
                // stores names as they are, and PHP's own puts `_` for the `.`.
                // Both are left out, as nginx does by default; the object API
                // still returns them.
                if name.as_str().bytes().any(|b| b == b'_' || b == b'.') {
                    continue;
                }
                let Some(val_str) = header_field_value(&req.headers, name) else {
                    continue;
                };

                vars.push_c_with(
                    |out| {
                        out.extend_from_slice(b"HTTP_");
                        out.extend(name.as_str().bytes().map(|b| {
                            if b == b'-' {
                                b'_'
                            } else {
                                b.to_ascii_uppercase()
                            }
                        }));
                    },
                    |out| out.extend_from_slice(val_str.as_bytes()),
                );
            }

            // No REQUEST_TIME / REQUEST_TIME_FLOAT: php_register_server_variables()
            // sets both, as numbers, right after the SAPI callback returns.

            // Trace context variables (when tracing is enabled)
            if !data.trace_id_str.is_empty() {
                push_server_var(vars, "OXPHP_TRACE_ID", &data.trace_id_str);
                push_server_var(vars, "OXPHP_SPAN_ID", &data.span_id_str);
                push_server_var(vars, "OXPHP_PARENT_SPAN_ID", &data.parent_span_id_str);
                push_server_var(vars, "OXPHP_TRACEPARENT", &data.traceparent_str);
            }
        } // end if sg_enabled

        // Strings for SG(request_info) — stored as C strings so pointers
        // remain valid through php_request_shutdown().
        data.query_string.reset();
        if !query_string.is_empty() {
            data.query_string.set(query_string.as_bytes());
        }

        data.content_type_string.reset();
        if let Some(content_type) = header_field_value(&req.headers, &header::CONTENT_TYPE) {
            data.content_type_string.set(content_type.as_bytes());
        }

        data.body = req.body.clone();
        data.body_offset = 0;

        // ── Object API fields ──
        reset_string(&mut data.method_str);
        data.method_str.push_str(req.method.as_str());

        reset_string(&mut data.path_str);
        data.path_str.push_str(req.uri.path());

        let origin = request_origin(req);
        data.is_secure = origin.secure;
        data.scheme_str.clear();
        data.scheme_str.push_str(origin.scheme());

        reset_string(&mut data.host_str);
        data.host_str.push_str(origin.host.unwrap_or(""));
        data.port_val = origin.port;

        reset_string(&mut data.query_string_raw);
        data.query_string_raw.push_str(query_string);

        data.protocol_version_str.clear();
        data.protocol_version_str
            .push_str(request_origin::protocol_version(req.version));

        // Build full URI: scheme://host[:port]/path[?query]
        {
            let default_port: u16 = if origin.secure { 443 } else { 80 };
            let uri = &mut data.full_uri_str;
            reset_string(uri);
            let _ = write!(uri, "{}://{}", data.scheme_str, data.host_str);
            if data.port_val != default_port {
                let _ = write!(uri, ":{}", data.port_val);
            }
            uri.push_str(req.uri.path());
            if !query_string.is_empty() {
                uri.push('?');
                uri.push_str(query_string);
            }
        }

        // Store raw headers for object API iteration, one entry per name
        data.headers_raw.reset();
        for name in req.headers.keys() {
            if let Some(v) = header_field_value(&req.headers, name) {
                data.headers_raw
                    .push(name.as_str().as_bytes(), v.as_bytes());
            }
        }

        // Parse cookies from Cookie header
        data.cookies_parsed.reset();
        if let Some(cookie_hdr) = req.headers.get(header::COOKIE) {
            if let Ok(cookie_str) = cookie_hdr.to_str() {
                let max_input_vars = MAX_INPUT_VARS.load(Ordering::Relaxed);
                parse_cookie_pairs(cookie_str, max_input_vars, &mut data.cookies_parsed);
            }
        }

        data.activate();

        // Set request ID in bridge TLS so oxphp_request_id() returns it.
        data.request_id_cstr.set(req.request_id.as_bytes());
        // SAFETY: a NUL-terminated pointer, valid for this call; the bridge
        // copies the bytes into its own per-request context.
        unsafe {
            bindings::oxphp_bridge_set_request_id(data.request_id_cstr.as_ptr());
        }

        // The method string is owned by the slot rather than by this call: PHP
        // holds the pointer for the whole request, and a resumed fiber has to be
        // handed the same one again (see `restore_request_data`).
        data.method_cstr.set(req.method.as_str().as_bytes());
        data.content_length = req
            .headers
            .get(header::CONTENT_LENGTH)
            .and_then(|v| v.to_str().ok())
            .and_then(|s| s.parse::<i64>().ok())
            .unwrap_or(0);
    });
}

/// The pointers `SG(request_info)` holds for a request, borrowed from the slot
/// that owns the strings. PHP keeps them for the whole request, so they must
/// come from `RequestData` and not from a temporary.
fn request_info_ptrs(data: &RequestData) -> (*const c_char, *const c_char, *const c_char, c_long) {
    (
        data.method_cstr.as_ptr(),
        // A query string is only handed over when superglobals are on: it is
        // what PHP parses $_GET out of.
        if data.sg_enabled {
            data.query_string.as_ptr()
        } else {
            std::ptr::null()
        },
        data.content_type_string.as_ptr(),
        data.content_length as c_long,
    )
}

/// Take this request's SAPI data out of TLS (per-fiber save).
///
/// The slot is one per worker thread, and the scheduler prepares the next
/// request into it from the event-loop tick — that is, while other requests are
/// parked. Left standing, a suspended request's path, headers, cookies, query
/// and body are overwritten by whichever request the worker accepts in the
/// window, and the object API hands them to it on resume while its superglobals
/// (already carried across the suspension) still say otherwise.
pub(crate) fn take_request_data() -> RequestData {
    REQUEST_DATA.with(|rd| std::mem::replace(&mut *rd.borrow_mut(), RequestData::new()))
}

/// Take the "this request started with profiling on" flag off the thread,
/// leaving it clear.
///
/// One slot per worker thread, written by every request the scheduler admits
/// and read by each request's own teardown — so a request parked across a
/// neighbour's start answers its own `do_finalize` question with the
/// neighbour's mode.
pub(crate) fn take_profiling_was_active() -> bool {
    PROFILING_WAS_ACTIVE.with(|f| f.replace(false))
}

/// Give a fiber its profiling-active flag back (counterpart of
/// `take_profiling_was_active`).
pub(crate) fn restore_profiling_was_active(value: bool) {
    PROFILING_WAS_ACTIVE.with(|f| f.set(value));
}

/// Give a fiber its SAPI data back (counterpart of `take_request_data`).
///
/// Re-points `SG(request_info)` at this request's strings, which is not
/// optional: PHP holds those pointers for the length of a request, and they
/// currently name the strings of whatever request the thread touched last —
/// strings this call frees along with the slot it replaces.
///
/// The bridge's request-info setter also resets `SG(sapi_headers)`
/// `.http_response_code` to 200, so this must run before the caller re-installs
/// the resumed request's own status — which is the order
/// `oxphp_fiber_restore_php_state` has: it restores the Rust context first and
/// the saved SAPI headers after.
pub(crate) fn restore_request_data(data: RequestData) {
    // The pointers are projected under the borrow and handed on without it: they
    // name the strings of the request this call has just put in the slot, and
    // nothing that could replace them runs before the bridge has them.
    let (method, query_string, content_type, content_length, request_id) =
        REQUEST_DATA.with(|rd| {
            let mut slot = rd.borrow_mut();
            *slot = data;
            let (method, query_string, content_type, content_length) = request_info_ptrs(&slot);
            let request_id = slot.request_id_cstr.as_ptr();
            (
                method,
                query_string,
                content_type,
                content_length,
                request_id,
            )
        });

    unsafe {
        bindings::oxphp_bridge_set_request_info(method, query_string, content_type, content_length);
        // Copied into the bridge context rather than held, unlike the four above.
        bindings::oxphp_bridge_set_request_id(request_id);
    }
}

/// Clear request data from thread-local.
/// Retains buffer capacity for reuse by the next request, but shrinks if oversized.
/// Must be called AFTER php_request_shutdown().
pub fn clear_request_data() {
    SCRIPT_ENDED.set(false);
    REQUEST_DATA.with(|rd| {
        let mut data = rd.borrow_mut();
        data.server_vars.reset();
        data.cookie_string.reset();
        data.method_cstr.reset();
        data.query_string.reset();
        data.content_type_string.reset();
        data.content_length = 0;
        data.request_id_cstr.reset();
        data.body = Bytes::new();
        data.body_offset = 0;
        data.active = false;
        data.sg_enabled = true;

        // Clear object API fields (retain Vec capacity for reuse)
        reset_string(&mut data.method_str);
        reset_string(&mut data.path_str);
        reset_string(&mut data.full_uri_str);
        data.scheme_str.clear();
        reset_string(&mut data.host_str);
        data.port_val = 0;
        reset_string(&mut data.query_string_raw);
        data.remote_addr_str.clear();
        data.protocol_version_str.clear();
        data.is_secure = false;
        data.headers_raw.reset();
        data.cookies_parsed.reset();
        reset_string(&mut data.script_name_str);
        reset_string(&mut data.script_filename_str);
        reset_string(&mut data.path_info_str);
        data.has_path_info = false;
        reset_string(&mut data.denied_pattern_str);
        data.denied = false;
        data.remote_port = 0;
        data.trace_id_str.clear();
        data.span_id_str.clear();
        data.parent_span_id_str.clear();
        data.traceparent_str.clear();
    });

    // Clear SG(request_info) and bridge context so PHP doesn't hold stale references.
    unsafe {
        bindings::oxphp_bridge_set_request_info(
            std::ptr::null(),
            std::ptr::null(),
            std::ptr::null(),
            0,
        );
        bindings::oxphp_bridge_set_request_id(std::ptr::null());
        // Cancellation state is reset by oxphp_bridge_reset_request_ctx()
        // (called earlier via clear_request_data).
    }
}

// FFI declarations for the C bridge wrapper callbacks
extern "C" {
    fn oxphp_bridge_ub_write(str: *const c_char, str_length: usize) -> usize;
    fn oxphp_bridge_flush(server_context: *mut c_void);
}

/// Build the custom SAPI module struct.
///
/// All string pointers use `b"...\0"` byte literals which have `'static` lifetime.
pub fn build_sapi_module() -> sapi_module_struct {
    // Register Rust implementations with the bridge so the C wrappers can call them.
    // The C wrappers check deadline/cancellation BEFORE calling Rust, and bailout
    // from C (longjmp stays within C frames, never crosses Rust FFI).
    // SAFETY: stores pointers to functions that live as long as the process, before
    // PHP starts and so before any thread could call one.
    unsafe {
        bindings::oxphp_bridge_set_sapi_callbacks(
            Some(oxphp_ub_write),
            Some(oxphp_flush),
            Some(oxphp_client_gone),
        );
    }

    sapi_module_struct {
        name: c"cli-server".as_ptr() as *mut c_char,
        pretty_name: c"OxPHP".as_ptr() as *mut c_char,

        startup: Some(oxphp_startup),
        shutdown: Some(oxphp_shutdown),

        activate: Some(oxphp_activate),
        deactivate: Some(oxphp_deactivate),

        ub_write: Some(oxphp_bridge_ub_write),
        flush: Some(oxphp_bridge_flush),
        get_stat: None,
        getenv: None,

        sapi_error: zend_error as *mut c_void,

        header_handler: Some(oxphp_header_handler),
        send_headers: Some(oxphp_send_headers),
        send_header: None,

        read_post: Some(oxphp_read_post),
        read_cookies: Some(oxphp_read_cookies),

        register_server_variables: Some(oxphp_register_server_variables),
        log_message: Some(oxphp_log_message),
        get_request_time: Some(oxphp_get_request_time),
        terminate_process: None,

        php_ini_path_override: std::ptr::null_mut(),
        default_post_reader: None,
        treat_data: None,
        executable_location: std::ptr::null_mut(),

        php_ini_ignore: 0,
        php_ini_ignore_cwd: 0,

        get_fd: None,
        force_http_10: None,
        get_target_uid: None,
        get_target_gid: None,
        input_filter: None,
        ini_defaults: Some(bindings::oxphp_bridge_server_ini_defaults),
        phpinfo_as_text: 0,

        ini_entries: std::ptr::null(),

        additional_functions: std::ptr::null(),
        input_filter_init: None,
        #[cfg(any(php_v8_5, php_v8_6))]
        pre_request_init: None,
    }
}

/// Build the CLI-personality SAPI module for the one-shot `oxphp run` role.
///
/// Mirrors PHP's own `sapi/cli/php_cli.c`: the SAPI name is `"cli"` (so
/// `PHP_SAPI === 'cli'` and `php_sapi_name()` returns `"cli"`), output goes
/// straight to stdout, PHP's log to stderr when `error_log` is unset, and
/// header handling is a no-op (there is no HTTP response). Displayed errors go
/// to stderr through `display_errors=stderr`, a default php.ini overrides, as
/// it overrides php-cli's `display_errors=1`. `register_server_variables` is
/// shared with the web module — the CLI variable set is staged via
/// [`set_cli_request_data`]. `$argv`/`$argc` come from
/// `SG(request_info).argc/argv` (see [`bindings::oxphp_bridge_set_cli_args`]).
///
/// `ini_entries` is a newline-separated `key=value` block (the CLI defaults
/// other than the ones `ini_defaults` sets, plus any `-d` overrides); the
/// pointer must remain valid for the process lifetime. `executable_location`
/// is the path PHP resolves `PHP_BINARY` from during module startup (null
/// leaves it `''`); it must stay valid for the process lifetime too, since `sapi_module`
/// keeps it. Output bypasses the web module's per-request buffer: the bridge's
/// CLI ub_write writes it to fd 1 and, when a write fails anywhere but on an
/// async pool thread, handles the failure as php-cli does.
pub fn build_cli_sapi_module(
    ini_entries: *const c_char,
    executable_location: *mut c_char,
) -> sapi_module_struct {
    sapi_module_struct {
        name: c"cli".as_ptr() as *mut c_char,
        pretty_name: c"OxPHP CLI".as_ptr() as *mut c_char,

        startup: Some(oxphp_startup),
        shutdown: Some(oxphp_shutdown),

        activate: Some(oxphp_activate),
        deactivate: Some(oxphp_deactivate),

        ub_write: Some(bindings::oxphp_bridge_cli_ub_write),
        flush: Some(cli_flush),
        get_stat: None,
        getenv: None,

        sapi_error: zend_error as *mut c_void,

        // No HTTP response in CLI: headers are ignored.
        header_handler: None,
        send_headers: Some(cli_send_headers),
        send_header: None,

        // php://input from stdin is out of scope for the one-shot role.
        read_post: None,
        read_cookies: Some(cli_read_cookies),

        register_server_variables: Some(oxphp_register_server_variables),
        log_message: Some(cli_log_message),
        get_request_time: Some(oxphp_get_request_time),
        terminate_process: None,

        php_ini_path_override: std::ptr::null_mut(),
        default_post_reader: None,
        treat_data: None,
        executable_location,

        php_ini_ignore: 0,
        php_ini_ignore_cwd: 0,

        get_fd: None,
        force_http_10: None,
        get_target_uid: None,
        get_target_gid: None,
        input_filter: None,
        ini_defaults: Some(bindings::oxphp_bridge_cli_ini_defaults),
        // php-cli sets this to 1 so phpinfo() emits plain text, not HTML
        // (sapi/cli/php_cli.c).
        phpinfo_as_text: 1,

        ini_entries,

        additional_functions: std::ptr::null(),
        input_filter_init: None,
        #[cfg(any(php_v8_5, php_v8_6))]
        pre_request_init: None,
    }
}

// ─── CLI SAPI Callbacks (oxphp run) ──────────────────────────

/// Write `buf` to `fd`, returning the number of bytes actually written.
/// Retries on a signal interrupt (php-cli does the same — a SIGALRM or SIGCHLD
/// mid-write must not truncate output) and waits for writability on EAGAIN
/// (non-blocking fd); gives up on any other error or on a 0-length write.
unsafe fn write_all_fd(fd: c_int, buf: &[u8]) -> usize {
    let mut written = 0usize;
    while written < buf.len() {
        let n = libc::write(
            fd,
            buf.as_ptr().add(written) as *const std::ffi::c_void,
            buf.len() - written,
        );
        if n > 0 {
            written += n as usize;
            continue;
        }
        if n == 0 {
            break;
        }
        match std::io::Error::last_os_error().raw_os_error() {
            Some(libc::EINTR) => continue,
            Some(libc::EAGAIN) => {
                let mut pfd = libc::pollfd {
                    fd,
                    events: libc::POLLOUT,
                    revents: 0,
                };
                libc::poll(&mut pfd, 1, -1);
                continue;
            }
            _ => break,
        }
    }
    written
}

/// No-op: stdout writes via `write(2)` are not buffered at the libc level.
unsafe extern "C" fn cli_flush(_server_context: *mut c_void) {}

/// No cookies on the command line, as php-cli answers. The async pool's threads
/// set `SG(server_context)` for their request, and `sapi_activate()` then calls
/// this hook without a NULL check (PHP 8.4 / 8.5 `main/SAPI.c`).
unsafe extern "C" fn cli_read_cookies() -> *mut c_char {
    std::ptr::null_mut()
}

/// CLI has no HTTP headers; report them as sent so PHP proceeds.
unsafe extern "C" fn cli_send_headers(_sapi_headers: *mut sapi_headers_struct) -> c_int {
    1 // SAPI_HEADER_SENT_SUCCESSFULLY
}

/// Route PHP log/error messages to stderr (fd 2), matching php-cli.
unsafe extern "C" fn cli_log_message(message: *const c_char, _syslog_type: c_int) {
    if message.is_null() {
        return;
    }
    let msg = std::ffi::CStr::from_ptr(message);
    write_all_fd(2, msg.to_bytes());
    write_all_fd(2, b"\n");
}

// ─── SAPI Callbacks: Superglobals ────────────────────────────

/// Callback: register $_SERVER variables.
/// Called by PHP to populate $_SERVER.
///
/// Registers static env snapshot first (by reference — no per-request clone),
/// then per-request CGI/HTTP vars which override any env duplicates.
///
/// The `REQUEST_DATA` borrow is projected to the buffers' addresses and released
/// before the first call into PHP, which can run the script's own code. With
/// `display_errors` off, an environment variable whose name nests deeper than
/// `max_input_nesting_level` raises a warning, the script's error handler, if it
/// has set one, runs from inside the registration, and an `E_USER_ERROR` raised
/// there is a fatal: it unwinds by longjmp, straight out of this frame, running
/// no Rust destructor on the way. A borrow guard still alive at that point would
/// leave `REQUEST_DATA` borrowed for the rest of this thread's life, and the next
/// `borrow_mut` would panic inside an `extern "C"` frame: a non-unwinding panic,
/// which aborts the process rather than failing one request. PHP reads the
/// unconsumed request body through that same state from `php_request_shutdown` on
/// every request, so the abort is immediate.
///
/// Dropping the guard is safe for the walk, which holds the buffers and not the
/// slot. An error handler run before it can park the fiber, and the request
/// the worker then admits fills the slot: `take_request_data` has by then moved
/// this request's `RequestData` out of it, and moving it leaves the buffers where
/// they are. Only filling or clearing the slot changes them, and neither happens
/// to this request's data until its walk has ended.
unsafe extern "C" fn oxphp_register_server_variables(track_vars_array: *mut c_void) {
    let Some((sg_enabled, count, vars)) = REQUEST_DATA.with(|rd| {
        let data = rd.borrow();
        data.active.then(|| {
            let vars = &data.server_vars;
            (data.sg_enabled, vars.len(), vars.as_raw())
        })
    }) else {
        return;
    };

    // Process environment first; per-request CGI vars below override any
    // matching keys.
    if sg_enabled {
        // SAFETY: PHP passes its own $_SERVER array, live for this callback.
        unsafe { bindings::oxphp_bridge_register_env(track_vars_array, count) };
    }

    // Register per-request CGI/HTTP variables (override env vars). Their names
    // go in as they are: each is one of the server's own, or HTTP_ and a header
    // name, which has no space or '[' in it (RFC 9110 section 5.6.2) and is left
    // out when it has a '.'.
    // SAFETY: the buffers are left alone for the length of the walk, as above.
    for (key, value) in unsafe { vars.iter() } {
        // SAFETY: the array is live as above, and the bridge copies both strings
        // out by length.
        unsafe {
            bindings::oxphp_bridge_register_server_var(
                track_vars_array,
                key.as_ptr() as *const c_char,
                key.len(),
                value.as_ptr() as *const c_char,
                value.len(),
            );
        }
    }
}

/// Callback: return raw Cookie header string for PHP to parse into $_COOKIE.
/// The returned pointer must remain valid through php_request_shutdown(). It
/// names a buffer this request's `RequestData` owns, which only filling or
/// clearing its slot overwrites, and both come after that shutdown.
unsafe extern "C" fn oxphp_read_cookies() -> *mut c_char {
    REQUEST_DATA.with(|rd| {
        let data = rd.borrow();
        if data.active {
            data.cookie_string.as_ptr() as *mut c_char
        } else {
            std::ptr::null_mut()
        }
    })
}

/// Callback: read POST body data for PHP to parse into $_POST/$_FILES/php://input.
/// Called repeatedly until it returns 0.
unsafe extern "C" fn oxphp_read_post(buffer: *mut c_char, count_bytes: usize) -> usize {
    REQUEST_DATA.with(|rd| {
        let mut data = rd.borrow_mut();
        if !data.active {
            return 0;
        }

        let remaining = data.body.len().saturating_sub(data.body_offset);
        if remaining == 0 {
            return 0;
        }

        let to_copy = remaining.min(count_bytes);
        let src = &data.body[data.body_offset..data.body_offset + to_copy];
        std::ptr::copy_nonoverlapping(src.as_ptr(), buffer as *mut u8, to_copy);
        data.body_offset += to_copy;
        to_copy
    })
}

// ─── Module Lifecycle ───────────────────────────────────────

unsafe extern "C" fn oxphp_startup(_module: *mut sapi_module_struct) -> c_int {
    0 // SUCCESS
}

unsafe extern "C" fn oxphp_shutdown(_module: *mut sapi_module_struct) -> c_int {
    0 // SUCCESS
}

// ─── Request Lifecycle ──────────────────────────────────────

/// Called by PHP at the start of each request (during php_request_startup).
/// Clears per-request state so the output handler chain starts clean.
unsafe extern "C" fn oxphp_activate() -> c_int {
    RESPONSE.with(|r| {
        let mut resp = r.borrow_mut();
        resp.headers.clear();
        resp.status_code = 200;
    });
    0 // SUCCESS
}

/// Called by PHP at the end of each request (during php_request_shutdown).
unsafe extern "C" fn oxphp_deactivate() -> c_int {
    0 // SUCCESS
}

// ─── Output Capture ─────────────────────────────────────────

/// Check if the Tokio receiver was dropped (client disconnected / timeout fired).
/// Records `CLIENT_ABORT` in the bridge cancellation cell and raises the interrupt.
/// `oxphp_bridge_flush` checks the cell again once `oxphp_flush` returns, so the
/// flush that found the client gone is where the request learns of it — where
/// `connection_aborted()` becomes true and the cancellation is acted on (see
/// `oxphp_mark_cancelled_bailout`), not a later flush. Only logs once per request.
///
/// Probes both channels:
/// - `EARLY_TX`: present until `send_streaming_headers()` consumes it (covers
///   pre-stream and non-streaming requests).
/// - `STREAM_TX`: present after streaming starts (covers SSE / chunked output).
unsafe fn check_client_disconnected() {
    if bindings::oxphp_bridge_get_cancel_reason() != 0 {
        return;
    }
    if receiver_dropped() {
        tracing::warn!("Client disconnected, requesting PHP cancellation");
        let _ = bindings::oxphp_bridge_set_cancel_reason(1 /* CLIENT_ABORT */);
        bindings::oxphp_bridge_request_interrupt();
    }
}

/// Whether what was to take the response is gone.
fn receiver_dropped() -> bool {
    EARLY_TX.with(|slot| slot.borrow().as_ref().is_some_and(|(_, tx)| tx.is_closed()))
        || STREAM_TX.with(|slot| {
            slot.borrow()
                .as_ref()
                .is_some_and(|stream| stream.is_closed())
        })
}

/// Whether nobody is left to take what the request writes: its client has gone,
/// or it streams and was answered with something in place of the stream (see
/// `send_streaming_headers`), where nothing else would end its loop. One that
/// ended its response itself writes to nobody by its own choice and goes on.
unsafe extern "C" fn oxphp_client_gone() -> c_int {
    let gone = receiver_dropped()
        || (bindings::oxphp_bridge_is_streaming()
            && !bindings::oxphp_bridge_is_finished()
            && was_early_sent()
            && !stream_open());
    gone as c_int
}

unsafe extern "C" fn oxphp_ub_write(str: *const c_char, str_length: usize) -> usize {
    if str.is_null() || str_length == 0 {
        return 0;
    }

    // No check_client_disconnected() here — too expensive for the hot path. A
    // client that left is found out at a flush, or by the connection, which
    // records the cancellation in the request's cell and kicks the worker
    // (worker_registry::cancel_request); the bridge checks that cell before
    // every write reaches this function.

    // After finish_request (non-streaming): discard output to avoid memory growth.
    // After finish_request (streaming): also discard — stream is closed.
    if bindings::oxphp_bridge_is_finished() && was_early_sent() {
        return str_length;
    }

    // In both streaming and buffered modes, buffer into RESPONSE.output.
    // For streaming, the actual channel send happens in oxphp_flush (buffered-until-flush).
    // Output past RESPONSE_BUFFER_BYTES moves to a spool file, a stream's too
    // until its first flush, which sends the file ahead of the stream. Output
    // of a stream under way leaves at the next flush, and an async task's
    // output has no client, so neither is spooled.
    let data = std::slice::from_raw_parts(str as *const u8, str_length);
    let config = response_spool::config();

    RESPONSE.with(|r| {
        let resp = &mut *r.borrow_mut();
        resp.spooled.append(&mut resp.output, data, config, || {
            !(is_async_worker() || bindings::oxphp_bridge_is_streaming() && was_early_sent())
        });
    });

    str_length
}

unsafe extern "C" fn oxphp_flush(
    _server_context: *mut c_void,
    wait_here: c_int,
    room_fd: *mut c_int,
) -> c_int {
    check_client_disconnected();

    // Streaming mode: send headers on first flush, then send buffered output as chunk.
    if bindings::oxphp_bridge_is_streaming() {
        if !bindings::oxphp_bridge_get_headers_sent() {
            send_streaming_headers();
            bindings::oxphp_bridge_set_headers_sent(true);
        }
        // The flush oxphp_finish_request() makes ends the stream.
        if try_early_send() {
            return 0;
        }
        let mut fd = -1;
        let kept = flush_stream_chunk(wait_here != 0, &mut fd);
        if !room_fd.is_null() {
            *room_fd = fd;
        }
        return kept as c_int;
    }

    // When oxphp_finish_request() sets the finished flag and calls sapi_flush(),
    // this triggers the early response send.
    try_early_send();
    0
}

// ─── Header Handling ────────────────────────────────────────

// Return-value bit flags for sapi_module.header_handler (php-src/main/SAPI.h).
// SAPI_HEADER_ADD tells PHP to append the header into SG(sapi_headers).headers
// so builtins like headers_list() / apache_response_headers() can see it.
const SAPI_HEADER_ADD_TO_LIST: c_int = 1 << 0;

unsafe extern "C" fn oxphp_header_handler(
    sapi_header: *mut sapi_header_struct,
    op: sapi_header_op_enum,
    _sapi_headers: *mut sapi_headers_struct,
) -> c_int {
    RESPONSE.with(|r| {
        match op {
            sapi_header_op_enum::SAPI_HEADER_DELETE_ALL => {
                r.borrow_mut().headers.clear();
                return 0;
            }
            sapi_header_op_enum::SAPI_HEADER_SET_STATUS => {
                let code = sapi_header as usize as u16;
                if (100..600).contains(&code) {
                    r.borrow_mut().status_code = code;
                }
                return 0;
            }
            _ => {}
        }

        if sapi_header.is_null() {
            return 0;
        }

        let header_ptr = (*sapi_header).header;
        let header_len = (*sapi_header).header_len;

        if header_ptr.is_null() || header_len == 0 {
            return 0;
        }

        let header_bytes = std::slice::from_raw_parts(header_ptr as *const u8, header_len);
        let header_str = String::from_utf8_lossy(header_bytes);

        match op {
            sapi_header_op_enum::SAPI_HEADER_DELETE => {
                let name = header_str.trim().as_bytes();
                r.borrow_mut()
                    .headers
                    .retain(|n, _| !n.eq_ignore_ascii_case(name));
                0
            }
            sapi_header_op_enum::SAPI_HEADER_REPLACE | sapi_header_op_enum::SAPI_HEADER_ADD => {
                // PHP pre-removes prior occurrences for REPLACE in sapi_header_op() before
                // dispatching here, so both arms only decide append-or-not.
                let Some(colon_pos) = header_str.find(':') else {
                    // Malformed header (no colon): skip both our list and PHP's sapi_headers
                    // so headers_list() stays consistent with what goes on the wire.
                    return 0;
                };
                let name = header_str[..colon_pos].trim();
                let value = header_str[colon_pos + 1..].trim();

                // Auto-detect SSE: enable streaming when PHP sets Content-Type: text/event-stream
                if name.eq_ignore_ascii_case("content-type") && value.contains("text/event-stream")
                {
                    bindings::oxphp_bridge_set_stream_mode(true);
                }

                let mut resp = r.borrow_mut();
                if op == sapi_header_op_enum::SAPI_HEADER_REPLACE {
                    resp.headers
                        .retain(|n, _| !n.eq_ignore_ascii_case(name.as_bytes()));
                }
                resp.headers.push(name.as_bytes(), value.as_bytes());
                SAPI_HEADER_ADD_TO_LIST
            }
            #[cfg(any(php_v8_5, php_v8_6))]
            sapi_header_op_enum::SAPI_HEADER_DELETE_PREFIX => {
                // Cold path: only invoked by an explicit two-arg
                // `header_remove($name, $prefix)` from PHP 8.5.6+.
                crate::php::header_match::delete_headers_with_prefix(
                    &mut r.borrow_mut().headers,
                    header_bytes,
                );
                0
            }
            _ => 0,
        }
    })
}

unsafe extern "C" fn oxphp_send_headers(_sapi_headers: *mut sapi_headers_struct) -> c_int {
    // NOTE: Do NOT read http_response_code from _sapi_headers here.
    // In PHP ZTS, the sapi_headers pointer passed to this callback may reference
    // stale TSRM memory, causing status codes from previous requests to leak.
    // Instead, we read the response code from the C bridge (which has correct TSRM
    // context) after script execution — see collect_response_code().
    1 // SAPI_HEADER_SENT_SUCCESSFULLY
}

// ─── Logging ────────────────────────────────────────────────

/// The fatal this server raises to unwind a request whose client hung up.
///
/// Raised as `Request cancelled (<reason>)` by the interrupt handler this
/// server installs on the engine, so the wording is ours, and this is the
/// whole of it for the one reason that matters here. A client leaving does not
/// raise it by itself — what that does to a request is decided at the
/// request's next write, and a request ended there goes with no message — so
/// for this reason it is reached once the drain deadline has passed with the
/// client's departure already recorded on the request.
const CLIENT_ABORT_FATAL: &str = "Request cancelled (client_abort)";

/// Whether `msg` is that fatal, on a request that really was aborted.
///
/// A client hanging up is not a failure of the application's, and a request
/// interrupted that way said it was on both of the routes a fatal can take
/// out of the engine: this server's own error callback, and — where
/// `error_reporting` includes `E_ERROR`, `log_errors` is on and `error_log` is
/// unset or names a file that cannot be opened — the engine's error log, which
/// then arrives through the SAPI's log hook (`error_log=syslog` goes to syslog
/// and never reaches it). Both drop to
/// DEBUG, and nothing else about the fatal changes: the status handling, the
/// async fatal capture, the entry in this request's collected errors and the
/// delegation to Zend's own callback all still run.
///
/// The cancel cell is read as well as the text because the text alone can be
/// forged: `trigger_error()` reaches the same callback, and a script must not
/// be able to hide its own fatals by naming them after ours. Nothing a
/// handler can write reaches that cell: it is set by a cancellation actually
/// delivered to the request and by nothing else.
///
/// Sound outside a request as well as inside one, which matters because both
/// callers are reachable at startup, between requests and after teardown: the
/// bridge answers `None` for a null cell rather than dereferencing it, and
/// both teardowns null the pointer before the `Arc` behind it can go — worker
/// mode in `worker_request_teardown`, traditional mode in
/// `RequestDataGuard::drop`, which runs while the worker loop still holds the
/// request. So the quietening simply never applies out there.
unsafe fn is_client_abort_fatal(msg: &str) -> bool {
    msg.contains(CLIENT_ABORT_FATAL)
        && bindings::oxphp_bridge_get_cancel_reason()
            == crate::bridge::cancel::CancelReason::ClientAbort as u8
}

unsafe extern "C" fn oxphp_log_message(message: *const c_char, syslog_type: c_int) {
    if message.is_null() {
        return;
    }
    let msg = std::ffi::CStr::from_ptr(message);

    // syslog_type == 1 (LOG_ALERT) indicates fatal errors.
    // Set HTTP 500 as an additional safety net — the error callback should have
    // already done this, but log_message doesn't trigger zend_bailout so it's
    // guaranteed to execute fully.
    if syslog_type == 1 {
        set_fatal_error_status_if_default();
    }

    let text = msg.to_string_lossy();
    if is_client_abort_fatal(&text) {
        tracing::debug!(php_message = %text, "PHP log");
    } else {
        tracing::warn!(php_message = %text, "PHP log");
    }

    // Until the error callback is ours PHP is starting, and what it logs is an
    // error of its own written as a line, such as an extension it cannot load:
    // exported, it would pass for an error_log() message.
    if syslog_type != crate::php::php_log::OXPHP_LOG_SERVER
        && ORIGINAL_ERROR_CB.get().is_some()
        && !crate::php::php_log::EchoMark::take_if_echo(syslog_type, msg.to_bytes())
    {
        export_php_log(PhpLogSource::ErrorLog, &text, None, None, None, None);
    }
}

/// The worker request on this thread has been answered: what PHP logs from
/// now until the next request starts carries no trace.
pub(crate) fn mark_request_answered() {
    let _ = REQUEST_DATA.try_with(|data| {
        if let Ok(mut data) = data.try_borrow_mut() {
            data.answered = true;
        }
    });
}

/// Hand a record PHP logged to the plugins that take them, with the trace
/// context of the request running now. Builds nothing when no plugin does.
fn export_php_log(
    source: PhpLogSource,
    message: &str,
    file: Option<&str>,
    line: Option<u32>,
    exception_type: Option<&str>,
    stacktrace: Option<&str>,
) {
    let handlers = crate::plugin::php_thread::installed();
    if !handlers.takes_php_logs() {
        return;
    }
    handlers.php_logged(&PhpLogEntry {
        source,
        message,
        file,
        line,
        exception_type,
        stacktrace,
        time: std::time::SystemTime::now(),
        trace: current_log_trace(),
    });
}

/// The trace context of the request running on this thread: its trace, and
/// with APM on, the span `oxphp_apm_span_id()` answers (but without draining
/// the profiler's buffer: an error can be raised anywhere), else the request's own span. On a thread with no
/// request, that of the async task running there.
fn current_log_trace() -> Option<PhpLogTrace> {
    // Off, the context holds only the profiler's spans, which are not exported.
    #[cfg(feature = "plugin-apm")]
    let apm_on = crate::plugins::ox_apm::enabled();
    #[cfg(not(feature = "plugin-apm"))]
    let apm_on = false;
    let request = REQUEST_DATA
        .try_with(|data| {
            let data = data.try_borrow().ok()?;
            if !data.active || data.answered {
                return None;
            }
            let trace = |span_id: &str| {
                crate::php::php_log::trace_from_hex(
                    &data.trace_id_str,
                    span_id,
                    &data.traceparent_str,
                )
            };
            let apm = apm_on
                .then(|| {
                    crate::profiling::PROFILING_CONTEXT
                        .try_with(|context| {
                            let context = context.try_borrow().ok()?;
                            context.current().map(|span| trace(&span.span_id))
                        })
                        .ok()
                        .flatten()
                })
                .flatten();
            Some(apm.unwrap_or_else(|| trace(&data.span_id_str)))
        })
        .ok()
        .flatten();
    match request {
        Some(trace) => trace,
        None => crate::php::php_log::task_trace(),
    }
}

/// The most of a fatal error's backtrace read for a log record; the exporter
/// cuts it shorter.
const FATAL_BACKTRACE_READ: usize = 16 * 1024;

/// The backtrace PHP 8.5+ keeps of the fatal error being reported, `None` on
/// PHP 8.4 and when there is none.
///
/// # Safety
/// Called from the error callback, on the thread of the error.
unsafe fn fatal_backtrace() -> Option<String> {
    let mut buf = vec![0u8; FATAL_BACKTRACE_READ];
    let len = bindings::oxphp_bridge_fatal_backtrace(buf.as_mut_ptr().cast(), buf.len());
    if len == 0 {
        return None;
    }
    buf.truncate(len.min(FATAL_BACKTRACE_READ));
    Some(String::from_utf8_lossy(&buf).into_owned())
}

// ─── Structured Error Logging via zend_error_cb ─────────────

/// Stores the original zend_error_cb so we can delegate after logging.
static ORIGINAL_ERROR_CB: OnceLock<ZendErrorCbT> = OnceLock::new();

/// Install our structured error callback, saving the original.
/// Must be called AFTER php_module_startup() (which sets the default zend_error_cb).
///
/// # Safety
/// Must only be called once, from the main thread, after PHP module startup.
pub unsafe fn install_error_cb() {
    let original = crate::php::bindings::zend_error_cb;
    if ORIGINAL_ERROR_CB.set(original).is_err() {
        return;
    }
    crate::php::bindings::zend_error_cb = oxphp_error_cb;
    // Snapshot each thrown exception's class structurally so the traditional
    // path's "Uncaught …" fatal can report the true `exception.type` without
    // parsing it out of the (partly user-controlled) fatal text.
    crate::php::bindings::oxphp_bridge_install_throw_hook();
    // An exception that leaves the script fails its request even when a handler
    // set with set_exception_handler() then takes it, and so raises no error.
    crate::php::bindings::oxphp_bridge_set_request_failed_callback(Some(
        mark_request_failed_callback,
    ));
    crate::php::bindings::oxphp_bridge_set_fatal_converted_callback(Some(fatal_converted_callback));
    crate::php::bindings::oxphp_bridge_set_serve_loop_entered_callback(Some(
        serve_loop_entered_callback,
    ));
}

/// FFI callback: the worker script on this thread has entered its serve loop.
unsafe extern "C" fn serve_loop_entered_callback() {
    crate::php::worker_registry::note_serve_loop_entered();
}

/// FFI callback: an exception left the script running on this thread once its
/// status could no longer change.
unsafe extern "C" fn mark_request_failed_callback() {
    RESPONSE.with(|r| r.borrow_mut().failed = true);
}

/// What a fatal's stamp replaced, for [`fatal_converted_callback`] to give back.
#[derive(Clone, Copy)]
struct FatalStamp {
    status_code: u16,
    failed: bool,
    /// The fatal was `max_execution_time` running out and recorded the
    /// request's timeout in its cancel cell.
    recorded_timeout: bool,
}

thread_local! {
    /// What the fatal this thread reported last stamped over. `None` once
    /// given back, and while `oxphp_error_cb` is out of the chain (Xdebug's
    /// `develop` and `debug` modes take it out), so a conversion it did not
    /// stamp restores nothing.
    static BEFORE_FATAL_STAMP: std::cell::Cell<Option<FatalStamp>> = const { std::cell::Cell::new(None) };
}

/// Stamp the fatal-error status, keeping what it replaces for
/// [`fatal_converted_callback`]. Only from the error callback, ahead of the
/// callbacks below it: one of them can turn the fatal into an exception.
fn stamp_fatal_status(recorded_timeout: bool) {
    BEFORE_FATAL_STAMP.with(|before| {
        before.set(Some(RESPONSE.with(|r| {
            let r = r.borrow();
            FatalStamp {
                status_code: r.status_code,
                failed: r.failed,
                recorded_timeout,
            }
        })))
    });
    set_fatal_error_status_if_default();
}

/// FFI callback: the fatal reported last on this thread became an exception
/// below `oxphp_error_cb`, which the application can catch. A timeout that
/// fatal recorded is taken back, since the request goes on, and the response
/// gets back what the stamp replaced. A cancellation recorded before the fatal
/// stands, and so does the status the stamp mapped it to.
unsafe extern "C" fn fatal_converted_callback() {
    let Some(before) = BEFORE_FATAL_STAMP.with(std::cell::Cell::take) else {
        return;
    };
    // SAFETY: on the thread whose fatal this was; the cancel cell is the one
    // the bridge holds for its request, which the request keeps alive while
    // its code runs, and a null cell reads as no reason.
    let cancelled = unsafe {
        if before.recorded_timeout {
            let _ = bindings::oxphp_bridge_clear_cancel_reason(2 /* Timeout */);
        }
        bindings::oxphp_bridge_get_cancel_reason() != 0
    };
    if cancelled {
        return;
    }
    RESPONSE.with(|r| {
        let mut r = r.borrow_mut();
        r.status_code = before.status_code;
        r.failed = before.failed;
    });
}

/// Map PHP error type constant to (tracing level, human-readable name).
/// PHP uses bitmask values; uncaught exceptions may have high bits set (e.g. 0x1000001).
fn error_type_str(error_type: c_int) -> (&'static str, &'static str) {
    // Match the low 15 bits — PHP's standard E_* constants live in 1..16384
    let level = match error_type & 0x7FFF {
        1 | 4 | 16 | 64 | 256 | 4096 => "error",
        8 | 1024 | 2048 | 8192 | 16384 => "info",
        _ => "warn",
    };
    (level, crate::plugin::php_error_type_name(error_type))
}

unsafe extern "C" fn oxphp_error_cb(
    type_: c_int,
    error_filename: *const zend_string,
    error_lineno: c_uint,
    message: *const zend_string,
) {
    // Extract strings from zend_string pointers
    let file = if error_filename.is_null() {
        std::borrow::Cow::Borrowed("unknown")
    } else {
        (*error_filename).to_str_lossy()
    };

    let msg = if message.is_null() {
        std::borrow::Cow::Borrowed("(no message)")
    } else {
        (*message).to_str_lossy()
    };

    let (level, type_name) = error_type_str(type_);

    // For fatal error types, set HTTP 500 BEFORE delegating to the original callback.
    // The original callback may trigger zend_bailout (longjmp) which would skip any
    // code placed after the delegation.
    if level == "error" {
        // Zend's `zend_fcall_interrupt` checks `EG(timed_out)` BEFORE
        // dispatching to `zend_interrupt_function`, so an expiry of
        // `max_execution_time` reaches us as a plain `zend_error_noreturn`
        // with the canonical "Maximum execution time of N second(s) exceeded"
        // message — our oxphp_zend_interrupt_handler never sees it. Pattern-
        // match the message here so the cancel-reason mapping in
        // `set_fatal_error_status_if_default` can still surface 504 for the
        // PHP-native timeout path. The message format is stable across
        // PHP 8.4 / 8.5 (Zend/zend_execute_API.c::zend_timeout).
        let recorded_timeout = msg.starts_with("Maximum execution time of")
            && bindings::oxphp_bridge_set_cancel_reason(2 /* Timeout */);
        stamp_fatal_status(recorded_timeout);

        // On async worker threads, capture the error message for exception propagation.
        // When an uncaught exception triggers zend_exception_error → zend_bailout,
        // EG(exception) is cleared before bailout. The task scheduler's
        // fatal-capture path (task_capture_fatal in oxphp_fiber.c) reads this
        // captured message to extract the original exception class and message.
        if is_async_worker() && !message.is_null() {
            let raw = (*message).as_bytes();
            crate::bridge::ffi::oxphp_bridge_capture_fatal(
                raw.as_ptr() as *const std::os::raw::c_char,
                raw.len(),
            );
        }
    }

    match level {
        // See `is_client_abort_fatal`: our own unwind for a client that hung
        // up, which is not the application erroring.
        "error" if is_client_abort_fatal(&msg) => {
            tracing::debug!(
                php_error_type = type_name,
                php_file = %file,
                php_line = error_lineno,
                "PHP: {msg}"
            );
        }
        "error" => {
            tracing::error!(
                php_error_type = type_name,
                php_file = %file,
                php_line = error_lineno,
                "PHP: {msg}"
            );
        }
        "warn" => {
            tracing::warn!(
                php_error_type = type_name,
                php_file = %file,
                php_line = error_lineno,
                "PHP: {msg}"
            );
        }
        _ => {
            tracing::info!(
                php_error_type = type_name,
                php_file = %file,
                php_line = error_lineno,
                "PHP: {msg}"
            );
        }
    }

    // For an uncaught-exception fatal the engine reports, read the class the throw
    // hook snapshotted structurally, or the extension noted for this report — the
    // engine already nulled EG(exception) before this callback ran, so the class
    // can't be read live. This becomes the authoritative `exception.type`
    // downstream, overriding whatever the message text would parse to (so a forged
    // "\n\nNext …" segment cannot poison it).
    //
    // Gate on the exact type `E_ERROR`, not merely "error"-level + prefix: only
    // the engine's own `zend_exception_error(…, E_ERROR)` emits an uncaught-
    // exception fatal, and it is always preceded by this request's escaping throw.
    // `trigger_error()` can only raise E_USER_ERROR/WARNING/…, never E_ERROR — so
    // a forged `trigger_error('Uncaught FakeClass: …', E_USER_ERROR)` (which has no
    // corresponding throw) can no longer borrow the class of an earlier *caught*
    // throw. Consume the snapshot after copying so no later request can read it.
    let exception_class = if type_name == "E_ERROR" && msg.starts_with("Uncaught ") {
        let mut len = 0usize;
        let ptr = bindings::oxphp_bridge_peek_thrown_class(&mut len);
        let class = if !ptr.is_null() && len > 0 {
            let bytes = std::slice::from_raw_parts(ptr as *const u8, len);
            Some(String::from_utf8_lossy(bytes).into_owned())
        } else {
            None
        };
        bindings::oxphp_bridge_clear_thrown_class();
        class
    } else {
        None
    };

    // Before PHP's own callback, which overwrites the state this reads. An error
    // PHP will not log is not exported either; nor is the server's own unwind
    // for a client that hung up, as with the log level above.
    let reported = crate::plugin::php_thread::installed().takes_php_logs()
        && bindings::oxphp_bridge_php_logs_error(type_, error_filename, error_lineno, message) != 0;
    if reported && !(level == "error" && is_client_abort_fatal(&msg)) {
        let stacktrace = if level == "error" {
            fatal_backtrace()
        } else {
            None
        };
        export_php_log(
            PhpLogSource::EngineError { error_type: type_ },
            &msg,
            (!error_filename.is_null()).then_some(&*file),
            Some(error_lineno),
            exception_class.as_deref(),
            stacktrace.as_deref(),
        );
    }

    // Capture error into REQUEST_ERRORS for inclusion in ScriptResponse.
    REQUEST_ERRORS.with(|errors| {
        errors.borrow_mut().push(crate::types::PhpScriptError {
            level,
            error_type: type_name,
            message: msg.to_string(),
            file: file.to_string(),
            line: error_lineno,
            stacktrace: None, // Stack trace capture will be added later
            exception_class,
        });
    });

    // Delegate to original callback for PHP's standard error handling
    // (display_errors output, user error handlers, fatal abort, etc.)
    if let Some(&original) = ORIGINAL_ERROR_CB.get() {
        // The line PHP logs for this error is the record already exported.
        // Armed only when PHP writes one: a fatal error does not come back,
        // and a mark no line takes would stay up through the request's
        // shutdown functions.
        if reported && bindings::oxphp_bridge_log_errors() != 0 {
            crate::php::php_log::EchoMark::arm();
        }
        original(type_, error_filename, error_lineno, message);
        crate::php::php_log::EchoMark::clear();
    }
}

// ─── Request Time (for OPcache) ─────────────────────────────

unsafe extern "C" fn oxphp_get_request_time(request_time: *mut f64) -> zend_result {
    if !request_time.is_null() {
        *request_time = bindings::oxphp_bridge_get_request_time();
    }
    0 // SUCCESS
}

// ─── Buffer Access ──────────────────────────────────────────

/// Take output, headers, and status code in a single TLS lookup + borrow.
/// Read the HTTP response code from PHP's SG(sapi_headers).http_response_code
/// via the C bridge (which has a correct TSRM context).
/// Must be called after script execution, before php_request_shutdown()
/// destroys the request state.
pub fn collect_response_code() {
    let code = unsafe { bindings::oxphp_bridge_get_response_code() };
    let cancel_reason = unsafe { bindings::oxphp_bridge_get_cancel_reason() };
    if let Some(status) = resolve_collected_status(code, cancel_reason) {
        RESPONSE.with(|r| r.borrow_mut().status_code = status);
    }
}

/// Decide whether PHP's `SG(sapi_headers).http_response_code` should overwrite
/// the status already on RESPONSE. `Some(status)` overwrites; `None` leaves it.
///
/// `sg_code` is PHP's authoritative status — whatever the script set via
/// `http_response_code()` or `header()`. An explicit non-200 is adopted even over
/// a fatal fallback (e.g. a 500 that `oxphp_error_cb` stamped onto RESPONSE
/// mid-request), mirroring PHP's own fatal handler, which substitutes 500 only
/// when the code is still 200 (`main/main.c`).
///
/// But a server-side cancellation wins over `sg_code`. When `cancel_reason != 0`,
/// `set_fatal_error_status_if_default` has already mapped the cause onto RESPONSE
/// (504 timeout, 503 shutdown, 499 client-abort). By that point `SG` cannot be
/// trusted: on the PHP-native `max_execution_time` path the fatal aborts with `SG`
/// still 200, so PHP's own handler substitutes a generic 500 into `SG`
/// (`main/main.c` — the `== 200` guard holds) — adopting it here would mask the
/// timeout as a crash; and a stale explicit non-200 the script set before the
/// cancel (e.g. a 206 that never completed) is equally a lie once the server cut
/// the request off. So a cancel reason makes RESPONSE authoritative and `SG` is
/// ignored. Only an un-cancelled request lets `SG` speak.
fn resolve_collected_status(sg_code: std::os::raw::c_int, cancel_reason: u8) -> Option<u16> {
    if cancel_reason != 0 {
        return None;
    }
    (sg_code > 0 && sg_code != 200).then_some(sg_code as u16)
}

/// The output, headers and status, and the route the script set. Output that
/// outgrew memory comes as the spool file that holds all of it, with the
/// in-memory output left empty.
pub type TakenResponse = (Bytes, HeaderMap, u16, Option<Box<Spool>>, Option<Box<str>>);

/// Take the response — or the answer that replaces it: a 503 for output that
/// could not be spooled, a 500 for more header names than a response may
/// carry. Headers are parsed here, on the worker thread, so the Tokio runtime
/// does not pay for it.
pub fn take_response() -> TakenResponse {
    let config = response_spool::config();
    RESPONSE.with(|r| {
        let resp = &mut *r.borrow_mut();
        // The route describes the request, so an answer that replaces the
        // script's output keeps it.
        let route = resp.route.take();
        let spool = resp.spooled.take(&mut resp.output, config);
        let output = take_output(&mut resp.output);
        let headers = parse_raw_headers(&resp.headers);
        resp.headers.clear();
        let status = resp.status_code;
        resp.status_code = 200;
        if resp.spooled.is_refused() {
            let (body, headers, status) = response_spool::refusal();
            return (body, headers, status, None, route);
        }
        let Some(headers) = headers else {
            tracing::error!(
                max_names = crate::types::MAX_SCRIPT_HEADER_NAMES,
                "Response replaced with 500: the script set more distinct header names than a \
                 response may carry"
            );
            // What the script writes from here on, a stream it went on to,
            // has no place after this answer.
            resp.spooled = Spooled::Replaced;
            return (
                Bytes::from_static(b"500 Internal Server Error"),
                HeaderMap::from_iter([(
                    header::CONTENT_TYPE,
                    HeaderValue::from_static("text/plain; charset=utf-8"),
                )]),
                500,
                None,
                route,
            );
        };
        (output, headers, status, spool, route)
    })
}

/// Drop any output a background async task left in this worker thread's
/// RESPONSE buffer, releasing a large backing allocation. Returns the byte
/// count cleared. Safe only when no task is mid-write — the async driver calls
/// it when the worker is idle. A fire-and-forget task has no client, so any
/// bytes here are leaked output.
pub fn clear_response_output() -> usize {
    RESPONSE.with(|r| {
        let out = &mut r.borrow_mut().output;
        let n = out.len();
        out.clear();
        if out.capacity() > 65536 {
            out.shrink_to_fit();
        }
        n
    })
}

pub fn clear_buffers() {
    RESPONSE.with(|r| {
        let mut resp = r.borrow_mut();
        resp.output.clear();
        resp.headers.reset();
        resp.status_code = 200;
        resp.spooled = Spooled::InMemory;
        resp.failed = false;
        resp.route = None;
    });
    // Drop any unconsumed early sender from a previous request.
    EARLY_TX.with(|slot| {
        slot.borrow_mut().take();
    });
    // Drop streaming sender from previous request (receiver was consumed by ScriptResponse).
    STREAM_TX.with(|slot| {
        slot.borrow_mut().take();
    });
    // A tree sender still here belongs to a request that ended without
    // finalizing its profile; dropped, its response's tree resolves to `None`.
    LATE_TREE_TX.with(|slot| {
        slot.borrow_mut().take();
    });
    // Clear captured PHP errors from previous request. A streaming request's
    // errors accumulated here after the header-time snapshot are dropped, not
    // delivered — a documented streaming boundary (see `ScriptResponse::errors`).
    REQUEST_ERRORS.with(|errors| errors.borrow_mut().clear());
}

/// Set the route of the request running on this thread; `None` takes it back.
pub fn set_route(route: Option<Box<str>>) {
    RESPONSE.with(|r| r.borrow_mut().route = route);
}

/// Record that the request failed, and stamp the fatal-error status onto
/// `RESPONSE` unless it already holds a non-200 one.
///
/// A recorded cancel reason picks the status; a client abort's 499 is only
/// logged, since the connection is gone. A status the script set, with
/// `http_response_code()`, a `Location:` header or an `HTTP/` status line,
/// lives in `SG(sapi_headers)` and reaches `RESPONSE` only through
/// `collect_response_code`, so until then the guard sees only statuses the
/// server set itself.
pub fn set_fatal_error_status_if_default() {
    RESPONSE.with(|r| {
        let mut resp = r.borrow_mut();
        resp.failed = true;
        if resp.status_code != 200 {
            return;
        }
        let reason = unsafe { bindings::oxphp_bridge_get_cancel_reason() };
        resp.status_code = match reason {
            1 => 499, // CancelReason::ClientAbort
            2 => 504, // CancelReason::Timeout
            3 => 503, // CancelReason::Shutdown
            // 0 None, 4 Stuck, 5 UserCancel — generic server error.
            _ => 500,
        };
    });
}

// ─── Native Plugin Function Bridge ──────────────────────────

use std::collections::HashMap;

/// Global registry of native plugin PHP function handlers, keyed by function name.
/// O(1) lookup on every dispatch instead of O(n) linear scan.
/// Set once from main.rs after plugin_manager.init_all().
static NATIVE_DISPATCH_MAP: OnceLock<HashMap<String, Box<dyn PluginNativeFunction>>> =
    OnceLock::new();

/// Builder-API function handlers (registered via ctx.function().handler()).
/// Separate from NATIVE_DISPATCH_MAP because builder functions are registered
/// after legacy functions, and OnceLock can only be set once.
static BUILDER_FN_DISPATCH_MAP: OnceLock<HashMap<String, Box<dyn PluginNativeFunction>>> =
    OnceLock::new();

/// Register native plugin functions on the bridge and store handlers for dispatch.
/// Called from main.rs after plugin_manager.init_all().
pub fn register_native_plugin_functions(fns: Vec<PluginNativeFunctionDef>) {
    for f in &fns {
        let name = match CString::new(f.name.as_str()) {
            Ok(n) => n,
            Err(_) => {
                tracing::warn!(name = f.name, "Skipping plugin fn with NUL in name");
                continue;
            }
        };
        let required = f.params.iter().filter(|p| p.required).count() as c_int;
        let total = f.params.len() as c_int;
        unsafe {
            bindings::oxphp_bridge_register_plugin_fn(name.as_ptr(), required, total);
        }
    }
    unsafe {
        bindings::oxphp_bridge_set_native_dispatch(Some(native_dispatch_callback));
    }
    let count = fns.len();
    let map: HashMap<String, Box<dyn PluginNativeFunction>> =
        fns.into_iter().map(|f| (f.name, f.handler)).collect();
    NATIVE_DISPATCH_MAP.set(map).ok();
    tracing::info!(count, "Native plugin PHP functions registered on bridge");
}

/// Native dispatch callback invoked from C extension via bridge.
/// Creates a NativeCall wrapper, finds the handler via HashMap, and invokes it.
///
/// # Safety
/// Called from C code. `name` must be a valid C string.
/// `args` and `retval` must be valid zval pointers for the duration of the call.
unsafe extern "C" fn native_dispatch_callback(
    name: *const c_char,
    args: *mut c_void,
    argc: u32,
    retval: *mut c_void,
) -> c_int {
    // Safety: function names are ASCII identifiers registered by our own code
    // during startup — UTF-8 validation is unnecessary overhead on the hot path.
    let name_str = std::str::from_utf8_unchecked(CStr::from_ptr(name).to_bytes());

    // Look up handler in legacy map first, then builder map
    let legacy_map = NATIVE_DISPATCH_MAP.get();
    let builder_map = BUILDER_FN_DISPATCH_MAP.get();

    let handler = legacy_map
        .and_then(|m| m.get(name_str))
        .or_else(|| builder_map.and_then(|m| m.get(name_str)));

    let handler = match handler {
        Some(h) => h,
        None => return -1,
    };

    // Catch panics — unwinding through extern "C" is an abort on Rust 2021.
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let mut call = crate::bridge::call::NativeCall::new(args, argc, retval, None, None);
        handler.handle(&mut call)
    }));

    // A PHP callable the handler ran was ended by a bailout, which the bridge
    // held back so the handler could return; the C stub raises it again as
    // soon as this returns. Nothing is thrown or logged: the request is over,
    // and throwing allocates — after an out-of-memory fatal that can be a
    // second fatal, and that one would cross these frames.
    if crate::bridge::ffi::oxphp_bridge_deferred_bailout_pending() != 0 {
        return -1;
    }

    match result {
        Ok(Ok(())) => 0,
        Ok(Err(e)) => {
            // Throw a PHP exception for PhpError::Exception, or a RuntimeException for others
            let (class, message, code) = match &e {
                crate::plugin::php::PhpError::Exception {
                    class,
                    message,
                    code,
                } => (class.as_str(), message.as_str(), *code),
                other => ("RuntimeException", &*other.to_string(), 0),
            };
            let cls_c = CString::new(class).unwrap_or_default();
            let msg_c = CString::new(message).unwrap_or_default();
            crate::bridge::ffi::oxphp_throw_exception(cls_c.as_ptr(), msg_c.as_ptr(), code);
            -1
        }
        Err(_) => {
            tracing::error!(func = name_str, "Plugin function panicked");
            let msg = CString::new("Internal error: plugin function panicked").unwrap();
            crate::bridge::ffi::oxphp_throw_exception(std::ptr::null(), msg.as_ptr(), 0);
            -1
        }
    }
}

// ─── PHP Definitions Registration ──────────────────────────

use crate::bridge::storage::{self, ClassMeta, CLASS_META};
use crate::plugin::builders::definitions::*;
use crate::plugin::types::{MagicMethod, PhpType, Visibility};

/// Method dispatch: class_index → method_name → handler.
static METHOD_DISPATCH_MAP: OnceLock<Vec<HashMap<String, Box<dyn PluginNativeFunction>>>> =
    OnceLock::new();

/// Dispatch callback for class method calls from C.
/// Routes to the correct Rust handler based on class_index + method_name.
///
/// # Safety
/// Called from C code.
unsafe extern "C" fn method_dispatch_callback(
    class_index: u32,
    method_name: *const c_char,
    args: *mut c_void,
    argc: u32,
    retval: *mut c_void,
    rust_data: *mut c_void,
    this_zval: *mut c_void,
) -> c_int {
    // Safety: method names are ASCII identifiers — UTF-8 validation is unnecessary overhead.
    let name_str = std::str::from_utf8_unchecked(CStr::from_ptr(method_name).to_bytes());

    let dispatch = match METHOD_DISPATCH_MAP.get() {
        Some(d) => d,
        None => return -1,
    };
    let class_methods = match dispatch.get(class_index as usize) {
        Some(m) => m,
        None => return -1,
    };
    let handler = match class_methods.get(name_str) {
        Some(h) => h,
        None => return -1,
    };

    let rust_data_opt = if rust_data.is_null() {
        None
    } else {
        Some(rust_data)
    };
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let mut call = crate::bridge::call::NativeCall::new_with_this(
            args,
            argc,
            retval,
            Some(class_index as u64),
            rust_data_opt,
            this_zval,
        );
        handler.handle(&mut call)
    }));

    // See native_dispatch_callback.
    if unsafe { crate::bridge::ffi::oxphp_bridge_deferred_bailout_pending() } != 0 {
        return -1;
    }

    match result {
        Ok(Ok(())) => 0,
        Ok(Err(e)) => {
            tracing::warn!(class_index, method = name_str, error = %e, "Plugin method error");
            // Mirror native-function dispatch: throw a PHP exception so the
            // caller's catch block sees it instead of the generic Error from
            // the C-side `if (rc != 0 && !EG(exception))` fallback.
            if unsafe { crate::bridge::ffi::oxphp_exception_pending() } == 0 {
                let (class, message, code) = match &e {
                    crate::plugin::php::PhpError::Exception {
                        class,
                        message,
                        code,
                    } => (class.as_str(), message.as_str(), *code),
                    other => ("RuntimeException", &*other.to_string(), 0),
                };
                let cls_c = CString::new(class).unwrap_or_default();
                let msg_c = CString::new(message).unwrap_or_default();
                unsafe {
                    crate::bridge::ffi::oxphp_throw_exception(cls_c.as_ptr(), msg_c.as_ptr(), code);
                }
            }
            -1
        }
        Err(_) => {
            tracing::error!(class_index, method = name_str, "Plugin method panicked");
            if unsafe { crate::bridge::ffi::oxphp_exception_pending() } == 0 {
                let msg = CString::new("Internal error: plugin method panicked").unwrap();
                unsafe {
                    crate::bridge::ffi::oxphp_throw_exception(std::ptr::null(), msg.as_ptr(), 0);
                }
            }
            -1
        }
    }
}

/// Register all PHP entity definitions from plugins on the C bridge.
/// Called from main.rs after plugin_manager.init_all(), before executor creation.
pub fn register_php_definitions(defs: PhpDefinitions) {
    let PhpDefinitions {
        classes,
        interfaces,
        enums,
        attributes,
        functions,
    } = defs;

    // 1. Register interfaces (classes may implement them)
    for iface in &interfaces {
        let fqn = CString::new(iface.fqn.as_str()).unwrap();
        let parent = iface.parent.as_deref().map(|s| CString::new(s).unwrap());
        let parent_ptr = parent
            .as_ref()
            .map(|c| c.as_ptr())
            .unwrap_or(std::ptr::null());
        unsafe {
            let handle =
                crate::bridge::ffi::oxphp_bridge_register_interface(fqn.as_ptr(), parent_ptr);
            for method in &iface.methods {
                let mname = CString::new(method.name.as_str()).unwrap();
                let (rt, rn) = php_type_to_bridge(&method.return_type);
                let pa = build_param_arrays(&method.params);
                crate::bridge::ffi::oxphp_bridge_interface_add_method(
                    handle,
                    mname.as_ptr(),
                    method_modifiers_to_zend(method.modifiers),
                    method.required_params() as c_int,
                    method.total_params() as c_int,
                    method.is_variadic as c_int,
                    rt,
                    rn,
                    pa.name_ptrs.as_ptr(),
                    pa.types.as_ptr(),
                    pa.optional.as_ptr(),
                    pa.default_ptrs.as_ptr(),
                );
            }
            for constant in &iface.constants {
                let cname = CString::new(constant.name.as_str()).unwrap();
                let cval = CString::new(constant.value.to_string()).unwrap();
                crate::bridge::ffi::oxphp_bridge_interface_add_constant(
                    handle,
                    cname.as_ptr(),
                    visibility_to_zend(constant.visibility),
                    cval.as_ptr(),
                );
            }
        }
    }

    // 2. Register attributes
    for attr in &attributes {
        let fqn = CString::new(attr.fqn.as_str()).unwrap();
        unsafe {
            let handle = crate::bridge::ffi::oxphp_bridge_register_attribute(
                fqn.as_ptr(),
                attr.targets,
                attr.repeatable as c_int,
            );
            for param in &attr.params {
                let pname = CString::new(param.name.as_str()).unwrap();
                let default = param
                    .default
                    .as_ref()
                    .map(|d| CString::new(d.to_string()).unwrap());
                let default_ptr = default
                    .as_ref()
                    .map(|c| c.as_ptr())
                    .unwrap_or(std::ptr::null());
                crate::bridge::ffi::oxphp_bridge_attribute_add_param(
                    handle,
                    pname.as_ptr(),
                    -1,
                    param.required as c_int,
                    default_ptr,
                );
            }
        }
    }

    // 3. Register enums
    for enum_def in &enums {
        let fqn = CString::new(enum_def.fqn.as_str()).unwrap();
        let backing = match &enum_def.backing_type {
            None => 0,
            Some(crate::plugin::types::PhpType::Int) => 4, // IS_LONG
            Some(crate::plugin::types::PhpType::String) => 6, // IS_STRING
            _ => 0,
        };
        unsafe {
            let handle = crate::bridge::ffi::oxphp_bridge_register_enum(fqn.as_ptr(), backing);
            for iface_fqn in &enum_def.interfaces {
                let ifqn = CString::new(iface_fqn.as_str()).unwrap();
                crate::bridge::ffi::oxphp_bridge_enum_implements(handle, ifqn.as_ptr());
            }
            for case in &enum_def.cases {
                let cname = CString::new(case.name.as_str()).unwrap();
                let cval = case
                    .value
                    .as_ref()
                    .map(|v| CString::new(v.to_string()).unwrap());
                let cval_ptr = cval
                    .as_ref()
                    .map(|c| c.as_ptr())
                    .unwrap_or(std::ptr::null());
                crate::bridge::ffi::oxphp_bridge_enum_add_case(handle, cname.as_ptr(), cval_ptr);
            }
            for method in &enum_def.methods {
                let mname = CString::new(method.name.as_str()).unwrap();
                let (rt, rn) = php_type_to_bridge(&method.return_type);
                let pa = build_param_arrays(&method.params);
                crate::bridge::ffi::oxphp_bridge_enum_add_method(
                    handle,
                    mname.as_ptr(),
                    method_modifiers_to_zend(method.modifiers),
                    method.required_params() as c_int,
                    method.total_params() as c_int,
                    method.is_variadic as c_int,
                    rt,
                    rn,
                    pa.name_ptrs.as_ptr(),
                    pa.types.as_ptr(),
                    pa.optional.as_ptr(),
                    pa.default_ptrs.as_ptr(),
                );
            }
        }
    }

    // 4. Register classes (topologically sorted)
    let class_order = topological_sort_classes(&classes)
        .expect("Circular class inheritance in plugin definitions");

    let mut method_dispatch: Vec<HashMap<String, Box<dyn PluginNativeFunction>>> = Vec::new();
    let mut class_metas: Vec<ClassMeta> = Vec::new();

    // Consume classes in topological order using Option-wrapped Vec.
    let mut classes_vec: Vec<Option<PhpClassDef>> = classes.into_iter().map(Some).collect();

    for &idx in &class_order {
        let class = classes_vec[idx].take().unwrap();
        let fqn = CString::new(class.fqn.as_str()).unwrap();
        let parent = class.parent.as_deref().map(|s| CString::new(s).unwrap());
        let parent_ptr = parent
            .as_ref()
            .map(|c| c.as_ptr())
            .unwrap_or(std::ptr::null());
        // Translate plugin-builder `Modifiers` bits into Zend `ce_flags`
        // bits. The C side ORs `flags` directly into `cls_ce->ce_flags`,
        // so the wire value must use Zend's encoding, not ours. Notably
        // Modifiers::FINAL is 0x02 which collides with ZEND_ACC_TRAIT —
        // forwarding the raw bits would mark every `.final_()` class as
        // a trait and break instantiation with "Cannot instantiate trait".
        let mods = class.modifiers;
        let mut flags: u32 = 0;
        // ZEND_ACC_FINAL = 1 << 5 (zend_compile.h).
        if mods.contains(crate::plugin::types::Modifiers::FINAL) {
            flags |= 1 << 5;
        }
        // ZEND_ACC_EXPLICIT_ABSTRACT_CLASS = 1 << 6.
        if mods.contains(crate::plugin::types::Modifiers::ABSTRACT) {
            flags |= 1 << 6;
        }
        // ZEND_ACC_READONLY_CLASS = 1 << 16 (PHP 8.2+).
        if mods.contains(crate::plugin::types::Modifiers::READONLY) {
            flags |= 1 << 16;
        }
        // STATIC is meaningless on a class; ignore.

        unsafe {
            let handle =
                crate::bridge::ffi::oxphp_bridge_register_class(fqn.as_ptr(), parent_ptr, flags);

            // Interfaces
            for iface_fqn in &class.interfaces {
                let ifqn = CString::new(iface_fqn.as_str()).unwrap();
                crate::bridge::ffi::oxphp_bridge_class_implements(handle, ifqn.as_ptr());
            }

            // Properties
            for prop in &class.properties {
                let pname = CString::new(prop.name.as_str()).unwrap();
                let default = prop
                    .default
                    .as_ref()
                    .map(|d| CString::new(d.to_string()).unwrap());
                let default_ptr = default
                    .as_ref()
                    .map(|c| c.as_ptr())
                    .unwrap_or(std::ptr::null());
                crate::bridge::ffi::oxphp_bridge_class_add_property(
                    handle,
                    pname.as_ptr(),
                    visibility_to_zend(prop.visibility),
                    prop.modifiers.bits() as u32,
                    -1, // type_info (complex types handled separately)
                    default_ptr,
                );
            }

            // Constants
            for constant in &class.constants {
                let cname = CString::new(constant.name.as_str()).unwrap();
                let cval = CString::new(constant.value.to_string()).unwrap();
                crate::bridge::ffi::oxphp_bridge_class_add_constant(
                    handle,
                    cname.as_ptr(),
                    visibility_to_zend(constant.visibility),
                    cval.as_ptr(),
                );
            }

            // Methods
            for method in &class.methods {
                let mname = CString::new(method.name.as_str()).unwrap();
                let (rt, rn) = php_type_to_bridge(&method.return_type);
                let pa = build_param_arrays(&method.params);
                crate::bridge::ffi::oxphp_bridge_class_add_method(
                    handle,
                    mname.as_ptr(),
                    visibility_to_zend(method.visibility),
                    method_modifiers_to_zend(method.modifiers),
                    method.required_params() as c_int,
                    method.total_params() as c_int,
                    method.is_variadic as c_int,
                    rt,
                    rn,
                    pa.name_ptrs.as_ptr(),
                    pa.types.as_ptr(),
                    pa.optional.as_ptr(),
                    pa.default_ptrs.as_ptr(),
                );
            }

            // Magic methods — register as real PHP methods on the class so
            // `zend_do_link_class` caches them into `ce->clone` / `ce->__get` /
            // etc. during class finalization. Without the add_method step,
            // `clone $obj` runs only the `clone_obj` handler and never calls
            // the user's `__clone` magic handler, which is why
            // `test_map_forbidden_clone` failed silently before this change.
            for i in 0..MagicMethod::COUNT {
                if class.magic_handlers[i].is_some() {
                    let magic =
                        MagicMethod::from_index(i).expect("MagicMethod::from_index out of range");
                    let (req, total) = magic.arity();
                    // Arity-> zend_function_entry gap: the C side installs
                    // every method with `num_args = 0` and a variadic
                    // arginfo, because the dispatch hop into Rust doesn't
                    // care about typed slots. PHP's magic-method validator
                    // (`zend_check_magic_method_implementation`) disagrees —
                    // it trips a MINIT-time fatal like "Method ::__get()
                    // must take exactly 1 argument". Until the C side
                    // gains per-method arg_info, skip non-zero-arity
                    // magics: such a handler is not installed on the
                    // class at all. `__clone` and other 0-arity magics
                    // go through the full add_method path so
                    // `zend_do_link_class` caches them into the class
                    // entry (required for `clone $obj` to invoke the
                    // user handler).
                    if (req, total) != (0, 0) {
                        continue;
                    }
                    let mname = CString::new(magic.php_name()).unwrap();
                    let (ret_tag, ret_nullable) = magic.return_tag();
                    crate::bridge::ffi::oxphp_bridge_class_add_method(
                        handle,
                        mname.as_ptr(),
                        visibility_to_zend(Visibility::Public),
                        0,
                        0,
                        0,
                        0,
                        ret_tag,
                        if ret_nullable { 1 } else { 0 },
                        std::ptr::null(),
                        std::ptr::null(),
                        std::ptr::null(),
                        std::ptr::null(),
                    );
                }
            }

            // Custom object storage
            if class.has_custom_storage {
                crate::bridge::ffi::oxphp_bridge_class_enable_custom_object(handle);
            }
        }

        // Build method dispatch map for this class.
        let mut methods_map: HashMap<String, Box<dyn PluginNativeFunction>> = HashMap::new();
        for method in class.methods {
            if let Some(handler) = method.handler {
                methods_map.insert(method.name, handler);
            }
        }
        // Magic handlers share the same dispatch table — keyed by their PHP
        // name (`__clone`, `__toString`, …) so a single
        // `oxphp_method_dispatch` callback covers both explicit methods and
        // magic methods registered via `.magic(...)`. `MagicHandler` is a
        // `Box<dyn Fn(...)>`, which does not unsize-coerce to
        // `Box<dyn PluginNativeFunction>`, so re-box through a closure that
        // forwards the call — the blanket `Fn -> PluginNativeFunction` impl
        // then kicks in.
        for (i, slot) in class.magic_handlers.into_iter().enumerate() {
            if let Some(handler) = slot {
                let magic =
                    MagicMethod::from_index(i).expect("MagicMethod::from_index out of range");
                // Mirror the add_method skip above: only 0-arity magics
                // are registered on the class right now, so only their
                // handlers need to live in the dispatch map.
                if magic.arity() != (0, 0) {
                    continue;
                }
                let wrapped: Box<dyn PluginNativeFunction> =
                    Box::new(move |call: &mut crate::bridge::call::NativeCall| handler(call));
                methods_map.insert(magic.php_name().to_string(), wrapped);
            }
        }
        method_dispatch.push(methods_map);

        // Build class meta for storage.
        if class.has_custom_storage {
            class_metas.push(ClassMeta {
                fqn: class.fqn,
                factory: class
                    .storage_factory
                    .unwrap_or_else(|| Box::new(std::ptr::null_mut)),
                drop_fn: class.storage_drop.unwrap_or_else(|| Box::new(|_| {})),
                clone_fn: class.storage_clone,
            });
        } else {
            // Even classes without storage need an entry to keep indices aligned.
            class_metas.push(ClassMeta {
                fqn: class.fqn,
                factory: Box::new(std::ptr::null_mut),
                drop_fn: Box::new(|_| {}),
                clone_fn: None,
            });
        }
    }

    // 5. Register functions (bridge + dispatch map)
    let fn_count = functions.len();
    let mut fn_dispatch: HashMap<String, Box<dyn PluginNativeFunction>> = HashMap::new();
    for func in functions {
        let fqn = CString::new(func.fqn.as_str()).unwrap();
        let (rt, rn) = php_type_to_bridge(&func.return_type);
        let pa = build_param_arrays(&func.params);
        unsafe {
            crate::bridge::ffi::oxphp_bridge_register_plugin_function(
                fqn.as_ptr(),
                func.required_params() as c_int,
                func.total_params() as c_int,
                func.is_variadic as c_int,
                rt,
                rn,
                pa.name_ptrs.as_ptr(),
                pa.types.as_ptr(),
                pa.optional.as_ptr(),
                pa.default_ptrs.as_ptr(),
            );
        }
        if let Some(handler) = func.handler {
            fn_dispatch.insert(func.fqn, handler);
        }
    }
    if !fn_dispatch.is_empty() {
        // Ensure native dispatch callback is set (may already be set by legacy path)
        unsafe {
            crate::bridge::ffi::oxphp_bridge_set_native_dispatch(Some(native_dispatch_callback));
        }
        BUILDER_FN_DISPATCH_MAP.set(fn_dispatch).ok();
    }

    // 6. Set dispatch callbacks
    unsafe {
        crate::bridge::ffi::oxphp_bridge_set_method_dispatch(Some(method_dispatch_callback));
        crate::bridge::ffi::oxphp_bridge_set_storage_callbacks(
            Some(storage::storage_create_callback),
            Some(storage::storage_drop_callback),
            Some(storage::storage_clone_callback),
        );
    }

    // 7. Populate static dispatch maps
    METHOD_DISPATCH_MAP.set(method_dispatch).ok();
    CLASS_META.set(class_metas).ok();

    let total = interfaces.len() + attributes.len() + enums.len() + class_order.len() + fn_count;
    tracing::info!(
        interfaces = interfaces.len(),
        attributes = attributes.len(),
        enums = enums.len(),
        classes = class_order.len(),
        functions = fn_count,
        total,
        "PHP definitions registered on bridge"
    );
}

fn visibility_to_zend(v: Visibility) -> u32 {
    match v {
        Visibility::Public => 0x01,    // ZEND_ACC_PUBLIC
        Visibility::Protected => 0x02, // ZEND_ACC_PROTECTED
        Visibility::Private => 0x04,   // ZEND_ACC_PRIVATE
    }
}

/// Translate plugin-builder `Modifiers` bits into Zend method `fn_flags`
/// bits. The C side ORs the result into `methods[m].flags`, which is then
/// poured into `zend_internal_function::fn_flags` by Zend — so the wire
/// value must use Zend's encoding, not ours. Symmetrically to the
/// class-level translation above: forwarding the raw `Modifiers::*` bits
/// would collide with the visibility low-nibble (ABSTRACT=0x01 = PUBLIC,
/// FINAL=0x02 = PROTECTED, STATIC=0x04 = PRIVATE), silently mis-marking
/// every `.static_()` method as private and breaking static dispatch.
fn method_modifiers_to_zend(mods: crate::plugin::types::Modifiers) -> u32 {
    use crate::plugin::types::Modifiers;
    let mut flags: u32 = 0;
    if mods.contains(Modifiers::STATIC) {
        flags |= 0x10; // ZEND_ACC_STATIC
    }
    if mods.contains(Modifiers::FINAL) {
        flags |= 0x20; // ZEND_ACC_FINAL
    }
    if mods.contains(Modifiers::ABSTRACT) {
        flags |= 0x40; // ZEND_ACC_ABSTRACT
    }
    flags
}

/// Map `Option<PhpType>` to bridge return type constants `(OXPHP_RT_*, is_nullable)`.
/// Returns `(0, 0)` for `None` (no return type declared).
fn php_type_to_bridge(t: &Option<PhpType>) -> (c_int, c_int) {
    match t {
        None => (0, 0),
        Some(inner) => {
            let (tag, nullable) = inner.to_bridge_tag();
            (tag as c_int, nullable as c_int)
        }
    }
}

/// Owning bundle of arrays passed to the bridge for parameter metadata.
///
/// `name_ptrs` and `default_ptrs` point into the strings `_names` and
/// `_defaults` own, so the whole bundle must stay alive until the bridge call
/// that reads them returns; the bridge copies the strings before it does.
/// Field order does not matter.
struct ParamArrays {
    _names: Vec<CString>,
    name_ptrs: Vec<*const c_char>,
    _defaults: Vec<Option<CString>>,
    default_ptrs: Vec<*const c_char>,
    types: Vec<c_int>,
    optional: Vec<c_int>,
}

fn build_param_arrays(params: &[PhpParamDef]) -> ParamArrays {
    let names: Vec<CString> = params
        .iter()
        .map(|p| CString::new(p.name.as_str()).expect("plugin param name contains NUL"))
        .collect();
    let name_ptrs: Vec<*const c_char> = names.iter().map(|c| c.as_ptr()).collect();
    let defaults: Vec<Option<CString>> = params
        .iter()
        .map(|p| {
            p.default.as_ref().map(|d| {
                CString::new(d.to_php_literal()).expect("plugin param default contains NUL")
            })
        })
        .collect();
    let default_ptrs: Vec<*const c_char> = defaults
        .iter()
        .map(|d| d.as_ref().map_or(std::ptr::null(), |c| c.as_ptr()))
        .collect();
    let types: Vec<c_int> = params
        .iter()
        .map(|p| p.php_type.to_bridge_tag().0 as c_int)
        .collect();
    let optional: Vec<c_int> = params.iter().map(|p| c_int::from(!p.required)).collect();
    ParamArrays {
        _names: names,
        name_ptrs,
        _defaults: defaults,
        default_ptrs,
        types,
        optional,
    }
}

// ─── Worker Mode Helpers ────────────────────────────────────

/// Store this worker's end of the request queue in thread-local for worker mode.
pub(crate) fn set_worker_rx(rx: handoff::Receiver<WorkerIncomingRequest>) {
    WORKER_RX.with(|slot| {
        *slot.borrow_mut() = Some(rx);
    });
}

/// Store the receiving end of this thread's `PhpThreadWaker`: a wake ends the
/// wait for the next request without one, and the serve loop raises the
/// plugins' `thread_idle` event before it waits again.
pub fn set_worker_wake_rx(rx: crossbeam_channel::Receiver<()>) {
    WORKER_WAKE_RX.with(|slot| {
        *slot.borrow_mut() = Some(rx);
    });
}

/// Hand this worker thread its retirement flag. Called only for a dynamic
/// pool: a static pool never retires anyone, so leaving the flag unset keeps
/// an idle worker asleep on `recv()` at zero CPU instead of waking to read a
/// flag that can never be set.
pub fn set_worker_shutdown(shutdown: Arc<AtomicBool>) {
    WORKER_SHUTDOWN.with(|slot| {
        *slot.borrow_mut() = Some(shutdown);
    });
}

fn worker_retiring() -> bool {
    WORKER_SHUTDOWN.with(|slot| {
        slot.borrow()
            .as_ref()
            .is_some_and(|f| f.load(Ordering::Relaxed))
    })
}

pub(crate) fn set_worker_last_active(last_active: Arc<LastActive>) {
    WORKER_LAST_ACTIVE.with(|slot| {
        *slot.borrow_mut() = Some(last_active);
    });
}

pub fn set_worker_stats(stats: Arc<WorkerStats>) {
    WORKER_STATS.with(|slot| {
        *slot.borrow_mut() = Some(stats);
    });
}

pub fn set_worker_metrics(wm: Arc<WorkerMetrics>) {
    WORKER_METRICS_TLS.with(|slot| {
        *slot.borrow_mut() = Some(wm);
    });
}

/// Hand this worker thread the server-wide metrics, so a request refused at
/// pickup is counted in the same series as every other admission refusal.
pub fn set_server_metrics(m: Arc<crate::metrics::Metrics>) {
    SERVER_METRICS.with(|slot| {
        *slot.borrow_mut() = Some(m);
    });
}

/// What a worker's wait for its next request ended with. Returned by value
/// and taken apart at once, as the `Option` it replaces was; boxing the
/// request would cost an allocation per request.
#[allow(clippy::large_enum_variant)]
enum WorkerWait {
    Request(WorkerIncomingRequest),
    /// The thread's `PhpThreadWaker` was woken, and no request came with it.
    Woken,
    /// The channel closed, or the scale manager retired this worker.
    Shutdown,
}

/// Take the next request off the channel, or report that this thread was
/// woken or should stop. A worker with a retirement flag (dynamic pool) waits
/// in `WORKER_RETIRE_POLL` slices so it can notice the flag; one without
/// (static pool) sleeps until a request comes, the channel closes or its
/// waker is woken.
///
/// This is the only place the flag is read, and the serve loop only gets here
/// once it has no request left to run. That cuts both ways, and the second half
/// is the one worth knowing: a retirement is taken at an idle moment, so
/// nothing the worker was serving is cut short — and a worker holding a request
/// that never ends (a stream, a read from a peer that stops answering) never
/// reaches this function, so it does not retire at all. Its thread stops only
/// when the channel closes, which is what the event-loop branch watches for.
/// The same holds for a wake: such a worker sees it only once it gets here.
fn worker_recv_blocking() -> WorkerWait {
    WORKER_RX.with(|slot| {
        let rx = slot.borrow();
        let Some(rx) = rx.as_ref() else {
            return WorkerWait::Shutdown;
        };
        WORKER_WAKE_RX.with(|wake_slot| {
            let wake_slot = wake_slot.borrow();
            let retire_poll = WORKER_SHUTDOWN.with(|s| s.borrow().is_some());
            let timeout = retire_poll.then_some(crate::executor::sapi::WORKER_RETIRE_POLL);
            loop {
                if retire_poll && worker_retiring() {
                    return WorkerWait::Shutdown;
                }
                // `PhpThreadWaker::wake` unparks this thread after it sends.
                match rx.wait(wake_slot.as_ref(), timeout) {
                    handoff::Waited::Item(req) => return WorkerWait::Request(req),
                    handoff::Waited::Woken => return WorkerWait::Woken,
                    handoff::Waited::Disconnected => return WorkerWait::Shutdown,
                    handoff::Waited::TimedOut => {}
                }
            }
        })
    })
}

/// Worker wait callback — called from C bridge when PHP calls oxphp_worker().
/// Blocks on the crossbeam channel until a new request arrives.
/// Populates SAPI TLS with the new request data.
/// Returns 0 on success (request ready), 1 when the thread's `PhpThreadWaker`
/// was woken with no request (the serve loop then calls
/// `worker_idle_callback`), 2 when it was woken and has scheduled the worker's
/// exit for an OPcache restart, -1 on shutdown (channel closed or this worker
/// retired by the scale manager).
///
/// # Safety
/// Called from C code via function pointer. Must only be called from a worker thread
/// with WORKER_RX set.
unsafe extern "C" fn worker_wait_callback() -> std::os::raw::c_int {
    crate::php::opcache_restart::thread_ready(crate::php::opcache_restart::ThreadKind::Worker);
    mark_worker_serving();
    loop {
        let retiring = retire_for_opcache_restart();
        if retiring != 0 {
            return retiring;
        }
        match worker_recv_blocking() {
            WorkerWait::Request(req) => match req.take_from_queue() {
                Pickup::Run => {
                    // Direct call — no PENDING_REQUEST round-trip on the blocking path
                    setup_request_tls(req);
                    return 0; // success
                }
                Pickup::Expired => continue_after_refusal(req),
                Pickup::Cancelled { expired } => answer_departed_client(req, expired),
                Pickup::Abandoned => {}
            },
            WorkerWait::Woken => {
                return retire_for_opcache_restart().max(1);
            }
            WorkerWait::Shutdown => return -1, // channel closed or retired = shutdown
        }
    }
}

/// Schedule this worker's exit when an OPcache restart needs its request
/// gone. Returns the wait's code for it: 2 when it scheduled the exit, 1 when
/// one was scheduled already, 0 when the worker stays. Called only with no
/// request in flight; the serve loop takes the exit at its wake branch, and
/// the pool replaces the worker. Not during the drain, for the reason the
/// serve loop retires no worker then: a drain that begins before the wake
/// branch takes back an exit scheduled here. Workers leave one at a time, so
/// that a restart does not empty the pool while the replacements boot: one
/// that is refused its turn serves on and is woken once the turn is free.
fn retire_for_opcache_restart() -> std::os::raw::c_int {
    let Some(why) = crate::php::opcache_restart::retire_reason() else {
        return 0;
    };
    // SAFETY: on a worker thread inside its serve loop, whose bridge context
    // these read and write.
    unsafe {
        if bindings::oxphp_bridge_is_draining() {
            return 0;
        }
        if bindings::oxphp_bridge_is_exit_scheduled() {
            return 1;
        }
        if !crate::php::opcache_restart::take_retire_turn(
            crate::php::opcache_restart::ThreadKind::Worker,
        ) {
            return 0;
        }
        tracing::info!(
            worker = bindings::oxphp_bridge_get_worker_id(),
            "Worker retiring: {why}"
        );
        bindings::oxphp_bridge_schedule_exit();
    }
    2
}

/// Worker idle callback — called from the C serve loop after
/// `worker_wait_callback` returned 1 or 2, with no request in flight: raises the
/// plugins' `thread_idle` event.
///
/// # Safety
/// Called from C code via function pointer, on a worker thread inside its
/// serve loop.
unsafe extern "C" fn worker_idle_callback() {
    crate::plugin::php_thread::installed().thread_idle();
}

/// Worker loop-end callback — called from the C serve loop once it has left
/// its loop: the supervisor and a dynamic pool stop counting the worker as
/// one that takes requests.
///
/// # Safety
/// Called from C code via function pointer, on a worker thread.
unsafe extern "C" fn worker_loop_end_callback() {
    // SAFETY: on a worker thread, whose bridge context this reads.
    let id = unsafe { bindings::oxphp_bridge_get_worker_id() } as usize;
    crate::php::worker_registry::stop_serving(id);
}

/// Answer a request whose queue budget ran out before this worker reached it.
///
/// Deliberately *before* `setup_request_tls`, like the answer to a request
/// whose client left while it was queued: past that point the C serve loop
/// creates a fiber and runs the PHP handler either way, and a handler run for
/// a request already answered here has no response channel to write to — for
/// a streaming handler, no client to end it either. The 499 fast path inside
/// `setup_request_tls` is left only for a client that leaves in the instant
/// after the pickup, and survives that because a cancelled request's handler
/// is ended by the cancellation: by the interrupt `cancel_request` raises, if
/// the handler reaches an interrupt check while it is still raised, and
/// otherwise at its first write, where the output path reads the cancel cell.
/// An expired one carries no such flag, so it must never be handed over at all.
fn continue_after_refusal(req: WorkerIncomingRequest) {
    // Only ever reached by a worker that won the request's claim in
    // `take_from_queue`, so the response channel and the refusal count are
    // this worker's alone — the waiting side, having lost, is waiting on the
    // very message sent below.
    SERVER_METRICS.with(|slot| {
        if let Some(ref m) = *slot.borrow() {
            m.request_admission_refused(crate::executor::admission::ShedReason::WaitTimeout);
        }
    });
    let _ = req
        .response_tx
        .send(crate::types::ScriptResponse::overloaded(
            crate::executor::admission::ShedReason::WaitTimeout,
        ));
}

/// Answer a request the same way, when the client it was owed to has gone.
///
/// Here rather than in the 499 fast path inside `setup_request_tls` for the
/// reason above: this request's budget has run out, so it is not going to the
/// handler in any case, and handing it over would mean a fiber running for a
/// response channel already closed.
///
/// Counts no refusal, and keeps its wait out of the pickup-latency
/// histogram — see `Pickup::Cancelled`.
fn answer_departed_client(req: WorkerIncomingRequest, expired: bool) {
    // Counted here because the request goes no further: the pickup answers it
    // and never hands it to a fiber, so `worker_send_callback` — which counts
    // the same thing for a client that leaves while its handler runs — is
    // never reached. Only `ClientAbort`: the other reasons are the server's
    // own decisions, and a wait that shortened in answer to those would be
    // answering itself.
    if req.script.cancel_state.get() == crate::bridge::cancel::CancelReason::ClientAbort {
        crate::metrics::abandoned_work();
    }
    let answer = if expired {
        crate::types::ScriptResponse::client_closed_unpicked()
    } else {
        crate::types::ScriptResponse::client_closed()
    };
    let _ = req.response_tx.send(answer);
}

/// Take a worker request's unhandled exception, captured where the request's
/// fiber caught it, into the request's errors and its status, once. A
/// handler-body throw is swallowed by the fiber before `zend_exception_error`
/// runs, so unlike a fatal or a shutdown-function throw, which `oxphp_error_cb`
/// records, it reaches neither `REQUEST_ERRORS` nor the 500 on its own; the
/// worker path cannot drive the status off `ctx.handler_failed`, which the
/// fiber path never sets. Taken wherever the response is taken: at the
/// request's end, and earlier where a shutdown function finishes the response.
///
/// # Safety
/// Must run on the worker thread that owns the request.
unsafe fn take_worker_unhandled_exception() {
    let Some(exc) = pop_worker_unhandled_exception() else {
        return;
    };
    // This capture bypassed oxphp_error_cb, so emit the same error-level log
    // the traditional fatal path produces — otherwise a worker 500 is silent.
    tracing::error!(
        php_error_type = "E_ERROR",
        php_class = exc.exception_class.as_deref().unwrap_or(""),
        php_file = %exc.file,
        php_line = exc.line,
        "PHP: {}",
        exc.message
    );
    let text = crate::php::php_log::uncaught_text(
        exc.exception_class.as_deref().unwrap_or_default(),
        &exc.message,
        &exc.file,
        exc.line,
        exc.stacktrace.as_deref(),
    );
    export_php_log(
        PhpLogSource::UncaughtException,
        &text,
        Some(&exc.file),
        Some(exc.line),
        exc.exception_class.as_deref(),
        exc.stacktrace.as_deref(),
    );
    // At the front: the handler exception ended the request before its
    // shutdown functions ran, and `extract_unhandled_exception` reports the
    // earliest error-level entry, so an error a shutdown function raised would
    // otherwise shadow it on the root span.
    REQUEST_ERRORS.with(|e| e.borrow_mut().insert(0, exc));
    set_fatal_error_status_if_default();
}

/// Worker send response callback — called from C bridge after each handler invocation.
/// Takes the accumulated response from SAPI output + headers and sends via oneshot.
/// Returns 0 on success.
///
/// # Safety
/// Called from C code via function pointer.
unsafe extern "C" fn worker_send_callback() -> std::os::raw::c_int {
    // Whichever way the callback returns, the request has its answer by then.
    struct Answered;
    impl Drop for Answered {
        fn drop(&mut self) {
            mark_request_answered();
        }
    }
    let _answered = Answered;

    // The script has ended, so its profile is complete whichever way the
    // response goes below.
    #[cfg(any(feature = "plugin-apm", feature = "plugin-profiler"))]
    let profile_tree = finalize_request_profiling(PROFILING_WAS_ACTIVE.with(|f| f.get()));
    #[cfg(not(any(feature = "plugin-apm", feature = "plugin-profiler")))]
    let profile_tree: Option<std::sync::Arc<crate::profiling::SpanTree>> = None;

    // Async promise cleanup happens before this callback runs: the finishing
    // request fiber's end drains its own promises via
    // `cleanup_promises_for_fiber_callback`. A thread-wide drain here would
    // steal live promises from sibling fibers multiplexed on this thread.

    // Adopt the handler's explicit `http_response_code()` as the wire status.
    // That builtin writes `SG(sapi_headers).http_response_code` directly (not via
    // the header handler), so without this the non-streaming worker completion —
    // the last send path that never collected it — would ship
    // `http_response_code(201)` as 200. On the throw path it matters more: the
    // error callback stamps RESPONSE with a fatal 500 mid-request, so this must run
    // before the exception block below, and because `collect_response_code()` now
    // adopts an explicit non-200 SG status over that fallback, the script's 503
    // wins over the 500 (as under php-fpm). A 200 SG leaves the fallback in place.
    collect_response_code();

    // Before the streaming / early-sent early-returns below: a stream's status
    // is already on the wire, but the failure this records cuts the stream.
    take_worker_unhandled_exception();

    // A started stream ends here, complete or cut.
    if bindings::oxphp_bridge_is_streaming() {
        finish_stream(stream_end_at_request_end(
            bindings::oxphp_bridge_get_cancel_reason(),
            request_failed(),
        ));
        // If early TX was already consumed by streaming headers, we're done
        if was_early_sent() {
            send_late_profile_tree(profile_tree);
            worker_request_teardown();
            return 0;
        }
    }

    // If response was already sent early (finish_request), we're done
    if was_early_sent() {
        send_late_profile_tree(profile_tree);
        worker_request_teardown();
        return 0;
    }

    // Take accumulated response and send via oneshot. Any handler-body throw was
    // already pulled into REQUEST_ERRORS (and forced the status) at the top.
    let (body, headers, status, spool, route) = take_response();

    let cancel_reason = bindings::oxphp_bridge_get_cancel_reason();
    // Work the pool spent on nobody: a client that left while this handler was
    // running. Counted here, where the response is still to be handed over,
    // and not in `worker_request_teardown`, which the early returns above also
    // reach — a stream whose headers went out, or an `oxphp_finish_request()`
    // answer, belongs to a client that already has its response, and closing
    // it afterwards is the end of that response rather than a client giving up
    // on the wait. A stream's own flush writes `ClientAbort` when it finds the
    // connection gone, so the reason alone would count every SSE session that
    // ended. A client that left while the request was still queued is counted
    // at that pickup instead, in `answer_departed_client`.
    //
    // Only `ClientAbort` counts: the other reasons are the server's own
    // decisions, and a wait that shortened in answer to those would be
    // answering itself.
    if cancel_reason == crate::bridge::cancel::CancelReason::ClientAbort as u8 {
        crate::metrics::abandoned_work();
    }
    EARLY_TX.with(|slot| {
        if let Some((start, tx)) = slot.borrow_mut().take() {
            let _ = tx.send(ScriptResponse {
                status,
                headers,
                body,
                spool,
                execution_time_us: start.elapsed().as_micros() as u64,
                stream_rx: None,
                errors: take_request_errors(),
                profile_tree,
                late_profile_tree: None,
                cancel_reason,
                refused: false,
                shed_reason: None,
                route,
            });
        }
    });

    worker_request_teardown();

    0
}

/// Shared terminal cleanup for one worker-mode request: record metrics, clear
/// the response buffers, drop the worker's Arc to CancellationState, clear
/// the bridge cancel pointer (the next request installs fresh state in
/// `setup_request_tls`), unregister from the worker registry, and zero the
/// SAPI request time. Every exit path of `worker_send_callback` must run
/// exactly one of these — `end_request` inside balances the `begin_request`
/// from `setup_request_tls`.
///
/// # Safety
/// Must run on the worker thread that owns the current request's TLS.
unsafe fn worker_request_teardown() {
    record_worker_request_metrics();
    clear_buffers();
    // Defensive: worker_send_callback pops the unhandled-exception capture at its
    // top, before any early return, so this is normally a no-op. Kept as a belt-
    // and-braces free so a capture can never linger in the thread-active slot for
    // whichever request runs next on this thread.
    bindings::oxphp_bridge_clear_unhandled();
    bindings::oxphp_bridge_set_cancel_ptr(std::ptr::null());
    let state = WORKER_CANCEL_STATE.with(|slot| slot.borrow_mut().take());
    crate::php::worker_registry::end_request(
        bindings::oxphp_bridge_get_worker_id() as usize,
        state.as_ref(),
    );
    bindings::oxphp_bridge_set_request_time(0.0);
}

/// Record per-request worker mode metrics (memory, requests_done, duration histogram).
/// Called from worker_send_callback after each request.
unsafe fn record_worker_request_metrics() {
    // Read memory and requests_done from bridge.
    // The Zend allocator is per-thread under ZTS, so this is what this worker
    // thread alone is holding — every request fiber multiplexed on it included,
    // not just the one ending here. The ending request has let go of its
    // superglobals by now, in its fiber's late windows, and of its buffered
    // body just before the send. The Rust-side teardown this call leads is
    // irrelevant either way; it frees thread-local Vecs and senders, nothing
    // the Zend allocator counts.
    // requests_done is read BEFORE C-side increment, so add 1.
    let memory = bindings::oxphp_bridge_get_memory_usage_bytes().max(0) as u64;
    let requests_done = bindings::oxphp_bridge_get_requests_done() + 1;

    // Update per-worker stats
    WORKER_STATS.with(|slot| {
        if let Some(ref stats) = *slot.borrow() {
            stats.memory_bytes.store(memory, Ordering::Relaxed);
            stats.requests_done.store(requests_done, Ordering::Relaxed);
        }
    });

    // Compute duration and update global metrics
    let duration_us = WORKER_REQUEST_START
        .with(|slot| slot.take().map(|start| start.elapsed().as_micros() as u64));

    WORKER_METRICS_TLS.with(|slot| {
        if let Some(ref wm) = *slot.borrow() {
            wm.requests_handled_total.fetch_add(1, Ordering::Relaxed);
            if let Some(dur) = duration_us {
                wm.record_duration(dur);
            }
        }
    });
}

/// Get the worker wait callback function pointer for registering with the bridge.
pub fn get_worker_wait_callback() -> Option<unsafe extern "C" fn() -> std::os::raw::c_int> {
    Some(worker_wait_callback)
}

/// Get the worker send callback function pointer for registering with the bridge.
pub fn get_worker_send_callback() -> Option<unsafe extern "C" fn() -> std::os::raw::c_int> {
    Some(worker_send_callback)
}

/// Get the worker idle callback function pointer for registering with the bridge.
pub fn get_worker_idle_callback() -> Option<unsafe extern "C" fn()> {
    Some(worker_idle_callback)
}

/// Get the worker loop-end callback function pointer for registering with the
/// bridge.
pub fn get_worker_loop_end_callback() -> Option<unsafe extern "C" fn()> {
    Some(worker_loop_end_callback)
}

// ─── Non-Blocking Try-Recv for Fiber Scheduler ──────────────

/// Result of a non-blocking channel receive attempt.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TryRecvResult {
    /// A request is available and has been stored in PENDING_REQUEST.
    Ready,
    /// No request available yet (channel empty).
    Empty,
    /// Channel is closed (worker should shut down).
    Disconnected,
}

/// Non-blocking check of the worker channel.
/// On success, stores the request in PENDING_REQUEST for later processing
/// via `prepare_received_request()`.
fn try_recv_inner() -> TryRecvResult {
    WORKER_RX.with(|slot| {
        let rx = slot.borrow();
        match rx.as_ref() {
            None => TryRecvResult::Disconnected,
            // Loops so an expired or cancelled request is answered and the
            // next one examined in the same poll — see `continue_after_refusal`
            // for why it must not be staged for the scheduler.
            Some(rx) => loop {
                match rx.try_recv() {
                    Ok(req) => match req.take_from_queue() {
                        Pickup::Run => {
                            PENDING_REQUEST.with(|p| {
                                *p.borrow_mut() = Some(req);
                            });
                            return TryRecvResult::Ready;
                        }
                        Pickup::Expired => continue_after_refusal(req),
                        Pickup::Cancelled { expired } => answer_departed_client(req, expired),
                        Pickup::Abandoned => {}
                    },
                    Err(crossbeam_channel::TryRecvError::Empty) => return TryRecvResult::Empty,
                    Err(crossbeam_channel::TryRecvError::Disconnected) => {
                        return TryRecvResult::Disconnected
                    }
                }
            },
        }
    })
}

/// Record that this worker has finished its bootstrap and takes requests, for
/// the supervisor and a dynamic pool. Called from the loop's blocking wait alone,
/// off the event loop's hot path: a worker's loop starts with no fibers, so it
/// waits there before it takes its first request.
fn mark_worker_serving() {
    // SAFETY: on a worker thread, whose bridge context this reads.
    let id = unsafe { bindings::oxphp_bridge_get_worker_id() } as usize;
    crate::php::worker_registry::mark_serving(id);
}

/// Non-blocking try-recv callback for the fiber scheduler.
/// Returns: 0 = request ready (stored in PENDING_REQUEST),
///          1 = no request to take now (channel empty, or left for the other workers),
///         -1 = channel disconnected (shutdown).
///
/// # Safety
/// Called from C code via function pointer. Must only be called from a worker thread
/// with WORKER_RX set.
unsafe extern "C" fn worker_try_recv_callback() -> c_int {
    // Left on the queue for the other workers. Not during the server's drain,
    // when no worker retires and going without work would gain nothing.
    // SAFETY: on a worker thread inside its serve loop, whose bridge context
    // this reads.
    let draining = unsafe { bindings::oxphp_bridge_is_draining() };
    if !draining
        && crate::php::opcache_restart::stop_taking_work(
            crate::php::opcache_restart::ThreadKind::Worker,
        )
    {
        return 1;
    }
    match try_recv_inner() {
        TryRecvResult::Ready => 0,
        TryRecvResult::Empty => 1,
        TryRecvResult::Disconnected => -1,
    }
}

/// Get the non-blocking try-recv callback function pointer.
pub fn get_worker_try_recv_callback() -> Option<unsafe extern "C" fn() -> c_int> {
    Some(worker_try_recv_callback)
}

/// Prepare a pending request from PENDING_REQUEST for execution.
/// Core TLS setup for a received request. Accepts the request by value to
/// avoid unnecessary round-trips through PENDING_REQUEST on the blocking path.
///
/// Called by both `worker_wait_callback` (direct) and `prepare_received_request`
/// (via PENDING_REQUEST staging slot for the non-blocking fiber path).
fn setup_request_tls(req: WorkerIncomingRequest) {
    // Wall clock, for $_SERVER['REQUEST_TIME'] and everything downstream of it.
    let now = SystemTime::now()
        .duration_since(SystemTime::UNIX_EPOCH)
        .unwrap_or_default();

    // Idle detection for a dynamic pool runs on its own monotonic clock, so
    // this is a second reading rather than a conversion of the one above —
    // the scale manager's arithmetic is meaningless against any other origin,
    // and a wall clock that steps backwards would make a busy worker look idle.
    WORKER_LAST_ACTIVE.with(|slot| {
        if let Some(ref la) = *slot.borrow() {
            la.touch();
        }
    });

    // Clear previous response buffers
    clear_buffers();

    // Reset bridge TLS per-request fields
    unsafe { bindings::oxphp_bridge_reset_request_ctx() };

    // Set request_time BEFORE set_request_data so server vars can read it
    unsafe { bindings::oxphp_bridge_set_request_time(now.as_secs_f64()) };

    // Set up SAPI data for the new request
    set_request_data(&req.script);

    // Reset profiling context for the new request and prime the C-side
    // profiler observer mode — mirrors the traditional executor's RINIT
    // logic. Worker mode reuses a single `php_request_startup` for the
    // worker's lifetime, so this is the only place per-request profiling
    // TLS can be initialized.
    //
    // Always updated, so a prior request's value can't leak into this one.
    PROFILING_WAS_ACTIVE
        .with(|f| f.set(req.script.profiling_mode != crate::profiling::ProfilingMode::Off));
    // Every request on this thread that is parked took its observer state
    // with it, so what stands here belongs to none of them — only to a request
    // that ended without reaching its finalize, and that must not reach this
    // one.
    #[cfg(feature = "plugin-profiler")]
    crate::profiling::set_profiling_mode(crate::profiling::ProfilingMode::Off);
    #[cfg(any(feature = "plugin-apm", feature = "plugin-profiler"))]
    if req.script.profiling_mode != crate::profiling::ProfilingMode::Off {
        crate::profiling::PROFILING_CONTEXT.with(|s| {
            s.borrow_mut().reset(
                req.script.profiling_mode,
                req.script.trace_id.clone(),
                req.script.span_id.clone(),
                crate::trace_context::traceparent_sampled(&req.script.traceparent),
            );
        });
        #[cfg(feature = "plugin-profiler")]
        crate::profiling::set_profiling_mode(req.script.profiling_mode);
    }

    let start = Instant::now();

    // Stash a strong Arc on the worker thread so the bridge's raw
    // pointer stays valid even if the tokio dispatch future is
    // dropped before the worker finishes. Cleared in
    // worker_send_callback's terminal cleanup.
    let cancel_ptr = req.script.cancel_state.as_ptr();
    WORKER_CANCEL_STATE.with(|slot| {
        *slot.borrow_mut() = Some(req.script.cancel_state.clone());
    });

    // Install the cancel cell into the bridge ctx BEFORE the fast-path check
    // below: the C serve loop creates a fiber for this request either way, and
    // oxphp_scheduler_create_fiber captures ctx.cancel_ptr at that moment. An
    // early return that skipped this install would hand the fiber a NULL
    // pointer (reset_request_ctx above zeroed it), making it invisible to the
    // drain sweep's cell write and the hard-drain self-cancel.
    unsafe {
        bindings::oxphp_bridge_set_cancel_ptr(cancel_ptr);
    }

    // Per-request: register a Weak back-ref so cancel_request() can find this
    // worker by Arc::ptr_eq, count the request for the drain broadcast kick,
    // and stamp request_start_us so the supervisor sees this worker as busy.
    crate::php::worker_registry::begin_request(
        unsafe { bindings::oxphp_bridge_get_worker_id() } as usize,
        &req.script.cancel_state,
    );

    // Fast-path: client disconnected after `take_from_queue` read the cancel
    // cell; a request whose client left before that never reaches here. Ship
    // 499 directly via the still-owned response_tx and bail before any further
    // setup (no early_tx stash). The C serve loop still creates a fiber and
    // enters the handler. A client that left does not end a worker-mode
    // handler on its own: it runs to the end with nobody reading what it
    // writes. The exception is a handler that has started streaming and has
    // not called `ignore_user_abort(true)` — that one is ended at the first
    // interrupt check it reaches while `cancel_request` still has it raised,
    // or failing that at its next write, where the output path reads the
    // cancel cell (the client left before `begin_request`, so there was no
    // worker to interrupt, or another fiber on this worker took the
    // interrupt). See `oxphp_mark_cancelled_bailout` in ext/oxphp_sapi.c.
    if req.script.cancel_state.get() != crate::bridge::cancel::CancelReason::None {
        let _ = req.response_tx.send(ScriptResponse::client_closed());
        return;
    }

    set_early_tx(start, req.response_tx);

    // Store request start time for duration histogram
    WORKER_REQUEST_START.with(|slot| slot.set(Some(start)));

    // One-shot capture of &EG(vm_interrupt) on the worker thread +
    // publish into WORKERS[id].interrupt_flag_ptr so other threads
    // can raise the flag for cross-thread cancellation.
    VM_INTERRUPT_CAPTURED.with(|c| {
        if !c.get() {
            unsafe {
                bindings::oxphp_capture_vm_interrupt();
            }
            let id = unsafe { bindings::oxphp_bridge_get_worker_id() } as usize;
            if let Some(workers) = crate::php::worker_registry::WORKERS.get() {
                if let Some(slot) = workers.get(id) {
                    let addr = unsafe { bindings::oxphp_bridge_vm_interrupt_addr() };
                    slot.interrupt_flag_ptr
                        .store(addr, std::sync::atomic::Ordering::Release);
                    // Hand the per-worker tick counter to the C interrupt
                    // handler so each interrupt the VM answers bumps it.
                    let tick_ptr = &slot.heartbeat.ticks as *const std::sync::atomic::AtomicU64;
                    unsafe {
                        bindings::oxphp_bridge_set_tick_ptr(tick_ptr);
                    }
                }
            }
            c.set(true);
        }
    });

    // Increment soft_resets counter
    WORKER_METRICS_TLS.with(|slot| {
        if let Some(ref wm) = *slot.borrow() {
            wm.soft_resets_total.fetch_add(1, Ordering::Relaxed);
        }
    });
}

/// Takes a pending request from `PENDING_REQUEST` TLS (deposited by
/// `try_recv_inner`) and runs `setup_request_tls`. Used by the fiber
/// scheduler's non-blocking path.
///
/// Returns `true` if a pending request was found and prepared, `false` if
/// PENDING_REQUEST was empty.
fn prepare_received_request() -> bool {
    let incoming = PENDING_REQUEST.with(|p| p.borrow_mut().take());
    match incoming {
        Some(req) => {
            setup_request_tls(req);
            true
        }
        None => false,
    }
}

/// Prepare-received-request callback for the fiber scheduler.
/// Returns: 1 = request prepared successfully, 0 = nothing pending.
///
/// # Safety
/// Called from C code via function pointer. Must only be called from a worker thread
/// after a successful `worker_try_recv_callback()` call.
unsafe extern "C" fn prepare_received_request_callback() -> c_int {
    if prepare_received_request() {
        1
    } else {
        0
    }
}

/// Get the prepare-received-request callback function pointer.
pub fn get_prepare_received_request_callback() -> Option<unsafe extern "C" fn() -> c_int> {
    Some(prepare_received_request_callback)
}

// ─── Async Promise TLS Accessors ──────────────────────────────

pub fn next_promise_id() -> u64 {
    PROMISE_COUNTER.with(|c| {
        let id = c.get();
        c.set(id.wrapping_add(1));
        id
    })
}

/// fiber_id of the request fiber currently executing on this thread, or 0
/// outside fiber context. Passed lazily to `or_insert_with` at the three
/// promise-registration choke points, so it is evaluated once per promise —
/// at the first choke point that sees the id (first-writer-wins: the owner is
/// the creating fiber). Later choke points for the same id (cleanup/strand
/// re-registration on that same fiber) find the entry already present and skip
/// the call. Every choke point still captures ownership should a future path
/// register a promise without a preceding `store_promise`.
fn current_promise_owner() -> u64 {
    unsafe { crate::bridge::ffi::oxphp_bridge_current_fiber_id() }
}

pub fn store_promise(
    id: u64,
    rx: tokio::sync::oneshot::Receiver<AsyncResult>,
    cancelled: std::sync::Arc<CancelShared>,
) {
    PROMISE_OWNER.with(|m| {
        m.borrow_mut()
            .entry(id)
            .or_insert_with(current_promise_owner);
    });
    PROMISE_MAP.with(|m| {
        m.borrow_mut().insert(id, (rx, cancelled));
    });
}

/// Register a synthetic-promise receiver with the current thread's
/// `PROMISE_MAP` so `oxphp_bridge_fiber_await(id, ...)` drains it the
/// same way as an async-pool task result.
///
/// Callers live in `src/plugins/ox_async/synthetic.rs`; the receiver's
/// payload is already an `AsyncResult` (synthetic sources construct
/// one from `PromisePayload` before sending), so no enum refactor to
/// `PROMISE_MAP` is required. `cancelled` is provided by the caller
/// for API symmetry with `store_promise`; synthetic promises today
/// ignore it (cancellation is signalled through the oneshot payload),
/// but future plumbing (e.g., fiber_await timeout signalling back to
/// the synthetic resolver) can use it.
pub(crate) fn register_synthetic_receiver(
    id: u64,
    rx: tokio::sync::oneshot::Receiver<AsyncResult>,
    cancelled: std::sync::Arc<CancelShared>,
) {
    store_promise(id, rx, cancelled);
}

pub fn take_promise(
    id: u64,
) -> Option<(
    tokio::sync::oneshot::Receiver<AsyncResult>,
    std::sync::Arc<CancelShared>,
)> {
    PROMISE_MAP.with(|m| m.borrow_mut().remove(&id))
}

pub fn store_promise_cleanup(id: u64, cleanup: PromiseCleanup) {
    PROMISE_OWNER.with(|m| {
        m.borrow_mut()
            .entry(id)
            .or_insert_with(current_promise_owner);
    });
    PROMISE_CLEANUP.with(|m| {
        m.borrow_mut().insert(id, cleanup);
    });
}

pub fn take_promise_cleanup(id: u64) -> Option<PromiseCleanup> {
    PROMISE_CLEANUP.with(|m| m.borrow_mut().remove(&id))
}

pub fn outstanding_promise_ids() -> Vec<u64> {
    let mut ids: std::collections::HashSet<u64> =
        PROMISE_MAP.with(|m| m.borrow().keys().copied().collect());
    // Also include IDs that only exist in PROMISE_CLEANUP (the rx was taken off
    // PROMISE_MAP but the cleanup data was never run).
    PROMISE_CLEANUP.with(|m| {
        for &id in m.borrow().keys() {
            ids.insert(id);
        }
    });
    PROMISE_STRANDED.with(|m| {
        for &id in m.borrow().keys() {
            ids.insert(id);
        }
    });
    ids.into_iter().collect()
}

/// Stash an (rx, cancel) pair whose awaiter gave up on it (an await
/// timeout, or an `await_all` that bailed out). RSHUTDOWN block_on's these rxs
/// before unfreezing the matching PROMISE_CLEANUP entry, ensuring the
/// worker has actually finished touching the frozen captures.
fn stash_stranded(
    id: u64,
    rx: tokio::sync::oneshot::Receiver<AsyncResult>,
    cancelled: Arc<CancelShared>,
) {
    PROMISE_OWNER.with(|m| {
        m.borrow_mut()
            .entry(id)
            .or_insert_with(current_promise_owner);
    });
    PROMISE_STRANDED.with(|m| {
        m.borrow_mut().insert(id, (rx, cancelled));
    });
}

fn take_stranded(id: u64) -> Option<PromiseEntry> {
    PROMISE_STRANDED.with(|m| m.borrow_mut().remove(&id))
}

pub fn set_async_tx(tx: crossbeam_channel::Sender<AsyncTask>) {
    ASYNC_TX.with(|slot| {
        *slot.borrow_mut() = Some(tx);
    });
}

pub fn get_async_tx() -> Option<crossbeam_channel::Sender<AsyncTask>> {
    ASYNC_TX.with(|slot| slot.borrow().clone())
}

pub fn set_is_async_worker(val: bool) {
    IS_ASYNC_WORKER.with(|c| c.set(val));
}

pub fn is_async_worker() -> bool {
    IS_ASYNC_WORKER.with(|c| c.get())
}

// ─── Non-Blocking Await Poll ──────────────────────────────────

/// Non-blocking check if a promise result is ready.
///
/// 1. Check `READY_RESULTS` — if already pre-fetched, return true.
/// 2. Check `PROMISE_MAP`:
///    - Remove entry to get ownership (avoids double-borrow).
///    - `try_recv()` on the oneshot receiver:
///      - `Ok(result)` → move to `READY_RESULTS`, return true.
///      - `TryRecvError::Empty` → put back into `PROMISE_MAP`, return false.
///      - `TryRecvError::Closed` → synthesize a rejection result, return true.
pub fn await_is_ready(promise_id: u64) -> bool {
    // Fast path: already pre-fetched
    let already = READY_RESULTS.with(|m| m.borrow().contains_key(&promise_id));
    if already {
        return true;
    }

    // Try to poll the oneshot receiver — must remove first to get ownership
    let entry = PROMISE_MAP.with(|m| m.borrow_mut().remove(&promise_id));
    match entry {
        Some((mut rx, cancelled)) => match rx.try_recv() {
            Ok(result) => {
                // Result is ready — store in READY_RESULTS for later take
                READY_RESULTS.with(|m| {
                    m.borrow_mut().insert(promise_id, result);
                });
                // Put cancelled flag back? No — the promise completed, we keep the
                // cancellation Arc in PROMISE_CLEANUP for cleanup_promise.
                // But we need to keep the cancelled flag accessible... actually no,
                // the rx is consumed so there's no need to re-store. The cancelled
                // flag is only relevant for the async worker (which already finished).
                // We do NOT re-insert into PROMISE_MAP since the result is consumed.
                true
            }
            Err(tokio::sync::oneshot::error::TryRecvError::Empty) => {
                // Not ready yet — put back
                PROMISE_MAP.with(|m| {
                    m.borrow_mut().insert(promise_id, (rx, cancelled));
                });
                false
            }
            Err(tokio::sync::oneshot::error::TryRecvError::Closed) => {
                // Sender dropped without ever sending a result — the task fiber
                // was abandoned (a worker panic). Synthesize a rejection and
                // report ready, so the awaiter throws instead of seeing the
                // promise as perpetually-not-ready. The latter livelocks the
                // fiber await_race / await_any poll loops — and spins a worker
                // forever when the await has no timeout — because they only ever observe
                // `false` for this id and never settle it. Matches the blocking
                // await path's "promise channel closed unexpectedly" error.
                READY_RESULTS.with(|m| {
                    m.borrow_mut().insert(
                        promise_id,
                        AsyncResult {
                            success: false,
                            serialized_value: std::ptr::null_mut(),
                            serialized_value_len: 0,
                            exception_class: Some("OxPHP\\Async\\AsyncException".to_string()),
                            exception_message: Some(
                                "promise channel closed unexpectedly".to_string(),
                            ),
                            keepalive: None,
                        },
                    );
                });
                true
            }
        },
        None => false, // Unknown promise ID
    }
}

/// Remove and return a pre-fetched result from `READY_RESULTS`.
///
/// Called after `await_is_ready` returns true to consume the result.
pub fn take_ready_result(promise_id: u64) -> Option<AsyncResult> {
    READY_RESULTS.with(|m| m.borrow_mut().remove(&promise_id))
}

/// Remove the pre-fetched results of `ids` (every one for `None`) for a promise
/// cleanup to discard. They are left there by an await the drain unwound as it
/// resumed: the scheduler's poll had already moved the result out of
/// `PROMISE_MAP`, so no other cleanup reaches it. The caller drops them after
/// the borrow — a `keepalive` can release the last `Shared\*` reference, and
/// that can run PHP code.
fn take_ready_results(ids: Option<&[u64]>) -> Vec<AsyncResult> {
    READY_RESULTS.with(|m| {
        let mut m = m.borrow_mut();
        match ids {
            Some(ids) => ids.iter().filter_map(|id| m.remove(id)).collect(),
            None => m.drain().map(|(_, result)| result).collect(),
        }
    })
}

/// C-callable callback for non-blocking await poll.
/// Returns 1 if the promise result is ready, 0 if not.
///
/// # Safety
/// Called from C code via function pointer.
unsafe extern "C" fn await_poll_callback(promise_id: i64) -> c_int {
    if await_is_ready(promise_id as u64) {
        1
    } else {
        0
    }
}

/// Register the await poll callback with the C bridge.
pub fn register_await_poll_callback() {
    unsafe {
        crate::bridge::ffi::oxphp_bridge_set_await_poll(Some(await_poll_callback));
    }
}

/// Process-global async task sender — set once after the AsyncWorkerPool is started,
/// read by PHP worker threads to clone a per-thread sender without needing to pass
/// it through spawn_worker (workers are started before the pool exists).
static GLOBAL_ASYNC_TX: OnceLock<crossbeam_channel::Sender<crate::async_types::AsyncTask>> =
    OnceLock::new();

/// Set the global async task sender. Must be called at most once, after the pool starts.
pub fn set_global_async_tx(tx: crossbeam_channel::Sender<crate::async_types::AsyncTask>) {
    GLOBAL_ASYNC_TX
        .set(tx)
        .expect("GLOBAL_ASYNC_TX already set");
}

/// Get a reference to the global async task sender, if the pool is configured.
pub fn get_global_async_tx(
) -> Option<&'static crossbeam_channel::Sender<crate::async_types::AsyncTask>> {
    GLOBAL_ASYNC_TX.get()
}

/// Pool threads that may still run task code: set when the pool starts, each
/// thread counts itself out once (see `async_pool_thread_stopped`), and a
/// thread that retires counts its replacement in first.
static ASYNC_POOL_RUNNING: AtomicUsize = AtomicUsize::new(0);

/// Becomes `true` when the last pool thread counts itself out. From then on no
/// task is running, and none will start: a task still queued is never taken off
/// the queue, and the sender of its result, held by the queue, is never dropped.
static ASYNC_POOL_STOPPED: LazyLock<tokio::sync::watch::Sender<bool>> =
    LazyLock::new(|| tokio::sync::watch::Sender::new(false));

/// Record how many pool threads are about to start. Called once, before any
/// of them is spawned.
pub fn set_async_pool_threads(count: usize) {
    ASYNC_POOL_RUNNING.store(count, Ordering::Release);
}

/// Count the calling pool thread out: it runs no task from here on. Called
/// once per pool thread — after its task fibers are torn down, or in place of
/// the request it failed to open.
pub fn async_pool_thread_stopped() {
    let last = ASYNC_POOL_RUNNING
        .fetch_update(Ordering::AcqRel, Ordering::Acquire, |n| n.checked_sub(1))
        == Ok(1);
    if last {
        ASYNC_POOL_STOPPED.send_replace(true);
    }
}

/// Count in the thread that is to replace the calling pool thread, before the
/// calling thread counts itself out.
pub fn async_pool_thread_replacing() {
    ASYNC_POOL_RUNNING.fetch_add(1, Ordering::AcqRel);
}

/// Whether every pool thread has counted itself out.
fn async_pool_stopped() -> bool {
    *ASYNC_POOL_STOPPED.borrow()
}

/// Why a blocking await of the tasks' answers ended.
enum Waited<T> {
    Answered(T),
    TimedOut,
    /// Every pool thread has stopped before the answer came: the task is
    /// still queued, and will never run.
    PoolStopped,
    /// There is no answer yet and the wait would have no end of its own — see
    /// `await_may_hold_its_own_task`.
    Refused,
}

/// The error an await of a task the pool will never run raises.
const ASYNC_POOL_STOPPED_ERROR: &str = "the async worker pool has stopped; the task will never run";

/// The error an await that would be `Waited::Refused` raises.
const ASYNC_FOREVER_WAIT_REFUSED: &str = "the task has not finished, and an await made in a task \
     cannot wait without a timeout where the code running cannot be suspended; pass a timeout";

/// Whether an await that holds the calling thread can hold up the very task it
/// waits for: on a pool thread, where a task or what runs between two of them
/// cannot be suspended. The awaited task may be parked on this thread, or
/// queued with every other pool thread held the same way. A request's thread
/// runs no tasks, so an await there keeps none from finishing.
fn await_may_hold_its_own_task() -> bool {
    use crate::bridge::ffi;
    // SAFETY: reads thread-local state; takes no arguments.
    is_async_worker() && unsafe { ffi::oxphp_bridge_in_fiber() } == ffi::OXPHP_IN_FIBER_PARK_REFUSED
}

/// Block the calling thread until `answer` is ready, every pool thread has
/// stopped, or `dur` has passed. In that order: an answer ready when the wait
/// is polled is taken over the stop — one that lands between the two polls is
/// left in its receiver for the caller — and the timer is polled only while
/// the pool runs: the pool stops before the runtime that drives the timer
/// shuts down, and polling a timer after that panics. With no `dur`, an answer
/// not ready at once is not waited for where that could last forever.
fn block_on_answer<F: std::future::Future>(
    handle: &tokio::runtime::Handle,
    dur: Option<std::time::Duration>,
    answer: F,
) -> Waited<F::Output> {
    let mut stopped = ASYNC_POOL_STOPPED.subscribe();
    let refused = dur.is_none() && await_may_hold_its_own_task();
    handle.block_on(async {
        tokio::select! {
            biased;
            answered = answer => Waited::Answered(answered),
            _ = stopped.wait_for(|stopped| *stopped) => Waited::PoolStopped,
            () = std::future::ready(()), if refused => Waited::Refused,
            () = tokio::time::sleep(dur.unwrap_or_default()), if dur.is_some() => Waited::TimedOut,
        }
    })
}

// ─── Async In-Flight Cap ─────────────────────────────────────

/// Process-global bound on `queued + running` async tasks. Installed once
/// alongside the pool; a dispatch reserves a permit and a completed task
/// releases one. When no counter is installed (pool disabled / unit tests),
/// acquisition is unbounded.
static GLOBAL_ASYNC_INFLIGHT: OnceLock<Arc<crate::executor::async_fiber::InFlightCounter>> =
    OnceLock::new();

/// Install the process-global in-flight counter. Called once from the pool
/// setup, with the same `Arc` the worker threads release through.
pub fn set_global_async_inflight(counter: Arc<crate::executor::async_fiber::InFlightCounter>) {
    GLOBAL_ASYNC_INFLIGHT
        .set(counter)
        .ok()
        .expect("GLOBAL_ASYNC_INFLIGHT already set");
}

/// Reserve one in-flight permit at dispatch. Returns `false` (reject) when the
/// process-global cap is reached. With no counter installed, always `true`.
pub fn async_inflight_try_acquire() -> bool {
    match GLOBAL_ASYNC_INFLIGHT.get() {
        Some(c) => c.try_acquire(),
        None => true,
    }
}

/// Release one in-flight permit reserved by a prior `async_inflight_try_acquire`.
/// No-op when no counter is installed.
pub fn async_inflight_release() {
    if let Some(c) = GLOBAL_ASYNC_INFLIGHT.get() {
        c.release();
    }
}

// ─── Async Tokio Handle ──────────────────────────────────────

/// Process-global Tokio runtime handle for async promise await operations.
/// Set once in main.rs, read by PHP worker threads for `block_on()` in `await_dispatch_callback`.
static ASYNC_TOKIO_HANDLE: OnceLock<tokio::runtime::Handle> = OnceLock::new();

/// Set the Tokio runtime handle for async await. Must be called once from main.rs.
pub fn set_async_tokio_handle(handle: tokio::runtime::Handle) {
    ASYNC_TOKIO_HANDLE
        .set(handle)
        .expect("ASYNC_TOKIO_HANDLE already set");
}

/// Borrow the process-global Tokio runtime handle, if it has been installed.
/// Safe to call from any thread (including PHP worker threads). Returns
/// `None` during early startup / unit tests where no runtime was registered.
pub fn async_tokio_handle() -> Option<&'static tokio::runtime::Handle> {
    ASYNC_TOKIO_HANDLE.get()
}

// ─── Async Metrics ──────────────────────────────────────────────

/// Process-global metrics handle for async task counters.
/// Set once in main.rs alongside async pool setup; read from dispatch/await callbacks.
static ASYNC_METRICS: OnceLock<Arc<crate::metrics::Metrics>> = OnceLock::new();

/// Set the metrics handle for async task tracking. Called once from main.rs.
pub fn set_async_metrics(metrics: Arc<crate::metrics::Metrics>) {
    ASYNC_METRICS.set(metrics).ok();
}

fn get_async_metrics() -> Option<&'static Arc<crate::metrics::Metrics>> {
    ASYNC_METRICS.get()
}

// ─── Async Dispatch Callbacks ──────────────────────────────────

/// Releases a reserved in-flight permit on drop unless `committed`. Used by
/// `async_dispatch_callback` so every early-return path between reserving the
/// permit and successfully enqueuing the task gives it back; on success the
/// worker takes ownership and releases it at task completion instead.
struct InflightPermitGuard {
    committed: bool,
}

impl Drop for InflightPermitGuard {
    fn drop(&mut self) {
        if !self.committed {
            async_inflight_release();
        }
    }
}

/// Rust-side callback invoked from C when PHP calls `oxphp_async()`.
///
/// Freezes static variables, borrows objects, deep-copies arguments,
/// sends the task to the async worker pool, and returns a promise ID.
///
/// # Safety
/// Called from C FFI. All pointer arguments must be valid PHP zvals/op_arrays.
#[allow(clippy::too_many_arguments)]
pub unsafe extern "C" fn async_dispatch_callback(
    op_array: *const c_void,
    static_vars: *mut c_void,
    this_ptr: *mut c_void,
    argc: u32,
    args: *mut c_void,
    closure_zval: *mut c_void,
) -> i64 {
    use crate::async_types::BorrowedZval;
    use crate::bridge::ffi;

    // 1. Get global async task sender
    let tx = match get_global_async_tx() {
        Some(tx) => tx,
        None => return -1,
    };

    // 1b. Reserve an in-flight permit. The process-global cap bounds queued +
    // running tasks; past it we reject (non-blocking) so fan-out composition
    // can't deadlock. Done before any serialization so a reject stays cheap.
    if !async_inflight_try_acquire() {
        if let Some(m) = get_async_metrics() {
            m.async_task_rejected();
        }
        return -1;
    }
    // The permit is released by the worker once the task completes (drain). Until
    // the task is successfully enqueued, this guard releases it on every early
    // return below — serialization failures and a full/closed queue alike —
    // unless we hand ownership to the worker by committing it on success.
    let mut permit = InflightPermitGuard { committed: false };

    // 2. Generate promise ID
    let promise_id = next_promise_id();

    // 3. Prepare cleanup tracker for freeze/borrow state
    let mut cleanup = PromiseCleanup::new();

    // Addref the closure object to prevent GC from freeing the op_array
    // while the async worker still holds a pointer to it. We store the
    // zend_object pointer (stable) rather than the zval pointer (stack-local
    // in PHP_FUNCTION, invalid after the C function returns).
    if !closure_zval.is_null() {
        let obj_ptr = ffi::oxphp_closure_addref(closure_zval);
        if !obj_ptr.is_null() {
            cleanup.closure_zval = obj_ptr;
        }
    }
    // A closure a task created is part of that task's code, so what the task's
    // own dispatcher found carries over.
    cleanup.code_in_request_memory = ffi::oxphp_op_array_in_request_memory(op_array) != 0
        || ffi::oxphp_bridge_current_task_code_in_request_memory() != 0;

    // Portable-serialize static_vars (the closure's captures and `static`s) for safe
    // cross-thread transfer, a slot holding a reference as one: the task reads a
    // `static` a call has set as a reference.
    // All data crossing thread boundaries must be serialized — no pointer sharing.
    let (sv_buf, sv_len) = if !static_vars.is_null() {
        let mut out_buf: *mut u8 = std::ptr::null_mut();
        let mut out_len: usize = 0;
        let rc = ffi::oxphp_portable_serialize_closure_vars(
            static_vars as *mut c_void,
            &mut out_buf,
            &mut out_len,
        );
        if rc != 0 || out_buf.is_null() {
            return -1;
        }
        (out_buf, out_len)
    } else {
        (std::ptr::null_mut(), 0usize)
    };

    // 4. Handle this_ptr borrowing
    if !this_ptr.is_null() {
        let zval_size = ffi::oxphp_zval_size();
        let mut original_data = [0u8; 16];
        let copy_len = zval_size.min(16);
        std::ptr::copy_nonoverlapping(this_ptr as *const u8, original_data.as_mut_ptr(), copy_len);
        ffi::oxphp_create_borrow_proxy(this_ptr);
        cleanup.borrowed.push(BorrowedZval {
            proxy_zval_ptr: this_ptr,
            original_zval_data: original_data,
        });
    }

    // 5. Portable-serialize args (system malloc buffer, safe to cross threads)
    let (ser_buf, ser_len) = if argc > 0 && !args.is_null() {
        let mut out_buf: *mut u8 = std::ptr::null_mut();
        let mut out_len: usize = 0;
        let rc =
            ffi::oxphp_portable_serialize(args as *const c_void, argc, &mut out_buf, &mut out_len);
        if rc != 0 || out_buf.is_null() {
            return -1;
        }
        (out_buf, out_len)
    } else {
        (std::ptr::null_mut(), 0usize)
    };

    // 6. Create oneshot channel
    let (result_tx, result_rx) = tokio::sync::oneshot::channel();
    let cancelled = Arc::new(CancelShared::new());

    // 7. Copy op_array struct bytes into a system-malloc'd buffer.
    //    This eliminates cross-thread reads — the async worker uses this local copy
    //    instead of dereferencing the closure object on the PHP worker's emalloc heap.
    let op_array_size = ffi::oxphp_op_array_size();
    let op_array_buf = libc::malloc(op_array_size) as *mut u8;
    if op_array_buf.is_null() {
        return -1;
    }
    std::ptr::copy_nonoverlapping(op_array as *const u8, op_array_buf, op_array_size);

    // 8. Build and send task
    let task = AsyncTask {
        promise_id,
        op_array_buf,
        op_array_buf_len: op_array_size,
        serialized_static_vars: sv_buf,
        serialized_static_vars_len: sv_len,
        // The pool binds a proxy of its own; the zval at `this_ptr` lives in
        // this request's memory and must not be read from another thread.
        bind_this: !this_ptr.is_null(),
        argc,
        serialized_args: ser_buf,
        serialized_args_len: ser_len,
        code_in_request_memory: cleanup.code_in_request_memory,
        // An OPcache restart keeps code opcache.preload loaded in a class it
        // loaded or in none: such a task holds none, whichever request
        // dispatches it.
        opcache_hold: if cleanup.code_in_request_memory
            || ffi::oxphp_op_array_preloaded(op_array) != 0
        {
            None
        } else {
            crate::php::opcache_restart::task_hold()
        },
        cancelled: cancelled.clone(),
        trace: crate::plugin::php_thread::installed()
            .takes_php_logs()
            .then(current_log_trace)
            .flatten()
            .map(|trace| Arc::new(crate::async_types::TaskTrace(trace))),
        result_tx,
    };

    match tx.try_send(task) {
        Ok(()) => {
            // Task is enqueued; the worker now owns the permit and releases it
            // when the task completes. Don't let the guard give it back.
            permit.committed = true;
            store_promise(promise_id, result_rx, cancelled);
            store_promise_cleanup(promise_id, cleanup);
            if let Some(m) = get_async_metrics() {
                m.async_task_dispatched();
            }
            promise_id as i64
        }
        Err(crossbeam_channel::TrySendError::Full(task))
        | Err(crossbeam_channel::TrySendError::Disconnected(task)) => {
            // Free the op_array copy (system malloc'd)
            if !task.op_array_buf.is_null() {
                libc::free(task.op_array_buf as *mut c_void);
            }
            // Rollback: cleanup borrowed (restore original zval bytes)
            for borrowed in &cleanup.borrowed {
                let zval_size = ffi::oxphp_zval_size();
                let copy_len = zval_size.min(16);
                std::ptr::copy_nonoverlapping(
                    borrowed.original_zval_data.as_ptr(),
                    borrowed.proxy_zval_ptr as *mut u8,
                    copy_len,
                );
            }
            // Cleanup frozen (unfreeze)
            for frozen in &cleanup.frozen {
                ffi::oxphp_unfreeze_zval(
                    frozen.zval_ptr,
                    frozen.orig_refcount,
                    frozen.orig_gc_flags,
                    frozen.orig_type_flags,
                );
            }
            // Free serialized buffers (system malloc'd — safe from any thread)
            if !ser_buf.is_null() {
                ffi::oxphp_portable_free(ser_buf);
            }
            if !sv_buf.is_null() {
                ffi::oxphp_portable_free(sv_buf);
            }
            // Release the closure object reference on rollback
            if !cleanup.closure_zval.is_null() {
                ffi::oxphp_closure_release_guarded(cleanup.closure_zval);
            }
            if let Some(m) = get_async_metrics() {
                m.async_task_rejected();
            }
            -1
        }
    }
}

/// Stores a generic error in bridge TLS so the PHP-side handler's
/// `read_bridge_exception` surfaces a meaningful class+message when an
/// internal failure (channel closed, unknown id, runtime not initialized)
/// occurs without a worker-thrown exception. Without this, the handler
/// reads stale or empty TLS and reports `[Unknown] unknown error`.
///
/// # Safety
/// Calls into the bridge C FFI; safe as long as the bridge module is loaded
/// (which it is for any await path that can reach this helper).
unsafe fn set_bridge_internal_error(message: &str) {
    use crate::bridge::ffi;
    let cls = CString::new("OxPHP\\Async\\AsyncException").unwrap_or_default();
    let msg = CString::new(message).unwrap_or_default();
    ffi::oxphp_bridge_set_async_exception(cls.as_ptr(), msg.as_ptr());
}

/// Break a running async task out of a CPU-bound loop after its awaiter has
/// given up, or after the request that dispatched it has ended without awaiting
/// it. The cancel flag (`cancelled.cancelled`) must already be set: the
/// scheduler loop polls it to unwind a *suspended* fiber, but a busy-looping
/// fiber never returns to that loop. Kicking the worker's `EG(vm_interrupt)`
/// cross-thread breaks it out at the next opcode boundary; the interrupt
/// handler then throws into the matching fiber (per-fiber `cancel_cell`),
/// unwinding it. An unset `worker_interrupt` means no worker has published
/// where to kick the task — it is still queued, still being picked up, or was
/// dropped before it ran — so this is a no-op; so is a kick after that worker
/// has retired its address on the way out.
///
/// # Safety
/// Calls into the C bridge; must run on a PHP thread.
unsafe fn kick_worker_interrupt(cancelled: &CancelShared) {
    if let Some(target) = cancelled.worker_interrupt.get() {
        target.kick();
    }
}

/// `kick_worker_interrupt` for a batch of tasks flagged together, kicking each
/// pool thread once. A kick is taken by whichever fiber the thread is running,
/// and the interrupt handler throws into a fiber whose flag is set at every
/// kick it takes: a second kick that lands after the first has unwound the
/// running task throws again, into the `catch` or `finally` that unwind runs.
///
/// # Safety
/// Same as `kick_worker_interrupt`.
unsafe fn kick_worker_interrupts<'a>(batch: impl IntoIterator<Item = &'a CancelShared>) {
    let mut kicked: Vec<&Arc<crate::php::worker_registry::InterruptTarget>> = Vec::new();
    for cancelled in batch {
        if let Some(target) = cancelled.worker_interrupt.get() {
            if !kicked.iter().any(|k| Arc::ptr_eq(k, target)) {
                target.kick();
                kicked.push(target);
            }
        }
    }
}

/// Strand a still-pending promise whose awaiter has abandoned it — e.g. an
/// `await_all` that bailed out on timeout or a sibling's rejection, leaving the
/// remaining members running on the pool with no one to receive their result.
///
/// Flips the cancel flag (so a suspended fiber unwinds at the next scheduler
/// poll), kicks the running worker out of any CPU-bound loop (Path B), and
/// stashes the receiver so `cleanup_outstanding_promises` drains it at RSHUTDOWN
/// before releasing frozen captures — closing the same use-after-free window
/// `await_race`/`await_any` guard for their stragglers.
///
/// No-op if the id is unknown, already completed, or already stranded (the
/// promise is no longer in `PROMISE_MAP`), so it is safe to call over a range
/// that includes promises already consumed by earlier awaits.
///
/// # Safety
/// Calls into the C bridge (the interrupt kick); must run on a PHP worker thread.
pub unsafe fn strand_and_cancel_promise(id: u64) {
    if let Some((rx, cancelled)) = take_promise(id) {
        cancelled
            .cancelled
            .store(true, std::sync::atomic::Ordering::Release);
        kick_worker_interrupt(&cancelled);
        stash_stranded(id, rx, cancelled);
    }
}

/// Rust-side callback invoked from C when PHP calls `oxphp_async_await()`.
///
/// Blocks on the oneshot receiver until the async result arrives,
/// cleans up frozen/borrowed state, and copies the result into retval.
///
/// Returns: 0 = success (retval populated), -1 = error, -2 = timeout,
/// `OXPHP_FIBER_UNWIND` = the cleanup left a bailout held back (see
/// `bailout_held_back`).
///
/// # Safety
/// Called from C FFI. `retval` must be a valid zval pointer.
pub unsafe extern "C" fn await_dispatch_callback(
    promise_id: i64,
    timeout: f64,
    retval: *mut c_void,
) -> c_int {
    use crate::bridge::ffi;

    let id = promise_id as u64;

    // Fast path: check if result was pre-fetched by the scheduler's poll loop
    // (fiber-aware await resumes after the scheduler detects readiness via await_poll)
    if let Some(mut result) = take_ready_result(id) {
        cleanup_promise(id);
        if bailout_held_back() {
            return ffi::OXPHP_FIBER_UNWIND;
        }

        if result.success {
            if !result.serialized_value.is_null() && result.serialized_value_len > 0 {
                let rc = ffi::oxphp_portable_deserialize(
                    result.serialized_value,
                    result.serialized_value_len,
                    1,
                    retval,
                );
                ffi::oxphp_portable_free(result.serialized_value);
                result.serialized_value = std::ptr::null_mut(); // prevent double-free in Drop
                if rc != 0 {
                    return -1;
                }
            }
            return 0;
        } else {
            // Store exception details in bridge TLS for the C extension
            if let (Some(cls), Some(msg)) = (&result.exception_class, &result.exception_message) {
                let cls_c = CString::new(cls.as_str()).unwrap_or_default();
                let msg_c = CString::new(msg.as_str()).unwrap_or_default();
                ffi::oxphp_bridge_set_async_exception(cls_c.as_ptr(), msg_c.as_ptr());
            }
            return -1;
        }
    }

    // Take promise from map
    let (mut rx, cancelled) = match take_promise(id) {
        Some(p) => p,
        None => {
            set_bridge_internal_error(&format!(
                "unknown or already-awaited promise id {promise_id}"
            ));
            return -1;
        }
    };

    // Borrow rx so it survives a timeout and can be stranded.
    let answered = match ASYNC_TOKIO_HANDLE.get() {
        Some(handle) => match block_on_answer(handle, await_timeout(timeout), &mut rx) {
            Waited::Answered(answered) => answered,
            // The answer can land after `rx` was polled and before the stop
            // was: the task's send comes before its thread counts itself out.
            Waited::PoolStopped => match rx.try_recv() {
                Ok(answer) => Ok(answer),
                Err(_) => {
                    cleanup_promise(id);
                    if bailout_held_back() {
                        return ffi::OXPHP_FIBER_UNWIND;
                    }
                    set_bridge_internal_error(ASYNC_POOL_STOPPED_ERROR);
                    return -1;
                }
            },
            Waited::Refused => {
                store_promise(id, rx, cancelled);
                set_bridge_internal_error(ASYNC_FOREVER_WAIT_REFUSED);
                return -1;
            }
            Waited::TimedOut => {
                // Timeout — signal cancellation so the async worker stops.
                // The cancelled flag tells the worker to stop early (the
                // worker's scheduler loop polls it to unwind a SUSPENDED
                // fiber).
                // Release: pairs with the worker's Acquire load of the
                // cancel flag (scheduler poll and the C interrupt handler).
                cancelled
                    .cancelled
                    .store(true, std::sync::atomic::Ordering::Release);
                // The flag alone reaches only a suspended fiber; a
                // CPU-bound one needs the cross-thread interrupt kick.
                // SAFETY: an await callback, which the bridge calls on the
                // awaiting PHP thread.
                unsafe { kick_worker_interrupt(&cancelled) };
                // The task may still be running. Strand the receiver so
                // the request-end drain waits for it (within its budget)
                // before releasing what the task captured.
                stash_stranded(id, rx, cancelled);
                return -2;
            }
        },
        // No runtime to wait in, and no pool either.
        None => rx.blocking_recv(),
    };
    let mut result = match answered {
        Ok(r) => r,
        Err(_) => {
            // Channel closed — task was dropped
            cleanup_promise(id);
            if bailout_held_back() {
                return ffi::OXPHP_FIBER_UNWIND;
            }
            set_bridge_internal_error("promise channel closed unexpectedly");
            return -1;
        }
    };

    // Cleanup frozen/borrowed state
    cleanup_promise(id);
    if bailout_held_back() {
        return ffi::OXPHP_FIBER_UNWIND;
    }

    // Handle result
    if result.success {
        if !result.serialized_value.is_null() && result.serialized_value_len > 0 {
            // Deserialize the return value on THIS thread's heap (correct emalloc)
            let rc = ffi::oxphp_portable_deserialize(
                result.serialized_value,
                result.serialized_value_len,
                1, // single return value
                retval,
            );
            // Free the serialized buffer (system malloc'd) and null the pointer
            // to prevent double-free in AsyncResult::drop
            ffi::oxphp_portable_free(result.serialized_value);
            result.serialized_value = std::ptr::null_mut();
            if rc != 0 {
                return -1;
            }
        }
        0
    } else {
        // Store exception details in bridge TLS so the C extension can
        // create a proper exception with class/message from the worker.
        if let (Some(cls), Some(msg)) = (&result.exception_class, &result.exception_message) {
            let cls_c = CString::new(cls.as_str()).unwrap_or_default();
            let msg_c = CString::new(msg.as_str()).unwrap_or_default();
            ffi::oxphp_bridge_set_async_exception(cls_c.as_ptr(), msg_c.as_ptr());
        }
        -1
    }
}

/// Rust-side callback invoked from C when PHP calls `oxphp_async_await_race()`.
///
/// Races multiple promise receivers via a `poll_fn` over `&mut rxs[..]`,
/// returning the first to complete. Non-winning receivers are put back into
/// PROMISE_MAP so they can be awaited individually later via
/// `oxphp_async_await()`.
///
/// Returns: 0 = success, -1 = error, -2 = timeout, `OXPHP_FIBER_UNWIND` = the
/// winner's cleanup left a bailout held back (see `bailout_held_back`).
/// On success: `*out_winner_id` is the winning promise ID, `retval` is populated.
///
/// **Timeout behavior**: On timeout, the cancel flag is set on every still-
/// pending promise and the (id, rx, cancelled) tuples are moved into
/// PROMISE_STRANDED. RSHUTDOWN's cleanup callback block_on's each stranded
/// rx (5 s per promise) before unfreezing captures, so workers finish
/// touching the frozen state before it's released. Stranded promises cannot
/// be awaited after timeout — their rxs live only in PROMISE_STRANDED.
///
/// # Safety
/// Called from C FFI. `promise_ids` must point to `count` valid i64 values.
/// `out_winner_id` and `retval` must be valid writable pointers.
pub unsafe extern "C" fn await_race_dispatch_callback(
    promise_ids: *const i64,
    count: u32,
    timeout: f64,
    out_winner_id: *mut i64,
    retval: *mut c_void,
) -> c_int {
    use crate::bridge::ffi;
    use std::future::{poll_fn, Future};
    use std::pin::Pin;
    use std::task::Poll;

    if count == 0 || promise_ids.is_null() {
        return -1;
    }

    // Collect promise IDs from the C array
    let ids: Vec<u64> = (0..count as usize)
        .map(|i| *promise_ids.add(i) as u64)
        .collect();

    // Inside a task fiber, race cooperatively (poll + yield) so the worker
    // is not pinned while several promises are outstanding.
    if ffi::oxphp_bridge_in_fiber() == ffi::OXPHP_IN_FIBER_CAN_PARK {
        return await_race_in_fiber(&ids, timeout, out_winner_id, retval);
    }

    // Take all receivers and cancelled flags from PROMISE_MAP.
    let mut id_map: Vec<u64> = Vec::with_capacity(ids.len());
    let mut cancel_map: Vec<std::sync::Arc<CancelShared>> = Vec::with_capacity(ids.len());
    let mut rxs: Vec<tokio::sync::oneshot::Receiver<AsyncResult>> = Vec::with_capacity(ids.len());

    for &id in &ids {
        match take_promise(id) {
            Some((rx, cancelled)) => {
                id_map.push(id);
                cancel_map.push(cancelled);
                rxs.push(rx);
            }
            None => {
                // Unknown / already-awaited promise id. Restore any
                // receivers we already took and bail with -4. The handler
                // surfaces the offending id via *out_winner_id.
                for (rx, (taken_id, cancelled)) in
                    rxs.into_iter().zip(id_map.iter().zip(cancel_map.iter()))
                {
                    store_promise(*taken_id, rx, cancelled.clone());
                }
                *out_winner_id = id as i64;
                return -4;
            }
        }
    }

    let handle = match ASYNC_TOKIO_HANDLE.get() {
        Some(h) => h,
        None => {
            // No tokio handle — put receivers back and fail
            for (rx, (id, cancelled)) in rxs.into_iter().zip(id_map.iter().zip(cancel_map.iter())) {
                store_promise(*id, rx, cancelled.clone());
            }
            set_bridge_internal_error("async runtime not initialized");
            return -1;
        }
    };

    // Race rxs by polling them through a `&mut [Receiver]` borrow rather
    // than consuming the Vec via `select_all`, so that on a timeout, when
    // the wait drops the race future, `rxs` stays owned by this function
    // and the surviving receivers can be stashed in PROMISE_STRANDED:
    // dropping them with the future would leave RSHUTDOWN unable to wait
    // for the still-running workers before unfreezing captures.
    //
    // oneshot::Receiver<T> is Unpin, so `Pin::new(&mut rxs[i])` is sound.
    let race_result = {
        let race_fut = poll_fn(|cx| {
            for (i, rx) in rxs.iter_mut().enumerate() {
                if let Poll::Ready(res) = Pin::new(rx).poll(cx) {
                    return Poll::Ready((i, res));
                }
            }
            Poll::Pending
        });
        block_on_answer(handle, await_timeout(timeout), race_fut)
    };

    match race_result {
        Waited::Answered((winner_idx, recv_result)) => {
            let winner_id = id_map[winner_idx];

            // Restore non-winning receivers to PROMISE_MAP. Use swap_remove on
            // all three parallel vecs so they stay in lockstep — the winner's
            // slot is filled with the last entry, then the last is popped.
            id_map.swap_remove(winner_idx);
            cancel_map.swap_remove(winner_idx);
            drop(rxs.swap_remove(winner_idx)); // already consumed via poll
            for ((id, cancelled), rx) in id_map.into_iter().zip(cancel_map).zip(rxs) {
                store_promise(id, rx, cancelled);
            }

            // Handle the winning result
            let mut result = match recv_result {
                Ok(r) => r,
                Err(_) => {
                    // Channel closed — task was dropped
                    cleanup_promise(winner_id);
                    set_bridge_internal_error("promise channel closed unexpectedly");
                    return -1;
                }
            };

            // Cleanup the winner's frozen/borrowed state
            cleanup_promise(winner_id);
            if bailout_held_back() {
                return ffi::OXPHP_FIBER_UNWIND;
            }

            if result.success {
                *out_winner_id = winner_id as i64;
                if !result.serialized_value.is_null() && result.serialized_value_len > 0 {
                    let rc = ffi::oxphp_portable_deserialize(
                        result.serialized_value,
                        result.serialized_value_len,
                        1,
                        retval,
                    );
                    ffi::oxphp_portable_free(result.serialized_value);
                    result.serialized_value = std::ptr::null_mut();
                    if rc != 0 {
                        return -1;
                    }
                }
                0
            } else {
                if let (Some(cls), Some(msg)) = (&result.exception_class, &result.exception_message)
                {
                    let cls_c = CString::new(cls.as_str()).unwrap_or_default();
                    let msg_c = CString::new(msg.as_str()).unwrap_or_default();
                    ffi::oxphp_bridge_set_async_exception(cls_c.as_ptr(), msg_c.as_ptr());
                }
                *out_winner_id = winner_id as i64;
                -1
            }
        }
        Waited::PoolStopped => {
            // None of them will settle; left to the request's promise cleanup.
            for ((id, rx), cancelled) in id_map.into_iter().zip(rxs).zip(cancel_map) {
                store_promise(id, rx, cancelled);
            }
            set_bridge_internal_error(ASYNC_POOL_STOPPED_ERROR);
            -1
        }
        Waited::Refused => {
            for ((id, rx), cancelled) in id_map.into_iter().zip(rxs).zip(cancel_map) {
                store_promise(id, rx, cancelled);
            }
            set_bridge_internal_error(ASYNC_FOREVER_WAIT_REFUSED);
            -1
        }
        Waited::TimedOut => {
            // Timeout — the poll_fn future was dropped, releasing its
            // `&mut rxs` borrow. `rxs` itself survived (it's owned here),
            // so we can stash the still-pending (id, rx, cancelled)
            // tuples in PROMISE_STRANDED. RSHUTDOWN's cleanup callback
            // block_on's each stranded rx with a 5 s budget BEFORE
            // unfreezing the matching PROMISE_CLEANUP entry — the
            // worker therefore finishes touching the frozen captures
            // before they're released, closing the UAF window.
            //
            // We also signal cancellation on every cancel flag so the
            // worker observes the request at the next vm_interrupt poll
            // and can return early instead of running to completion.
            //
            // Each stranded worker can extend RSHUTDOWN by up to 5 s
            // (the per-promise block_on budget), or until it stops when its
            // code is not in OPcache shared memory. Tracked via
            // async_tasks_stranded so the stall risk shows up in metrics.
            let stranded_count = rxs.len() as u64;
            for ((id, rx), cancelled) in id_map.into_iter().zip(rxs).zip(cancel_map) {
                // Release: pairs with the worker's Acquire load of the cancel flag.
                cancelled
                    .cancelled
                    .store(true, std::sync::atomic::Ordering::Release);
                // Break any CPU-bound task out of its loop — the flag alone
                // reaches only suspended fibers.
                unsafe { kick_worker_interrupt(&cancelled) };
                stash_stranded(id, rx, cancelled);
            }
            if let Some(m) = get_async_metrics() {
                m.async_tasks_stranded(stranded_count);
            }
            -2
        }
    }
}

/// Per-promise rejection record collected by `await_any_dispatch_callback`.
struct AggregateRejection {
    promise_id: u64,
    exception_class: String,
    message: String,
}

/// Push accumulated rejections into the C-bridge aggregate buffer in input-
/// array position order (mirrors the blocking await_any ordering). Unlike the
/// blocking path this does NOT call `cleanup_promise` — the fiber poll loops
/// already clean up each promise as they record its rejection.
///
/// # Safety
/// Calls into the C bridge; must run on the PHP worker thread.
unsafe fn push_aggregate_rejections(collected: &mut Vec<AggregateRejection>, input_ids: &[u64]) {
    use crate::bridge::ffi;
    let position: std::collections::HashMap<u64, usize> = input_ids
        .iter()
        .enumerate()
        .map(|(i, &id)| (id, i))
        .collect();
    let mut sorted = std::mem::take(collected);
    sorted.sort_by_key(|r| position.get(&r.promise_id).copied().unwrap_or(usize::MAX));
    ffi::oxphp_bridge_aggregate_clear();
    for r in &sorted {
        let cls = CString::new(r.exception_class.as_str()).unwrap_or_default();
        let msg = CString::new(r.message.as_str()).unwrap_or_default();
        ffi::oxphp_bridge_aggregate_push(cls.as_ptr(), msg.as_ptr(), r.promise_id as i64);
    }
}

/// What a fan-out loop should do after yielding its fiber for one scheduler
/// cycle.
enum Yielded {
    /// Resumed normally — keep polling.
    Poll,
    /// Cancelled while yielded. The cancellation exception is in bridge TLS;
    /// the caller aborts with -1.
    Cancelled,
    /// The fiber has to go back to PHP — see `OXPHP_FIBER_UNWIND`. The caller
    /// must return without adding an error of its own and without yielding
    /// again — a fiber being torn down is no longer the current one, so a second
    /// yield would report "outside a fiber" and turn the unwind into a
    /// synthetic error.
    Unwinding,
}

/// Yield the current task fiber for one scheduler cycle.
///
/// # Safety
/// Must run inside an oxphp task fiber (callers guarantee this).
unsafe fn yield_or_cancel() -> Yielded {
    use crate::bridge::ffi;
    match ffi::oxphp_bridge_fiber_yield() {
        ffi::OXPHP_FIBER_UNWIND => Yielded::Unwinding,
        -3 => {
            let cls = CString::new("OxPHP\\Async\\AsyncException").unwrap_or_default();
            let msg = CString::new("Async task cancelled").unwrap_or_default();
            ffi::oxphp_bridge_set_async_exception(cls.as_ptr(), msg.as_ptr());
            Yielded::Cancelled
        }
        0 => {
            // Not in a fiber (should be impossible — caller checked). Abort
            // rather than spin hot.
            set_bridge_internal_error("await fan-out: fiber yield outside a fiber");
            Yielded::Cancelled
        }
        _ => Yielded::Poll,
    }
}

/// Fiber-cooperative `oxphp_async_await_race`: poll the promises
/// non-destructively and suspend the task fiber between scans instead of
/// blocking the worker. The first promise to SETTLE (fulfil or reject) wins;
/// the losers are left untouched in PROMISE_MAP (still awaitable). Return
/// codes match `await_race_dispatch_callback`: 0 success, -1 error (exception
/// in bridge TLS), -2 timeout.
///
/// # Safety
/// `out_winner_id` / `retval` must be valid writable pointers, and the call
/// must run inside an oxphp task fiber.
unsafe fn await_race_in_fiber(
    ids: &[u64],
    timeout: f64,
    out_winner_id: *mut i64,
    retval: *mut c_void,
) -> c_int {
    use crate::bridge::ffi;
    let deadline = await_timeout(timeout).map(|dur| Instant::now() + dur);

    loop {
        for &id in ids {
            if !await_is_ready(id) {
                continue;
            }
            // First to settle wins.
            *out_winner_id = id as i64;
            let mut result = match take_ready_result(id) {
                Some(r) => r,
                None => {
                    set_bridge_internal_error("await_race: winner result missing");
                    return -1;
                }
            };
            cleanup_promise(id);
            if bailout_held_back() {
                return ffi::OXPHP_FIBER_UNWIND;
            }
            if result.success {
                if !result.serialized_value.is_null() && result.serialized_value_len > 0 {
                    let rc = ffi::oxphp_portable_deserialize(
                        result.serialized_value,
                        result.serialized_value_len,
                        1,
                        retval,
                    );
                    ffi::oxphp_portable_free(result.serialized_value);
                    result.serialized_value = std::ptr::null_mut();
                    if rc != 0 {
                        return -1;
                    }
                }
                return 0;
            }
            // Winner rejected — propagate its exception.
            if let (Some(cls), Some(msg)) = (&result.exception_class, &result.exception_message) {
                let cls_c = CString::new(cls.as_str()).unwrap_or_default();
                let msg_c = CString::new(msg.as_str()).unwrap_or_default();
                ffi::oxphp_bridge_set_async_exception(cls_c.as_ptr(), msg_c.as_ptr());
            }
            return -1;
        }

        if let Some(dl) = deadline {
            if Instant::now() >= dl {
                return -2;
            }
        }

        match yield_or_cancel() {
            Yielded::Poll => {}
            Yielded::Cancelled => return -1,
            Yielded::Unwinding => return ffi::OXPHP_FIBER_UNWIND,
        }
    }
}

/// Fiber-cooperative `oxphp_async_await_any`: poll non-destructively and
/// suspend between scans. The first promise to FULFIL wins; rejections
/// accumulate. If every promise rejects, throws `AggregateAsyncException`
/// (returns -3). On timeout, throws `TimeoutException` carrying the partial
/// errors plus the still-pending ids (returns -2). Still-pending promises are
/// left in PROMISE_MAP — awaitable individually, and cleaned up safely at
/// RSHUTDOWN, which waits for their workers before unfreezing captures.
/// Returns `OXPHP_FIBER_UNWIND` when the fiber unwinds, and when a promise's
/// cleanup leaves a bailout held back (see `bailout_held_back`).
///
/// # Safety
/// As `await_race_in_fiber`.
unsafe fn await_any_in_fiber(
    ids: &[u64],
    timeout: f64,
    out_winner_id: *mut i64,
    retval: *mut c_void,
) -> c_int {
    use crate::bridge::ffi;
    let deadline = await_timeout(timeout).map(|dur| Instant::now() + dur);
    let mut collected: Vec<AggregateRejection> = Vec::new();
    let mut remaining: Vec<u64> = ids.to_vec();

    loop {
        let mut i = 0;
        while i < remaining.len() {
            let id = remaining[i];
            if !await_is_ready(id) {
                i += 1;
                continue;
            }
            let mut result = match take_ready_result(id) {
                Some(r) => r,
                None => {
                    set_bridge_internal_error("await_any: result missing");
                    return -1;
                }
            };
            cleanup_promise(id);
            if bailout_held_back() {
                return ffi::OXPHP_FIBER_UNWIND;
            }
            if result.success {
                *out_winner_id = id as i64;
                if !result.serialized_value.is_null() && result.serialized_value_len > 0 {
                    let rc = ffi::oxphp_portable_deserialize(
                        result.serialized_value,
                        result.serialized_value_len,
                        1,
                        retval,
                    );
                    ffi::oxphp_portable_free(result.serialized_value);
                    result.serialized_value = std::ptr::null_mut();
                    if rc != 0 {
                        return -1;
                    }
                }
                return 0;
            }
            // Rejection — record it and drop the promise from the poll set.
            let cls = result
                .exception_class
                .clone()
                .unwrap_or_else(|| "OxPHP\\Async\\AsyncException".to_string());
            let msg = result
                .exception_message
                .clone()
                .unwrap_or_else(|| "promise rejected without message".to_string());
            collected.push(AggregateRejection {
                promise_id: id,
                exception_class: cls,
                message: msg,
            });
            remaining.remove(i); // do not advance i — next element shifts down
        }

        if remaining.is_empty() {
            // Every promise rejected.
            push_aggregate_rejections(&mut collected, ids);
            ffi::oxphp_bridge_aggregate_throw();
            return -3;
        }

        if let Some(dl) = deadline {
            if Instant::now() >= dl {
                push_aggregate_rejections(&mut collected, ids);
                let pending: Vec<i64> = remaining.iter().map(|&id| id as i64).collect();
                ffi::oxphp_bridge_aggregate_throw_timeout(pending.as_ptr(), pending.len() as u32);
                return -2;
            }
        }

        match yield_or_cancel() {
            Yielded::Poll => {}
            Yielded::Cancelled => return -1,
            Yielded::Unwinding => return ffi::OXPHP_FIBER_UNWIND,
        }
    }
}

/// Rust-side callback for `oxphp_async_await_any()`.
///
/// Promise.any semantics:
///   * First FULFILLED promise wins. Remaining still-pending promises are
///     restored to PROMISE_MAP (individually awaitable via `oxphp_async_await`).
///   * If every promise rejects before any fulfills, accumulates errors and
///     throws `OxPHP\Async\AggregateAsyncException` via the aggregate API.
///     Returns -3.
///   * If the timeout expires before a fulfilled winner, accumulates errors
///     that arrived before the deadline plus computes still-pending ids, then
///     throws `OxPHP\Async\TimeoutException` with both fields. Returns -2.
///   * A promise's cleanup that leaves a bailout held back ends the call there
///     with `OXPHP_FIBER_UNWIND`, nothing thrown (see `bailout_held_back`).
///   * Other internal failures return -1.
///
/// # Safety
/// Called from C FFI. `promise_ids` must point to `count` valid i64 values.
/// `out_winner_id` and `retval` must be valid writable pointers.
pub unsafe extern "C" fn await_any_dispatch_callback(
    promise_ids: *const i64,
    count: u32,
    timeout: f64,
    out_winner_id: *mut i64,
    retval: *mut c_void,
) -> c_int {
    use crate::bridge::ffi;
    use std::future::{poll_fn, Future};
    use std::pin::Pin;
    use std::task::Poll;

    if count == 0 || promise_ids.is_null() {
        return -1;
    }

    // Snapshot input ids in input-array order — used later for sorting
    // accumulated rejections back into positional order.
    let input_ids: Vec<u64> = (0..count as usize)
        .map(|i| *promise_ids.add(i) as u64)
        .collect();

    // Inside a task fiber, resolve cooperatively (poll + yield) so the worker
    // is not pinned while waiting for one of several promises to fulfil.
    if ffi::oxphp_bridge_in_fiber() == ffi::OXPHP_IN_FIBER_CAN_PARK {
        return await_any_in_fiber(&input_ids, timeout, out_winner_id, retval);
    }

    // Pull receivers + cancel flags out of PROMISE_MAP.
    let mut id_vec: Vec<u64> = Vec::with_capacity(input_ids.len());
    let mut cancel_vec: Vec<Arc<CancelShared>> = Vec::with_capacity(input_ids.len());
    let mut rxs: Vec<tokio::sync::oneshot::Receiver<AsyncResult>> =
        Vec::with_capacity(input_ids.len());

    for &id in &input_ids {
        match take_promise(id) {
            Some((rx, cancelled)) => {
                id_vec.push(id);
                cancel_vec.push(cancelled);
                rxs.push(rx);
            }
            None => {
                // Unknown / already-awaited promise id. Restore any
                // receivers we already took and bail with -4. The handler
                // surfaces the offending id via *out_winner_id.
                for ((taken_id, rx), cancelled) in id_vec
                    .iter()
                    .copied()
                    .zip(rxs)
                    .zip(cancel_vec.iter().cloned())
                {
                    store_promise(taken_id, rx, cancelled);
                }
                *out_winner_id = id as i64;
                return -4;
            }
        }
    }

    if rxs.is_empty() {
        return -1;
    }

    let handle = match ASYNC_TOKIO_HANDLE.get() {
        Some(h) => h,
        None => {
            // Restore receivers to PROMISE_MAP before failing.
            for ((id, rx), cancelled) in id_vec
                .iter()
                .copied()
                .zip(rxs)
                .zip(cancel_vec.iter().cloned())
            {
                store_promise(id, rx, cancelled);
            }
            set_bridge_internal_error("async runtime not initialized");
            return -1;
        }
    };

    // Race loop. The future borrows `&mut rxs`, `&mut id_vec`, `&mut
    // cancel_vec`, and `&mut collected` rather than owning them — so
    // when the wait drops it on a timeout or the pool's stop, the residue
    // (still-pending promises and accumulated rejections) survives in
    // outer scope. swap_remove inside the loop keeps the three vecs
    // parallel with each rejection consumed.
    let mut collected: Vec<AggregateRejection> = Vec::new();
    let race_fut = async {
        loop {
            if rxs.is_empty() {
                return Err::<(u64, AsyncResult), ()>(());
            }
            let (idx, recv_result) = poll_fn(|cx| {
                for (i, rx) in rxs.iter_mut().enumerate() {
                    if let Poll::Ready(r) = Pin::new(rx).poll(cx) {
                        return Poll::Ready((i, r));
                    }
                }
                Poll::Pending
            })
            .await;
            let id = id_vec.swap_remove(idx);
            drop(rxs.swap_remove(idx));
            let _ = cancel_vec.swap_remove(idx);
            match recv_result {
                Ok(r) if r.success => return Ok((id, r)),
                Ok(r) => {
                    let cls = r
                        .exception_class
                        .clone()
                        .unwrap_or_else(|| "OxPHP\\Async\\AsyncException".to_string());
                    let msg = r
                        .exception_message
                        .clone()
                        .unwrap_or_else(|| "promise rejected without message".to_string());
                    collected.push(AggregateRejection {
                        promise_id: id,
                        exception_class: cls,
                        message: msg,
                    });
                }
                Err(_) => {
                    // Channel closed (worker dropped). Treat as rejection.
                    collected.push(AggregateRejection {
                        promise_id: id,
                        exception_class: "OxPHP\\Async\\AsyncException".to_string(),
                        message: "promise channel closed unexpectedly".to_string(),
                    });
                }
            }
        }
    };

    enum AnyOutcome {
        Winner(u64, AsyncResult),
        AllRejected,
        Timeout,
        PoolStopped,
        Refused,
    }

    let outcome = match block_on_answer(handle, await_timeout(timeout), race_fut) {
        Waited::Answered(Ok((id, r))) => AnyOutcome::Winner(id, r),
        Waited::Answered(Err(())) => AnyOutcome::AllRejected,
        Waited::TimedOut => AnyOutcome::Timeout,
        Waited::PoolStopped => AnyOutcome::PoolStopped,
        Waited::Refused => AnyOutcome::Refused,
    };

    // Push collected rejections in input-array position order into the
    // C-bridge aggregate buffer. Used by both the all-rejected (-3) and
    // timeout (-2) paths. Returns true, with nothing pushed and the rest of
    // the rejected promises left to the request's promise cleanup, when one's
    // cleanup leaves a bailout held back.
    let push_collected_in_position_order =
        |collected: &mut Vec<AggregateRejection>, input_ids: &[u64]| {
            let position: std::collections::HashMap<u64, usize> = input_ids
                .iter()
                .enumerate()
                .map(|(i, &id)| (id, i))
                .collect();
            let mut sorted: Vec<AggregateRejection> = std::mem::take(collected);
            sorted.sort_by_key(|r| position.get(&r.promise_id).copied().unwrap_or(usize::MAX));

            // Free frozen-zval state for each rejected promise. Safe here
            // because a promise only enters `collected` after its rx has
            // resolved — i.e., the worker thread is done touching the
            // captured zvals and the closure's op_array.
            //
            // Pending promises on the timeout (-2) path are intentionally
            // NOT cleaned up here. Their workers are still running on
            // dedicated OS threads and still reading the borrowed/frozen
            // zvals + holding the closure refcount; calling
            // cleanup_promise on them would unfreeze captures (letting
            // PHP free buffers the worker still reads) and release the
            // closure (potentially freeing the op_array mid-execution) —
            // a use-after-free. The timeout branch instead stashes the
            // (id, rx, cancelled) tuples in PROMISE_STRANDED;
            // cleanup_outstanding_promises_callback at RSHUTDOWN
            // block_on's each rx (5 s budget) before unfreezing the
            // matching PROMISE_CLEANUP entry, so cleanup only runs after
            // the worker actually finishes.
            for r in &sorted {
                cleanup_promise(r.promise_id);
                if bailout_held_back() {
                    return true;
                }
            }

            ffi::oxphp_bridge_aggregate_clear();
            for r in &sorted {
                let cls = CString::new(r.exception_class.as_str()).unwrap_or_default();
                let msg = CString::new(r.message.as_str()).unwrap_or_default();
                ffi::oxphp_bridge_aggregate_push(cls.as_ptr(), msg.as_ptr(), r.promise_id as i64);
            }
            false
        };

    match outcome {
        AnyOutcome::Winner(winner_id, mut result) => {
            // Restore non-winner pending receivers to PROMISE_MAP.
            // After race_fut returned with the winner, id_vec/rxs/cancel_vec
            // hold exactly the still-pending non-winner non-rejected entries
            // (race_fut swap_removed both rejected and the winning entry
            // before returning).
            for ((id, rx), cancelled) in id_vec.into_iter().zip(rxs).zip(cancel_vec) {
                store_promise(id, rx, cancelled);
            }
            cleanup_promise(winner_id);
            if bailout_held_back() {
                return ffi::OXPHP_FIBER_UNWIND;
            }
            *out_winner_id = winner_id as i64;
            if !result.serialized_value.is_null() && result.serialized_value_len > 0 {
                let rc = ffi::oxphp_portable_deserialize(
                    result.serialized_value,
                    result.serialized_value_len,
                    1,
                    retval,
                );
                ffi::oxphp_portable_free(result.serialized_value);
                result.serialized_value = std::ptr::null_mut();
                if rc != 0 {
                    return -1;
                }
            }
            0
        }
        AnyOutcome::AllRejected => {
            if push_collected_in_position_order(&mut collected, &input_ids) {
                return ffi::OXPHP_FIBER_UNWIND;
            }
            ffi::oxphp_bridge_aggregate_throw();
            -3
        }
        AnyOutcome::PoolStopped => {
            // As on a winner: the rest are put back, and the rejections
            // collected are left to the request's promise cleanup.
            for ((id, rx), cancelled) in id_vec.into_iter().zip(rxs).zip(cancel_vec) {
                store_promise(id, rx, cancelled);
            }
            set_bridge_internal_error(ASYNC_POOL_STOPPED_ERROR);
            -1
        }
        AnyOutcome::Refused => {
            // As on a stop.
            for ((id, rx), cancelled) in id_vec.into_iter().zip(rxs).zip(cancel_vec) {
                store_promise(id, rx, cancelled);
            }
            set_bridge_internal_error(ASYNC_FOREVER_WAIT_REFUSED);
            -1
        }
        AnyOutcome::Timeout => {
            // Stash (id, rx, cancelled) tuples for every still-pending
            // promise into PROMISE_STRANDED. After the wait dropped
            // race_fut, id_vec/rxs/cancel_vec hold exactly
            // these — race_fut had already swap_removed each promise it
            // managed to record as a rejection. RSHUTDOWN's cleanup
            // callback block_on's each stranded rx (5 s per promise)
            // before unfreezing the matching PROMISE_CLEANUP entry, so
            // workers finish touching the frozen captures before they're
            // released. Each stranded worker can therefore extend
            // RSHUTDOWN by up to 5 s, or until it stops when its code is not
            // in OPcache shared memory — tracked via async_tasks_stranded.
            //
            // We also signal cancellation on every cancel flag so the
            // worker can return early at the next vm_interrupt poll
            // instead of running to completion.
            let pending_ids: Vec<i64> = id_vec.iter().map(|&id| id as i64).collect();
            let stranded_count = pending_ids.len() as u64;
            for ((id, rx), cancelled) in id_vec.into_iter().zip(rxs).zip(cancel_vec) {
                // Release: pairs with the worker's Acquire load of the cancel flag.
                cancelled
                    .cancelled
                    .store(true, std::sync::atomic::Ordering::Release);
                // Break any CPU-bound task out of its loop — the flag alone
                // reaches only suspended fibers.
                unsafe { kick_worker_interrupt(&cancelled) };
                stash_stranded(id, rx, cancelled);
            }

            if let Some(m) = get_async_metrics() {
                m.async_tasks_stranded(stranded_count);
            }

            if push_collected_in_position_order(&mut collected, &input_ids) {
                return ffi::OXPHP_FIBER_UNWIND;
            }
            ffi::oxphp_bridge_aggregate_throw_timeout(
                pending_ids.as_ptr(),
                pending_ids.len() as u32,
            );
            -2
        }
    }
}

/// Release a promise's frozen and borrowed captures: unfreeze frozen zvals,
/// restore borrowed proxy zvals, and drop the closure object reference. Must run
/// on the owning worker thread. Shared by the normal-completion, per-fiber
/// deferred, and RSHUTDOWN drain paths.
unsafe fn run_promise_cleanup(cleanup: &PromiseCleanup) {
    use crate::bridge::ffi;

    for frozen in &cleanup.frozen {
        ffi::oxphp_unfreeze_zval(
            frozen.zval_ptr,
            frozen.orig_refcount,
            frozen.orig_gc_flags,
            frozen.orig_type_flags,
        );
    }
    for borrowed in &cleanup.borrowed {
        let zval_size = ffi::oxphp_zval_size();
        let copy_len = zval_size.min(16);
        std::ptr::copy_nonoverlapping(
            borrowed.original_zval_data.as_ptr(),
            borrowed.proxy_zval_ptr as *mut u8,
            copy_len,
        );
    }
    // Release the closure object reference (prevents op_array from being
    // freed while the async worker holds a pointer to it). The last one
    // releases what the closure captured, and a destructor can run: a bailout
    // in it is held back for the C code this call into Rust returns to, so
    // that the frames between here and there finish.
    if !cleanup.closure_zval.is_null() {
        ffi::oxphp_closure_release_guarded(cleanup.closure_zval);
    }
}

/// Whether the promise cleanup just run left a bailout held back for the
/// plugin stub below to raise: a destructor the closure release ran ended in
/// one (`oxphp_closure_release_guarded`). An await returns
/// `OXPHP_FIBER_UNWIND` at once then, because anything more it did would run
/// between the fatal and its raise: a result written into the call's return
/// value is left there by the bailout, and a worker's heap keeps it until the
/// worker exits; reporting rejections builds exceptions, and looking up their
/// class can run the script's autoloader; another promise's closure release
/// is refused. The promises it has not cleaned up are left to the request's
/// own promise cleanup.
fn bailout_held_back() -> bool {
    // SAFETY: reads a thread-local of the bridge; takes no arguments.
    unsafe { crate::bridge::ffi::oxphp_bridge_deferred_bailout_pending() != 0 }
}

/// Restore frozen and borrowed zvals for a completed/timed-out promise.
unsafe fn cleanup_promise(id: u64) {
    PROMISE_OWNER.with(|m| {
        m.borrow_mut().remove(&id);
    });
    if let Some(cleanup) = take_promise_cleanup(id) {
        run_promise_cleanup(&cleanup);
    }
}

/// RSHUTDOWN callback: clean up any async promises that were dispatched but
/// never awaited by user code.  Thread-wide drain — correct only when no
/// other request shares this thread's promise maps: traditional mode (one
/// request per thread at a time) and final worker-thread teardown.  The
/// worker-mode per-request path uses `cleanup_promises_for_fiber_callback`
/// instead.  Safe to call when the maps are empty (returns immediately).
///
/// # Safety
/// Called from C FFI (RSHUTDOWN).
unsafe extern "C" fn cleanup_outstanding_promises_callback() {
    // On a pool thread this runs once, as the thread exits, and after
    // `oxphp_async_sched_shutdown` has torn down its task fibers. Counted out
    // before the drain below: a task this thread dispatched and is about to
    // wait for may be one no pool thread will run any more, and once every
    // thread has counted itself out the wait ends.
    if is_async_worker() {
        async_pool_thread_stopped();
    }
    let prefetched = take_ready_results(None);
    if !prefetched.is_empty() {
        tracing::debug!(
            count = prefetched.len(),
            "Discarded async results an unwound await never took"
        );
    }
    let ids = outstanding_promise_ids();
    // Forget all ownership records — including stale ones for fully-consumed
    // promises. Nothing outlives a thread-wide drain.
    PROMISE_OWNER.with(|m| m.borrow_mut().clear());
    if !ids.is_empty() {
        tracing::warn!(count = ids.len(), "Cleaning up non-awaited async promises");
        drain_promises(&ids);
    }
    // Flush promises deferred by the per-fiber path that were not yet polled to
    // completion before this thread began tearing down (blocking is fine here —
    // the thread is exiting and nothing else shares it).
    flush_deferred_drains();
    // Last, as in `cleanup_promises_for_fiber_callback`, though here only for
    // symmetry: `php_request_shutdown` has cleared the executing frame before
    // any RSHUTDOWN, so releasing a pool skips its `$destroy`.
    drop(prefetched);
}

/// Whether `fiber_id` has promises its per-fiber cleanup would find: the
/// scheduler's finalize opens a window around that cleanup only then.
/// Called on the thread that owns them.
extern "C" fn fiber_owns_promises_callback(fiber_id: u64) -> bool {
    PROMISE_OWNER.with(|m| m.borrow().values().any(|&owner| owner == fiber_id))
}

/// Per-fiber callback: clean up promises owned by the fiber that just
/// completed, leaving sibling fibers' live promises alone. Called via the bridge
/// from a worker-mode request fiber's end, inside that fiber (and again from the
/// scheduler's finalize, for a fiber that never reached its end), and from an
/// async pool thread's release of a task that has ended.
///
/// # Safety
/// Called from C FFI on the owning worker thread.
unsafe extern "C" fn cleanup_promises_for_fiber_callback(fiber_id: u64) {
    // Collect and forget this fiber's ownership records in one pass.
    let owned: Vec<u64> = PROMISE_OWNER.with(|m| {
        let mut ids = Vec::new();
        m.borrow_mut().retain(|&id, &mut owner| {
            if owner == fiber_id {
                ids.push(id);
                false
            } else {
                true
            }
        });
        ids
    });
    if owned.is_empty() {
        return;
    }
    let prefetched = take_ready_results(Some(&owned));
    if !prefetched.is_empty() {
        tracing::debug!(
            count = prefetched.len(),
            fiber_id,
            "Discarded async results an unwound await never took"
        );
    }
    // Keep only ids still present in a promise map — a record whose promise
    // was fully consumed carries nothing to drain.
    let live: Vec<u64> = owned
        .into_iter()
        .filter(|id| {
            PROMISE_MAP.with(|m| m.borrow().contains_key(id))
                || PROMISE_CLEANUP.with(|m| m.borrow().contains_key(id))
                || PROMISE_STRANDED.with(|m| m.borrow().contains_key(id))
        })
        .collect();
    if !live.is_empty() {
        tracing::warn!(
            count = live.len(),
            fiber_id,
            "Deferring cleanup of non-awaited async promises"
        );
        // Defer instead of block_on'ing on the worker thread: the request's end
        // returns immediately and the scheduler tick reclaims each promise once
        // its task settles. Worker mode keeps the request heap alive across
        // handlers, so the unfreeze can safely happen after the response is
        // sent. On a pool thread
        // the task's own children can run on this thread, so blocking here would
        // wait on a task that cannot run.
        let flagged: Vec<Arc<CancelShared>> = live
            .into_iter()
            .filter_map(|id| defer_promise_drain(id, fiber_id))
            .collect();
        // The flag alone reaches only a suspended fiber; a CPU-bound one needs
        // the cross-thread interrupt kick — sent once all of them are flagged.
        kick_worker_interrupts(flagged.iter().map(Arc::as_ref));
    }
    // Last, so PHP code a `keepalive` runs as it goes cannot skip the drains.
    drop(prefetched);
}

/// Cancel and drain a batch of promises: signal cancellation to all of them,
/// wait for each worker to acknowledge (5 s budget per promise, unless
/// `drain_budget_releases` refuses), then release frozen and borrowed
/// captures. Blocking — reserved for the RSHUTDOWN / worker-teardown drain-all
/// path, where the thread is exiting and no scheduler shares it. The
/// worker-mode per-request path defers instead (see `defer_promise_drain`).
///
/// Every flag is set before the first kick, and every task is kicked before the
/// first wait. With one pool thread running a CPU-bound task and the next one
/// queued behind it, waiting on either before the other is cancelled fails both
/// ways round: a wait on the queued one sits behind the running one until the
/// budget runs out, and a wait on the running one lets the thread pick up the
/// queued one before its flag is set, so it starts running — and runs on
/// uncancelled if its kick arrives before the thread has published where to
/// send it (see `kick_worker_interrupt`).
///
/// A promise whose flag is already set is not kicked again: an await that gave
/// up on it set the flag and sent its kick then, and the task may by now be
/// running the `catch` or `finally` that cancellation unwound into (see
/// `kick_worker_interrupts`). That kick interrupted the task only if its worker
/// had already published where to send it and was running the task at that
/// moment. A task still being picked up starts with its flag set and no kick
/// pending, so a CPU-bound one runs on until it next suspends (see
/// `kick_worker_interrupt`).
unsafe fn drain_promises(ids: &[u64]) {
    // Receivers can live in either PROMISE_MAP (never-awaited) or
    // PROMISE_STRANDED (an awaiter gave up on them). Drain both before
    // unfreezing — the rx must complete (or hit the 5 s budget, where
    // `drain_budget_releases` allows) before the
    // matching PROMISE_CLEANUP entry releases frozen captures, otherwise the
    // still-running worker observes freed memory.
    let mut flagged: Vec<Arc<CancelShared>> = Vec::new();
    let entries: Vec<(u64, Option<PromiseEntry>)> = ids
        .iter()
        .map(|&id| {
            let entry = take_promise(id).or_else(|| take_stranded(id));
            if let Some((_, cancelled)) = &entry {
                // Release pairs with the worker's Acquire load of the cancel flag.
                if !cancelled
                    .cancelled
                    .swap(true, std::sync::atomic::Ordering::Release)
                {
                    flagged.push(Arc::clone(cancelled));
                }
            }
            (id, entry)
        })
        .collect();
    // The flag alone reaches only a suspended fiber; a CPU-bound one needs the
    // cross-thread interrupt kick.
    kick_worker_interrupts(flagged.iter().map(Arc::as_ref));
    for (id, entry) in entries {
        let cleanup = take_promise_cleanup(id);
        if let Some((rx, _)) = entry {
            wait_for_cancelled_task(
                id,
                rx,
                Some(std::time::Duration::from_secs(5)),
                cleanup.as_ref(),
            );
        }
        if let Some(cleanup) = cleanup {
            run_promise_cleanup(&cleanup);
        }
    }
}

/// Block until a cancelled task answers, for at most `budget` — or, when
/// `drain_budget_releases` refuses to let go once it has run out, until the
/// task answers. `None` waits for the answer outright (a deferred drain whose
/// budget has already run out). Either wait ends as soon as the pool has
/// stopped (see `ASYNC_POOL_STOPPED`): no task is running then and none will
/// start, so an answer still missing never comes. That is checked before the
/// timer, which a drain run after the runtime has shut down must not poll.
/// Without a Tokio handle there is nothing to wait with, and `rx` is dropped.
fn wait_for_cancelled_task(
    id: u64,
    mut rx: tokio::sync::oneshot::Receiver<AsyncResult>,
    budget: Option<std::time::Duration>,
    cleanup: Option<&PromiseCleanup>,
) {
    let Some(handle) = ASYNC_TOKIO_HANDLE.get() else {
        return;
    };
    let mut stopped = ASYNC_POOL_STOPPED.subscribe();
    if let Some(budget) = budget {
        let settled = handle.block_on(async {
            tokio::select! {
                biased;
                _ = stopped.wait_for(|stopped| *stopped) => true,
                answer = tokio::time::timeout(budget, &mut rx) => answer.is_ok(),
            }
        });
        if settled || drain_budget_releases(id, cleanup) {
            return;
        }
    }
    handle.block_on(async {
        tokio::select! {
            biased;
            _ = stopped.wait_for(|stopped| *stopped) => {}
            _ = rx => {}
        }
    });
}

/// Whether the drain of a cancelled task that has not answered within its budget
/// may release what the task holds. Not when the task's code lives in request
/// memory rather than in OPcache's shared memory: the closure this request
/// holds is what keeps code it compiled or loaded alive, and releasing it lets
/// the code be freed — at once when that closure was its last user, or when the
/// request ends — while the task may still be running it. Every caller then waits for
/// the task however long it runs, so this is where the wait is logged, once per
/// task.
fn drain_budget_releases(id: u64, cleanup: Option<&PromiseCleanup>) -> bool {
    if !cleanup.is_some_and(|c| c.code_in_request_memory) {
        return true;
    }
    tracing::warn!(
        promise_id = id,
        "Async task still running past the drain budget; waiting for it to stop, \
         since its code is not in OPcache shared memory and releasing it now \
         could free code the task is still running"
    );
    false
}

/// Move a finished fiber's orphaned promise into the deferred-drain list:
/// signal cancellation, then hand its receiver and cleanup to the scheduler
/// tick, which releases the captures once the task settles. Non-blocking —
/// unlike `drain_promises`, it never `block_on`s the worker thread.
///
/// If the receiver was already consumed (only a cleanup record remains) there
/// is nothing to wait on, so the cleanup runs immediately — no ordering hazard.
/// Nor is there for a task no async worker has started: it will never run, so
/// its cleanup runs now too, and its answer is not waited for.
///
/// Returns the cancel state of a promise it flagged, for the caller to kick
/// once every promise in the batch is flagged; `None` for one an await had
/// flagged and kicked already (see `drain_promises`).
unsafe fn defer_promise_drain(id: u64, owner: u64) -> Option<Arc<CancelShared>> {
    match take_promise(id).or_else(|| take_stranded(id)) {
        Some((rx, cancelled)) => {
            // SeqCst, and the flag before `started`: see `CancelShared::started`.
            let newly_flagged = !cancelled
                .cancelled
                .swap(true, std::sync::atomic::Ordering::SeqCst);
            let cleanup = take_promise_cleanup(id);
            if !cancelled.started.load(std::sync::atomic::Ordering::SeqCst) {
                if let Some(cleanup) = cleanup {
                    run_promise_cleanup(&cleanup);
                }
                return None;
            }
            DEFERRED_DRAIN.with(|d| {
                d.borrow_mut().push(DeferredDrain {
                    id,
                    owner,
                    rx,
                    cleanup,
                    deadline: Some(Instant::now() + std::time::Duration::from_secs(5)),
                });
            });
            newly_flagged.then_some(cancelled)
        }
        None => {
            if let Some(cleanup) = take_promise_cleanup(id) {
                run_promise_cleanup(&cleanup);
            }
            None
        }
    }
}

/// Scheduler-tick callback (worker mode, and an async pool thread's task
/// scheduler): release each deferred promise whose task has settled or whose
/// 5 s budget has elapsed, unless
/// `drain_budget_releases` refuses — such an entry then waits for its task
/// with no deadline. Non-blocking — ready entries and the results received for
/// them are taken out under the borrow, then their captures are released and
/// the results dropped after the borrow is dropped: a result can hold the last
/// reference to a `Shared\Pool`, whose teardown runs `$destroy`.
///
/// # Safety
/// Called from C FFI on the thread that owns the list.
unsafe extern "C" fn poll_deferred_drains_callback() {
    use tokio::sync::oneshot::error::TryRecvError;

    let now = Instant::now();
    let mut results: Vec<AsyncResult> = Vec::new();
    let ready: Vec<DeferredDrain> = DEFERRED_DRAIN.with(|d| {
        let mut list = d.borrow_mut();
        let mut out = Vec::new();
        let mut i = 0;
        while i < list.len() {
            let settled = match list[i].rx.try_recv() {
                Ok(result) => {
                    results.push(result);
                    true
                }
                Err(TryRecvError::Closed) => true,
                Err(TryRecvError::Empty) => match list[i].deadline {
                    // Nothing is left to wait for once the pool has stopped.
                    _ if async_pool_stopped() => true,
                    Some(deadline) if now >= deadline => {
                        let entry = &mut list[i];
                        let releases = drain_budget_releases(entry.id, entry.cleanup.as_ref());
                        if !releases {
                            entry.deadline = None;
                        }
                        releases
                    }
                    _ => false,
                },
            };
            if settled {
                out.push(list.swap_remove(i));
            } else {
                i += 1;
            }
        }
        out
    });
    for entry in &ready {
        if let Some(cleanup) = &entry.cleanup {
            run_promise_cleanup(cleanup);
        }
    }
    drop(results);
}

/// Scheduler-loop predicate: non-zero while any deferred promise drain is still
/// pending, so a worker keeps ticking (and reclaiming them) instead of blocking
/// in `worker_wait`, and an async pool thread's tick polls them.
///
/// # Safety
/// Called from C FFI on the thread that owns the list.
unsafe extern "C" fn has_deferred_drains_callback() -> c_int {
    c_int::from(deferred_drains_pending())
}

/// Whether this thread has deferred promise drains still pending. An async pool
/// thread keeps ticking while it has: they are polled only by its tick.
pub(crate) fn deferred_drains_pending() -> bool {
    DEFERRED_DRAIN.with(|d| !d.borrow().is_empty())
}

/// Whether an async pool thread's driver must go on holding the result of the
/// ended task `owner`: a task it dispatched and did not await still runs, with
/// its code in request memory. The request whose memory holds that code may
/// free it once it has the answer it awaits — an answer that is `owner`'s or
/// waits for it.
pub(crate) fn orphans_hold_result(owner: u64) -> bool {
    DEFERRED_DRAIN.with(|d| {
        d.borrow().iter().any(|entry| {
            entry.owner == owner
                && entry
                    .cleanup
                    .as_ref()
                    .is_some_and(|c| c.code_in_request_memory)
        })
    })
}

/// Blocking teardown flush of the deferred-drain list (RSHUTDOWN / worker
/// teardown): block on each remaining rx (bounded by what is left of its own
/// 5 s budget, unless `drain_budget_releases` refuses) before releasing its
/// captures. Safe to block here — the thread is exiting and no scheduler
/// shares it.
unsafe fn flush_deferred_drains() {
    let pending: Vec<DeferredDrain> = DEFERRED_DRAIN.with(|d| d.borrow_mut().drain(..).collect());
    for entry in pending {
        let remaining = entry
            .deadline
            .map(|deadline| deadline.saturating_duration_since(Instant::now()));
        wait_for_cancelled_task(entry.id, entry.rx, remaining, entry.cleanup.as_ref());
        if let Some(cleanup) = &entry.cleanup {
            run_promise_cleanup(cleanup);
        }
    }
}

/// Register all fiber scheduler callbacks with the C bridge.
/// Called once from main.rs before PHP workers start.
///
/// Registers: try_recv, prepare_request, timer service, await poll, fiber ctx save/restore.
pub fn register_fiber_callbacks() {
    unsafe {
        // Non-blocking channel receive + request preparation
        crate::bridge::ffi::oxphp_bridge_set_fiber_callbacks(
            Some(worker_try_recv_callback),
            Some(prepare_received_request_callback),
        );

        // Timer service for oxphp_sleep/oxphp_usleep
        crate::bridge::ffi::oxphp_bridge_set_timer_callbacks(
            Some(crate::php::fiber::timer_register_callback),
            Some(crate::php::fiber::timer_poll_callback),
            Some(crate::php::fiber::timer_remove_callback),
        );

        // Non-blocking drain of finished fibers' orphaned promises (worker mode)
        crate::bridge::ffi::oxphp_bridge_set_deferred_drain_callbacks(
            Some(poll_deferred_drains_callback),
            Some(has_deferred_drains_callback),
        );

        // Non-blocking await poll for fiber-aware oxphp_async_await
        crate::bridge::ffi::oxphp_bridge_set_await_poll(Some(await_poll_callback));

        // Per-fiber TLS save/restore/drop
        crate::bridge::ffi::oxphp_bridge_set_fiber_ctx_callbacks(
            Some(crate::php::fiber::fiber_save_ctx_callback),
            Some(crate::php::fiber::fiber_restore_ctx_callback),
            Some(crate::php::fiber::fiber_drop_ctx_callback),
        );
    }
}

/// Register the async dispatch callbacks with the C bridge.
///
/// This must be called after the async pool is started and before PHP workers
/// begin processing requests. It wires up the Rust dispatch functions so the
/// C extension's `oxphp_async()` and `oxphp_async_await()` can call into Rust.
pub fn register_async_callbacks() {
    // SAFETY: each setter only stores the pointer, and takes the signature the
    // bridge calls it with.
    unsafe {
        crate::bridge::ffi::oxphp_bridge_set_async_dispatch(Some(async_dispatch_callback));
        crate::bridge::ffi::oxphp_bridge_set_await_dispatch(Some(await_dispatch_callback));
        crate::bridge::ffi::oxphp_bridge_set_await_race_dispatch(Some(
            await_race_dispatch_callback,
        ));
        crate::bridge::ffi::oxphp_bridge_set_await_any_dispatch(Some(await_any_dispatch_callback));
        crate::bridge::ffi::oxphp_bridge_set_cleanup_promises(Some(
            cleanup_outstanding_promises_callback,
        ));
        crate::bridge::ffi::oxphp_bridge_set_cleanup_promises_for_fiber(Some(
            cleanup_promises_for_fiber_callback,
        ));
        crate::bridge::ffi::oxphp_bridge_set_fiber_owns_promises(Some(
            fiber_owns_promises_callback,
        ));
    }
}

// ─── HTTP Object API: Bridge callbacks for lazy request data access ───

/// Helper macro for bridge callbacks that return a string field from RequestData.
macro_rules! req_str_callback {
    ($name:ident, $field:ident) => {
        unsafe extern "C" fn $name(out_len: *mut usize) -> *const c_char {
            REQUEST_DATA.with(|rd| {
                let data = rd.borrow();
                if !data.active {
                    *out_len = 0;
                    return std::ptr::null();
                }
                *out_len = data.$field.len();
                data.$field.as_ptr() as *const c_char
            })
        }
    };
}

req_str_callback!(req_method_cb, method_str);
req_str_callback!(req_path_cb, path_str);
req_str_callback!(req_full_uri_cb, full_uri_str);
req_str_callback!(req_scheme_cb, scheme_str);
req_str_callback!(req_host_cb, host_str);
req_str_callback!(req_query_string_cb, query_string_raw);
req_str_callback!(req_ip_cb, remote_addr_str);
req_str_callback!(req_protocol_version_cb, protocol_version_str);
req_str_callback!(req_script_name_cb, script_name_str);
req_str_callback!(req_script_filename_cb, script_filename_str);
req_str_callback!(req_trace_id_cb, trace_id_str);
req_str_callback!(req_span_id_cb, span_id_str);
req_str_callback!(req_parent_span_id_cb, parent_span_id_str);
req_str_callback!(req_traceparent_cb, traceparent_str);

/// Like `req_str_callback!`, for a field the request may not have: NULL
/// unless `$present` is set, so an empty value still reads as present.
macro_rules! req_opt_str_callback {
    ($name:ident, $field:ident, $present:ident) => {
        unsafe extern "C" fn $name(out_len: *mut usize) -> *const c_char {
            REQUEST_DATA.with(|rd| {
                let data = rd.borrow();
                if !data.active || !data.$present {
                    *out_len = 0;
                    return std::ptr::null();
                }
                let (ptr, len) = value_ptr(data.$field.as_bytes());
                *out_len = len;
                ptr
            })
        }
    };
}

req_opt_str_callback!(req_path_info_cb, path_info_str, has_path_info);
req_opt_str_callback!(req_denied_pattern_cb, denied_pattern_str, denied);

unsafe extern "C" fn req_remote_port_cb() -> u16 {
    REQUEST_DATA.with(|rd| {
        let data = rd.borrow();
        if data.active {
            data.remote_port
        } else {
            0
        }
    })
}

unsafe extern "C" fn req_port_cb() -> u16 {
    REQUEST_DATA.with(|rd| {
        let data = rd.borrow();
        if !data.active {
            return 0;
        }
        data.port_val
    })
}

unsafe extern "C" fn req_start_time_cb() -> f64 {
    // ctx.request_time is the single source of truth: when a worker took the
    // request the thread is serving, not when it arrived — a wait in the queue
    // is not in it. No REQUEST_DATA borrow needed.
    //
    // It reads 0.0 once a request has ended — worker_send_callback,
    // RequestDataGuard::drop and the worker boot reset each put it back — but
    // do not read that as "no request exists". Under worker multiplexing a
    // suspended fiber is a live request, and resuming one re-installs its own
    // time here, where it then stands for as long as that fiber stays parked.
    // PHP the worker runs outside any request in that window — a deferred
    // promise drain, a destructor reached by GC — therefore sees the parked
    // request's time rather than 0.0.
    bindings::oxphp_bridge_get_request_time()
}

unsafe extern "C" fn req_is_secure_cb() -> c_int {
    REQUEST_DATA.with(|rd| if rd.borrow().is_secure { 1 } else { 0 })
}

unsafe extern "C" fn req_content_type_cb(out_len: *mut usize) -> *const c_char {
    REQUEST_DATA.with(|rd| {
        let data = rd.borrow();
        if !data.active {
            *out_len = 0;
            return std::ptr::null();
        }
        // Find content-type in headers_raw
        for (k, v) in data.headers_raw.iter() {
            if k == b"content-type" {
                *out_len = v.len();
                return v.as_ptr() as *const c_char;
            }
        }
        *out_len = 0;
        std::ptr::null()
    })
}

unsafe extern "C" fn req_header_cb(
    name: *const c_char,
    name_len: usize,
    out_len: *mut usize,
) -> *const c_char {
    REQUEST_DATA.with(|rd| {
        let data = rd.borrow();
        if !data.active {
            *out_len = 0;
            return std::ptr::null();
        }
        let key = std::slice::from_raw_parts(name as *const u8, name_len);
        for (k, v) in data.headers_raw.iter() {
            if k.eq_ignore_ascii_case(key) {
                *out_len = v.len();
                return v.as_ptr() as *const c_char;
            }
        }
        *out_len = 0;
        std::ptr::null()
    })
}

unsafe extern "C" fn req_cookie_cb(
    name: *const c_char,
    name_len: usize,
    out_len: *mut usize,
) -> *const c_char {
    REQUEST_DATA.with(|rd| {
        let data = rd.borrow();
        if !data.active {
            *out_len = 0;
            return std::ptr::null();
        }
        // Compared as bytes: a PHP caller may pass any byte string as the
        // name, so validating it as UTF-8 would be a lie either way.
        let key = std::slice::from_raw_parts(name as *const u8, name_len);
        for (k, v) in data.cookies_parsed.iter() {
            if k == key {
                let (ptr, len) = value_ptr(v);
                *out_len = len;
                return ptr;
            }
        }
        *out_len = 0;
        std::ptr::null()
    })
}

type PairsCb = unsafe extern "C" fn(*const c_char, usize, *const c_char, usize, *mut c_void);

/// Hand every pair of a request-data list to `cb`, with the `REQUEST_DATA`
/// borrow already released.
///
/// `cb` builds a PHP array, so it allocates on the Zend heap for every entry
/// and, up to PHP 8.4.26 / 8.5.11, can longjmp out of this frame on a fatal
/// raised by one of those allocations — see
/// `oxphp_register_server_variables` for why no borrow guard may be alive
/// across that. `project` runs under the borrow and hands back only the list's
/// buffers by address, which stay put for the walk for the reason given there.
unsafe fn visit_request_pairs(
    project: impl FnOnce(&RequestData) -> RawPairs,
    cb: PairsCb,
    user_data: *mut c_void,
) {
    let Some(pairs) = REQUEST_DATA.with(|rd| {
        let data = rd.borrow();
        data.active.then(|| project(&data))
    }) else {
        return;
    };

    // SAFETY: the buffers are left alone for the length of the walk, as above.
    for (k, v) in pairs.iter() {
        let (key_ptr, key_len) = value_ptr(k);
        let (val_ptr, val_len) = value_ptr(v);
        cb(key_ptr, key_len, val_ptr, val_len, user_data);
    }
}

unsafe extern "C" fn req_headers_all_cb(cb: PairsCb, user_data: *mut c_void) {
    visit_request_pairs(|data| data.headers_raw.as_raw(), cb, user_data);
}

unsafe extern "C" fn req_cookies_all_cb(cb: PairsCb, user_data: *mut c_void) {
    visit_request_pairs(|data| data.cookies_parsed.as_raw(), cb, user_data);
}

unsafe extern "C" fn req_body_cb(out_len: *mut usize) -> *const u8 {
    REQUEST_DATA.with(|rd| {
        let data = rd.borrow();
        if !data.active || data.body.is_empty() {
            *out_len = 0;
            return std::ptr::null();
        }
        *out_len = data.body.len();
        data.body.as_ptr()
    })
}

unsafe extern "C" fn req_seq_cb() -> u64 {
    REQUEST_DATA.with(|rd| {
        let data = rd.borrow();
        if data.active {
            data.seq
        } else {
            0
        }
    })
}

/// How many cookies a request's object API holds: PHP's `max_input_vars`,
/// which limits `$_COOKIE` (PHP 8.4.27, 8.5.12). Holds PHP's default until
/// [`read_max_input_vars`] has run.
static MAX_INPUT_VARS: AtomicUsize = AtomicUsize::new(1000);

/// Take the limit from PHP, once, after `php_module_startup()`.
///
/// One read serves the whole process. The setting is `PHP_INI_SYSTEM|PHP_INI_PERDIR`
/// (PHP 8.4.27, 8.5.12), so `ini_set()` cannot change it, and this SAPI activates
/// no per-directory sections. Tests fill a request with no PHP started, so a read
/// per request would have nothing to read there.
///
/// # Safety
/// Must be called from the thread that ran `php_module_startup()`, after it
/// returned: `PG()` reads through the calling thread's TSRM storage, which does
/// not exist before `php_tsrm_startup()` or on a thread without TSRM resources.
pub unsafe fn read_max_input_vars() {
    // SAFETY: by this function's contract this is the thread that ran
    // `php_module_startup()`, so it has TSRM resources and PHP's parsed value of
    // the setting.
    let limit = unsafe { bindings::oxphp_bridge_max_input_vars() };
    MAX_INPUT_VARS.store(limit, Ordering::Relaxed);
}

/// Hand `oxphp_server_info()` the document root `$_SERVER['DOCUMENT_ROOT']`
/// carries. Call once, before PHP threads start: the bridge reads it without
/// synchronisation.
pub fn publish_document_root(root: &std::path::Path) {
    let root = root.to_string_lossy();
    // SAFETY: `root` is valid for `root.len()` bytes for the call, and the
    // bridge copies them; no PHP thread exists yet to read the slot.
    unsafe { bindings::oxphp_bridge_set_document_root(root.as_ptr().cast(), root.len()) };
}

/// Register all request accessor callbacks with the bridge.
/// Must be called once at startup before any request processing.
pub fn register_request_accessors() {
    // SAFETY: the setter only stores the pointers; each is an `extern "C"` fn
    // whose type is the one its slot declares in `bindings/common.rs`, matching
    // `ext/bridge/oxphp_bridge.h`.
    unsafe {
        bindings::oxphp_bridge_set_request_accessors(
            Some(req_method_cb),
            Some(req_path_cb),
            Some(req_full_uri_cb),
            Some(req_scheme_cb),
            Some(req_host_cb),
            Some(req_port_cb),
            Some(req_query_string_cb),
            Some(req_header_cb),
            Some(req_cookie_cb),
            Some(req_ip_cb),
            Some(req_protocol_version_cb),
            Some(req_start_time_cb),
            Some(req_is_secure_cb),
            Some(req_content_type_cb),
            Some(req_headers_all_cb),
            Some(req_cookies_all_cb),
            Some(req_body_cb),
            Some(req_seq_cb),
            Some(req_script_name_cb),
            Some(req_script_filename_cb),
            Some(req_path_info_cb),
            Some(req_remote_port_cb),
            Some(req_denied_pattern_cb),
            Some(req_trace_id_cb),
            Some(req_span_id_cb),
            Some(req_parent_span_id_cb),
            Some(req_traceparent_cb),
        );
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parse_raw_headers_leaves_out_what_http_cannot_carry() {
        let mut raw = PackedPairs::default();
        raw.push(b"X-Powered-By", b"PHP");
        raw.push(b"Set-Cookie", b"a=1");
        raw.push(b"bad name", b"dropped");
        raw.push(b"X-Bad-Value", b"line\nbreak");
        raw.push(b"Set-Cookie", b"b=2");

        let headers = parse_raw_headers(&raw).unwrap();

        assert_eq!(headers.len(), 3);
        assert_eq!(headers["x-powered-by"], "PHP");
        let cookies: Vec<_> = headers.get_all("set-cookie").iter().collect();
        assert_eq!(cookies, ["a=1", "b=2"]);
    }

    fn header_names(count: usize) -> PackedPairs {
        let mut raw = PackedPairs::default();
        for i in 0..count {
            raw.push(format!("x-h{i}").as_bytes(), b"v");
        }
        raw
    }

    #[test]
    fn parse_raw_headers_refuses_past_the_name_limit_and_not_at_it() {
        let limit = crate::types::MAX_SCRIPT_HEADER_NAMES;

        let mut at_limit = header_names(limit - 1);
        // Repeats of a name already there are not new names.
        for _ in 0..1000 {
            at_limit.push(b"set-cookie", b"a=1");
        }
        at_limit.push(b"x-h0", b"again");
        assert_eq!(
            parse_raw_headers(&at_limit).map(|h| h.keys_len()),
            Some(limit)
        );

        assert!(parse_raw_headers(&header_names(limit + 1)).is_none());
        assert!(parse_raw_headers(&header_names(40_000)).is_none());
    }

    /// What the response handlers and plugins add after the script goes into a
    /// map that took as many names as a script may set.
    #[test]
    fn a_script_past_the_name_limit_is_answered_500_with_room_for_the_handlers() {
        RESPONSE.with(|r| r.borrow_mut().headers = header_names(30_000));

        let (_, mut headers, status, _, _) = take_response();

        assert_eq!(status, 500);
        for name in [
            "server",
            "date",
            "x-request-id",
            "vary",
            "etag",
            "retry-after",
        ] {
            headers.insert(HeaderName::from_static(name), HeaderValue::from_static("v"));
        }
        let mut most = parse_raw_headers(&header_names(crate::types::MAX_SCRIPT_HEADER_NAMES))
            .expect("at the limit");
        for i in 0..1000 {
            let name = HeaderName::from_bytes(format!("x-added-{i}").as_bytes()).unwrap();
            most.insert(name, HeaderValue::from_static("v"));
        }
    }

    #[test]
    fn error_type_str_known_types() {
        assert_eq!(error_type_str(1), ("error", "E_ERROR"));
        assert_eq!(error_type_str(2), ("warn", "E_WARNING"));
        assert_eq!(error_type_str(4), ("error", "E_PARSE"));
        assert_eq!(error_type_str(8), ("info", "E_NOTICE"));
        assert_eq!(error_type_str(16), ("error", "E_CORE_ERROR"));
        assert_eq!(error_type_str(32), ("warn", "E_CORE_WARNING"));
        assert_eq!(error_type_str(64), ("error", "E_COMPILE_ERROR"));
        assert_eq!(error_type_str(128), ("warn", "E_COMPILE_WARNING"));
        assert_eq!(error_type_str(256), ("error", "E_USER_ERROR"));
        assert_eq!(error_type_str(512), ("warn", "E_USER_WARNING"));
        assert_eq!(error_type_str(1024), ("info", "E_USER_NOTICE"));
        assert_eq!(error_type_str(2048), ("info", "E_STRICT"));
        assert_eq!(error_type_str(4096), ("error", "E_RECOVERABLE_ERROR"));
        assert_eq!(error_type_str(8192), ("info", "E_DEPRECATED"));
        assert_eq!(error_type_str(16384), ("info", "E_USER_DEPRECATED"));
    }

    #[test]
    fn error_type_str_unknown() {
        assert_eq!(error_type_str(0), ("warn", "E_UNKNOWN"));
        assert_eq!(error_type_str(-1), ("warn", "E_UNKNOWN"));
        assert_eq!(error_type_str(99999), ("warn", "E_UNKNOWN"));
    }

    #[test]
    fn error_type_str_bitmask_high_bits() {
        // PHP uncaught exceptions may set high bits (e.g. 0x1000001 = E_ERROR with flag)
        assert_eq!(error_type_str(0x1000001), ("error", "E_ERROR"));
        assert_eq!(error_type_str(0x1000002), ("warn", "E_WARNING"));
    }

    // Serializes tests that mutate the global mock cancel-reason pointer so
    // they don't observe each other's setup. Tests that don't touch the
    // pointer (and rely on the default null/None reading) also acquire it
    // because a concurrent set-then-clear from another test would leak a
    // non-zero reason into their window.
    static FATAL_STATUS_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

    #[test]
    fn fatal_error_status_sets_500_from_default() {
        let _g = FATAL_STATUS_LOCK.lock().unwrap();
        unsafe { bindings::oxphp_bridge_set_cancel_ptr(std::ptr::null()) };
        RESPONSE.with(|r| r.borrow_mut().status_code = 200);
        set_fatal_error_status_if_default();
        RESPONSE.with(|r| assert_eq!(r.borrow().status_code, 500));
    }

    #[test]
    fn a_fatal_turned_into_an_exception_gives_back_what_its_stamp_replaced_once() {
        let _g = FATAL_STATUS_LOCK.lock().unwrap();
        // SAFETY: a null pointer is the "no cancel state" the bridge accepts;
        // FATAL_STATUS_LOCK keeps the other tests that set it out.
        unsafe { bindings::oxphp_bridge_set_cancel_ptr(std::ptr::null()) };
        RESPONSE.with(|r| {
            let mut r = r.borrow_mut();
            r.status_code = 200;
            r.failed = false;
        });
        stamp_fatal_status(false);
        RESPONSE.with(|r| assert_eq!((r.borrow().status_code, r.borrow().failed), (500, true)));
        // SAFETY: touches this thread's Rust thread-locals and reads the null
        // cancel cell set above, which the bridge reads as no reason.
        unsafe { fatal_converted_callback() };
        RESPONSE.with(|r| assert_eq!((r.borrow().status_code, r.borrow().failed), (200, false)));

        // With nothing stamped since, as when the server's error callback is
        // out of the chain, a conversion leaves the response as it is.
        RESPONSE.with(|r| r.borrow_mut().failed = true);
        // SAFETY: as above.
        unsafe { fatal_converted_callback() };
        RESPONSE.with(|r| assert!(r.borrow().failed));
        RESPONSE.with(|r| r.borrow_mut().failed = false);
    }

    #[test]
    fn a_converted_fatal_takes_back_only_the_timeout_it_recorded() {
        use std::sync::atomic::Ordering::Relaxed;
        let _g = FATAL_STATUS_LOCK.lock().unwrap();
        let cell = std::sync::atomic::AtomicU8::new(0);
        // SAFETY: `cell` outlives every read below, and the pointer is put
        // back to null before it goes; FATAL_STATUS_LOCK keeps the other tests
        // that set it out.
        unsafe { bindings::oxphp_bridge_set_cancel_ptr(&cell as *const _) };
        let reset = || {
            RESPONSE.with(|r| {
                let mut r = r.borrow_mut();
                r.status_code = 200;
                r.failed = false;
            })
        };

        // The timeout this fatal recorded: the cell is cleared, and the
        // response is the application's again.
        reset();
        cell.store(2, Relaxed);
        stamp_fatal_status(true);
        RESPONSE.with(|r| assert_eq!((r.borrow().status_code, r.borrow().failed), (504, true)));
        // SAFETY: on this thread, with the cell above installed.
        unsafe { fatal_converted_callback() };
        assert_eq!(cell.load(Relaxed), 0);
        RESPONSE.with(|r| assert_eq!((r.borrow().status_code, r.borrow().failed), (200, false)));

        // A timeout recorded before this fatal, and any other cancellation,
        // stands: the cell keeps it and the response keeps the stamp.
        for reason in [2u8, 1, 3] {
            reset();
            cell.store(reason, Relaxed);
            stamp_fatal_status(false);
            let stamped = RESPONSE.with(|r| r.borrow().status_code);
            // SAFETY: as above.
            unsafe { fatal_converted_callback() };
            assert_eq!(cell.load(Relaxed), reason);
            RESPONSE.with(|r| {
                assert_eq!(
                    (r.borrow().status_code, r.borrow().failed),
                    (stamped, true),
                    "reason {reason}"
                )
            });
        }

        reset();
        // SAFETY: null is the bridge's "no request" cell.
        unsafe { bindings::oxphp_bridge_set_cancel_ptr(std::ptr::null()) };
    }

    #[test]
    fn fatal_error_status_idempotent() {
        let _g = FATAL_STATUS_LOCK.lock().unwrap();
        unsafe { bindings::oxphp_bridge_set_cancel_ptr(std::ptr::null()) };
        RESPONSE.with(|r| r.borrow_mut().status_code = 200);
        set_fatal_error_status_if_default();
        set_fatal_error_status_if_default();
        RESPONSE.with(|r| assert_eq!(r.borrow().status_code, 500));
    }

    #[test]
    fn fatal_error_status_preserves_non_200() {
        let _g = FATAL_STATUS_LOCK.lock().unwrap();
        unsafe { bindings::oxphp_bridge_set_cancel_ptr(std::ptr::null()) };
        RESPONSE.with(|r| r.borrow_mut().status_code = 404);
        set_fatal_error_status_if_default();
        RESPONSE.with(|r| assert_eq!(r.borrow().status_code, 404));
    }

    #[test]
    fn fatal_error_status_maps_cancel_reason() {
        let _g = FATAL_STATUS_LOCK.lock().unwrap();
        let cell = std::sync::atomic::AtomicU8::new(0);
        unsafe { bindings::oxphp_bridge_set_cancel_ptr(&cell as *const _) };

        // (reason, expected_status). 0 None / 4 Stuck / 5 UserCancel → 500.
        for (reason, expected) in [
            (0u8, 500u16),
            (1, 499),
            (2, 504),
            (3, 503),
            (4, 500),
            (5, 500),
        ] {
            cell.store(reason, std::sync::atomic::Ordering::Relaxed);
            RESPONSE.with(|r| r.borrow_mut().status_code = 200);
            set_fatal_error_status_if_default();
            RESPONSE.with(|r| {
                assert_eq!(
                    r.borrow().status_code,
                    expected,
                    "cancel reason {reason} should map to {expected}"
                )
            });
        }

        unsafe { bindings::oxphp_bridge_set_cancel_ptr(std::ptr::null()) };
    }

    #[test]
    fn a_failure_is_recorded_whatever_the_status_until_the_buffers_clear() {
        let _g = FATAL_STATUS_LOCK.lock().unwrap();
        // SAFETY: null is the bridge's "no request" cell, which it reads as no
        // cancel reason and never dereferences.
        unsafe { bindings::oxphp_bridge_set_cancel_ptr(std::ptr::null()) };
        clear_buffers();
        assert!(!request_failed());
        // A status the script set already decides the answer, so it must not
        // decide whether the request failed.
        RESPONSE.with(|r| r.borrow_mut().status_code = 201);
        set_fatal_error_status_if_default();
        assert!(request_failed());
        clear_buffers();
        assert!(!request_failed());
    }

    #[test]
    fn a_stream_is_cut_when_its_request_failed_or_the_drain_ended_it() {
        use crate::bridge::cancel::CancelReason;
        for (reason, failed, end) in [
            (CancelReason::None, false, ResponseEnd::Complete),
            (CancelReason::None, true, ResponseEnd::Cut),
            (CancelReason::Timeout, true, ResponseEnd::Cut),
            (CancelReason::ClientAbort, false, ResponseEnd::Complete),
            (CancelReason::Shutdown, false, ResponseEnd::Cut),
            (CancelReason::Shutdown, true, ResponseEnd::Cut),
        ] {
            assert_eq!(
                stream_end_at_request_end(reason as u8, failed),
                end,
                "{reason:?}, failed: {failed}"
            );
        }
    }

    #[test]
    fn client_abort_fatal_needs_both_our_text_and_the_cancel_cell() {
        let _g = FATAL_STATUS_LOCK.lock().unwrap();
        // The log hook gets the engine's formatted line, not the bare message,
        // so the wording has to be found inside it.
        let logged = "PHP Fatal error:  Request cancelled (client_abort) in /x.php on line 3";

        // No cell: the helper is reachable outside a request too.
        unsafe { bindings::oxphp_bridge_set_cancel_ptr(std::ptr::null()) };
        assert!(!unsafe { is_client_abort_fatal(CLIENT_ABORT_FATAL) });

        let cell = std::sync::atomic::AtomicU8::new(0);
        unsafe { bindings::oxphp_bridge_set_cancel_ptr(&cell as *const _) };

        // Our wording, on a request that was cancelled for another reason or
        // not at all — the latter is a script forging it with trigger_error().
        for reason in [0u8, 2, 3, 4, 5] {
            cell.store(reason, std::sync::atomic::Ordering::Relaxed);
            assert!(
                !unsafe { is_client_abort_fatal(CLIENT_ABORT_FATAL) },
                "cancel reason {reason} must not quieten the client-abort wording"
            );
        }

        // A client abort: our wording is quietened, bare or inside the log
        // line; any other fatal is not.
        cell.store(1, std::sync::atomic::Ordering::Relaxed);
        assert!(unsafe { is_client_abort_fatal(CLIENT_ABORT_FATAL) });
        assert!(unsafe { is_client_abort_fatal(logged) });
        assert!(!unsafe { is_client_abort_fatal("Request cancelled (timeout)") });
        assert!(!unsafe { is_client_abort_fatal("Call to undefined function f()") });

        unsafe { bindings::oxphp_bridge_set_cancel_ptr(std::ptr::null()) };
    }

    #[test]
    fn collect_status_cancel_reason_beats_sg() {
        // A server-side cancellation makes RESPONSE (already 504/503/499 via
        // set_fatal_error_status_if_default) authoritative — SG must be ignored,
        // whatever it holds. Two concrete regressions this guards:
        //   * PHP-native timeout: the fatal aborts with SG still 200, so PHP's own
        //     handler stamps a generic 500 into SG (main/main.c). Adopting it would
        //     mask a 504 timeout as a 500 crash.
        //   * A stale explicit non-200 the script set before the cancel (e.g. a 206
        //     that never completed) must not survive the cut-off.
        for reason in [
            1u8, /*abort*/
            2,   /*timeout*/
            3,   /*shutdown*/
            4,   /*stuck*/
            5,   /*user*/
        ] {
            assert_eq!(
                resolve_collected_status(500, reason),
                None,
                "reason {reason}, SG 500"
            );
            assert_eq!(
                resolve_collected_status(206, reason),
                None,
                "reason {reason}, SG 206"
            );
        }
    }

    #[test]
    fn collect_status_adopts_explicit_sg_when_not_cancelled() {
        // No cancellation: SG is the script's authoritative choice. An explicit
        // non-200 wins even over a fatal-500 already on RESPONSE:
        // http_response_code(503) before an uncaught throw ships 503, and a worker
        // http_response_code(201) ships 201.
        assert_eq!(resolve_collected_status(503, 0), Some(503));
        assert_eq!(resolve_collected_status(201, 0), Some(201));
        // A 200 or an unset 0 leaves RESPONSE untouched so the fatal / cancel
        // fallbacks keep whatever they stamped.
        assert_eq!(resolve_collected_status(200, 0), None);
        assert_eq!(resolve_collected_status(0, 0), None);
    }

    #[test]
    fn await_poll_returns_false_for_unknown_id() {
        // Unknown promise ID should return false
        assert!(!await_is_ready(99999));
    }

    #[test]
    fn await_poll_returns_true_when_result_sent() {
        let (tx, rx) = tokio::sync::oneshot::channel::<AsyncResult>();
        let cancelled = std::sync::Arc::new(CancelShared::new());
        let promise_id = 42424242u64;

        // Store the promise
        store_promise(promise_id, rx, cancelled);

        // Before sending, should not be ready
        assert!(!await_is_ready(promise_id));

        // Send a result
        let result = AsyncResult {
            success: true,
            serialized_value: std::ptr::null_mut(),
            serialized_value_len: 0,
            exception_class: None,
            exception_message: None,
            keepalive: None,
        };
        tx.send(result).unwrap();

        // Now it should be ready
        assert!(await_is_ready(promise_id));

        // Calling again should still return true (cached in READY_RESULTS)
        assert!(await_is_ready(promise_id));

        // Consume the result
        let taken = take_ready_result(promise_id);
        assert!(taken.is_some());
        assert!(taken.unwrap().success);

        // After take, should no longer be ready
        assert!(!await_is_ready(promise_id));
    }

    #[test]
    fn await_poll_settles_a_rejection_when_sender_dropped() {
        let (tx, rx) = tokio::sync::oneshot::channel::<AsyncResult>();
        let cancelled = std::sync::Arc::new(CancelShared::new());
        let promise_id = 77777777u64;

        store_promise(promise_id, rx, cancelled);

        // Drop the sender without sending — an abandoned task fiber
        drop(tx);

        // Ready, not pending: a promise that never settles livelocks the
        // await_race / await_any poll loops.
        assert!(await_is_ready(promise_id));

        // Promise should be removed from map (consumed by try_recv)
        assert!(take_promise(promise_id).is_none());

        // ...and what it settled to is a rejection the awaiter throws.
        let taken = take_ready_result(promise_id).expect("synthesized result");
        assert!(!taken.success);
        assert_eq!(
            taken.exception_message.as_deref(),
            Some("promise channel closed unexpectedly")
        );
    }

    /// What a `ReleaseProbe` saw at the moment it was released.
    #[derive(Default)]
    struct ProbeSeen {
        released: std::sync::atomic::AtomicBool,
        /// `READY_RESULTS` could be borrowed: the release ran after the borrow.
        map_free: std::sync::atomic::AtomicBool,
        /// Its promise's captures were already released: the release ran last.
        captures_released: std::sync::atomic::AtomicBool,
    }

    /// Stands in for the `Shared\*` pins a result's keepalive carries.
    /// Releasing a pinned entry can run PHP code: code that awaits borrows
    /// `READY_RESULTS`, and code that bails out skips whatever the cleanup had
    /// left to do.
    struct ReleaseProbe {
        id: u64,
        seen: std::sync::Arc<ProbeSeen>,
    }

    impl ReleaseProbe {
        fn new(id: u64) -> (Self, std::sync::Arc<ProbeSeen>) {
            let seen = std::sync::Arc::new(ProbeSeen::default());
            let probe = Self {
                id,
                seen: seen.clone(),
            };
            (probe, seen)
        }
    }

    impl Drop for ReleaseProbe {
        fn drop(&mut self) {
            use std::sync::atomic::Ordering::SeqCst;
            // try_with: a probe that is never released by a cleanup is dropped
            // with the thread's TLS, where `with` would panic.
            let map_free = READY_RESULTS
                .try_with(|m| m.try_borrow_mut().is_ok())
                .unwrap_or(false);
            let captures_released = PROMISE_CLEANUP
                .try_with(|m| m.try_borrow().is_ok_and(|m| !m.contains_key(&self.id)))
                .unwrap_or(false);
            self.seen.map_free.store(map_free, SeqCst);
            self.seen.captures_released.store(captures_released, SeqCst);
            self.seen.released.store(true, SeqCst);
        }
    }

    /// Register promise `id` as created by fiber `owner`, settle it, and let
    /// the scheduler's poll pre-fetch the result into `READY_RESULTS` — where
    /// an await leaves it when its fiber is unwound on resume (a drain kill)
    /// instead of going on to take it.
    fn prefetch_owned(id: u64, owner: u64, keepalive: Option<Box<dyn std::any::Any + Send>>) {
        // Ownership is first-writer-wins, so this record survives the one
        // store_promise would take from the (absent) current fiber.
        PROMISE_OWNER.with(|m| m.borrow_mut().insert(id, owner));
        let (tx, rx) = tokio::sync::oneshot::channel::<AsyncResult>();
        store_promise(id, rx, std::sync::Arc::new(CancelShared::new()));
        // An `oxphp_async()` promise also holds its captures until its cleanup.
        store_promise_cleanup(id, PromiseCleanup::new());
        tx.send(AsyncResult {
            success: true,
            serialized_value: std::ptr::null_mut(),
            serialized_value_len: 0,
            exception_class: None,
            exception_message: None,
            keepalive,
        })
        .unwrap();
        assert!(await_is_ready(id));
    }

    #[test]
    fn fiber_cleanup_discards_its_own_prefetched_results_only() {
        use std::sync::atomic::Ordering::SeqCst;
        let (probe, seen) = ReleaseProbe::new(91_000_001);
        prefetch_owned(91_000_001, 7, Some(Box::new(probe)));
        prefetch_owned(91_000_002, 8, None);
        assert!(fiber_owns_promises_callback(7));

        unsafe { cleanup_promises_for_fiber_callback(7) };

        assert!(!fiber_owns_promises_callback(7));
        assert!(fiber_owns_promises_callback(8));

        assert!(
            seen.released.load(SeqCst),
            "the finished fiber's pre-fetched result must be released by its cleanup"
        );
        assert!(
            seen.map_free.load(SeqCst),
            "the result must be released after the READY_RESULTS borrow ends"
        );
        assert!(
            seen.captures_released.load(SeqCst),
            "the result must be released after its promise's captures"
        );
        assert!(take_ready_result(91_000_001).is_none());
        assert!(
            take_ready_result(91_000_002).is_some(),
            "a sibling fiber's pre-fetched result is not this cleanup's to discard"
        );
    }

    #[test]
    fn thread_wide_cleanup_discards_every_prefetched_result() {
        use std::sync::atomic::Ordering::SeqCst;
        let (probe_a, seen_a) = ReleaseProbe::new(92_000_001);
        let (probe_b, seen_b) = ReleaseProbe::new(92_000_002);
        prefetch_owned(92_000_001, 7, Some(Box::new(probe_a)));
        // Owner 0: created outside a request fiber (worker boot code).
        prefetch_owned(92_000_002, 0, Some(Box::new(probe_b)));

        unsafe { cleanup_outstanding_promises_callback() };

        for seen in [&seen_a, &seen_b] {
            assert!(
                seen.released.load(SeqCst),
                "every pre-fetched result must be released before the thread's PHP state goes"
            );
            assert!(
                seen.map_free.load(SeqCst),
                "the result must be released after the READY_RESULTS borrow ends"
            );
            assert!(
                seen.captures_released.load(SeqCst),
                "the result must be released after its promise's captures"
            );
        }
        assert!(take_ready_result(92_000_001).is_none());
        assert!(take_ready_result(92_000_002).is_none());
    }

    #[test]
    fn try_recv_returns_disconnected_when_no_rx() {
        // Ensure WORKER_RX is None (default state for test threads)
        WORKER_RX.with(|slot| {
            *slot.borrow_mut() = None;
        });
        assert_eq!(try_recv_inner(), TryRecvResult::Disconnected);
    }

    #[test]
    fn try_recv_returns_empty_on_empty_channel() {
        let (tx, rx) = handoff::bounded::<WorkerIncomingRequest>(8);
        WORKER_RX.with(|slot| {
            *slot.borrow_mut() = Some(rx);
        });

        // Channel is empty — should return Empty
        assert_eq!(try_recv_inner(), TryRecvResult::Empty);

        // Clean up: drop tx so channel closes, then clear WORKER_RX
        drop(tx);
        WORKER_RX.with(|slot| {
            *slot.borrow_mut() = None;
        });
    }

    #[test]
    fn denied_path_server_var_keeps_leading_slash() {
        // `OXPHP_DENIED_PATH` must carry a leading `/` — the same form as
        // `PATH_INFO`, both pushed from the one PATH_INFO field. A
        // SIEM/honeypot fallback script compares this value verbatim, so
        // silently dropping the `/` would blind path-based alert rules. The
        // matched glob in `OXPHP_DENIED_PATTERN` stays glob-normalized (no
        // leading `/`). End-to-end coverage also lives in
        // tests/fixtures/php_deny/public/_security/denied.php.
        unsafe { bindings::oxphp_bridge_set_superglobals_enabled(true) };

        let req = ScriptRequest {
            request_id: "test-denied".into(),
            script_path: std::path::Path::new("/var/www/html/_security/denied.php").into(),
            method: http::Method::GET,
            uri: http::Uri::from_static("/uploads/shell.php"),
            headers: http::HeaderMap::new(),
            body: Bytes::new(),
            remote_addr: "127.0.0.1:0".parse().unwrap(),
            document_root: Arc::new(std::path::PathBuf::from("/var/www/html")),
            path_policy: crate::path_guard::test_policy("/var/www/html"),
            cancel_state: Arc::new(crate::bridge::cancel::CancellationState::new()),
            trace_id: Default::default(),
            span_id: Default::default(),
            parent_span_id: Default::default(),
            traceparent: Default::default(),
            is_tls: false,
            version: http::Version::HTTP_11,
            path_info: None,
            forwarded_proto: None,
            forwarded_host: None,
            forwarded_port: None,
            denied_meta: Some(Arc::new(crate::config::DeniedMeta {
                path: "uploads/shell.php".to_string(),
                pattern: "uploads/**".to_string(),
                fallback_script_uri: "/_security/denied.php".to_string(),
                source: crate::config::DenySource::PhpDenyPaths,
            })),
            profiling_mode: crate::profiling::ProfilingMode::Off,
        };

        // Not `set_request_data`: its `SG(request_info)` write needs a started
        // engine, and the vars under test are all built before it.
        fill_request_data(&req);

        let lookup = |key: &[u8]| -> Option<String> {
            REQUEST_DATA.with(|rd| {
                rd.borrow()
                    .server_vars
                    .iter()
                    .find(|(k, _)| *k == key)
                    .map(|(_, v)| String::from_utf8_lossy(v).into_owned())
            })
        };

        assert_eq!(
            lookup(b"OXPHP_DENIED_PATH").as_deref(),
            Some("/uploads/shell.php"),
            "OXPHP_DENIED_PATH must keep the leading slash (PATH_INFO/CGI form)"
        );
        // Built from the same buffer as OXPHP_DENIED_PATH — they must agree.
        assert_eq!(
            lookup(b"PATH_INFO").as_deref(),
            Some("/uploads/shell.php"),
            "PATH_INFO and OXPHP_DENIED_PATH must agree on the leading slash"
        );
        // The matched glob is normalized without a leading slash.
        assert_eq!(
            lookup(b"OXPHP_DENIED_PATTERN").as_deref(),
            Some("uploads/**"),
            "OXPHP_DENIED_PATTERN is glob-normalized without a leading slash"
        );
        // No `clear_request_data`: it writes `SG(request_info)` too. The slot
        // is thread-local and the harness runs each test on its own thread.
    }

    /// What a string accessor hands the C side, or `None` for NULL.
    fn read_accessor(
        accessor: unsafe extern "C" fn(*mut usize) -> *const c_char,
    ) -> Option<String> {
        let mut len = 0usize;
        // SAFETY: the accessors only read this thread's `REQUEST_DATA` and
        // write `len`, which outlives the call.
        let ptr = unsafe { accessor(&mut len) };
        if ptr.is_null() {
            return None;
        }
        // SAFETY: a non-NULL result points at `len` readable bytes owned by
        // the slot, which nothing changes before the copy below.
        let bytes = unsafe { std::slice::from_raw_parts(ptr.cast::<u8>(), len) };
        Some(String::from_utf8(bytes.to_vec()).unwrap())
    }

    /// The object API reads the fields `$_SERVER` is filled from, so the two
    /// agree on every key they share.
    #[test]
    fn script_accessors_and_server_vars_agree() {
        // SAFETY: writes one process-wide flag and touches nothing else.
        unsafe { bindings::oxphp_bridge_set_superglobals_enabled(true) };
        let mut req = queued_request(None).script;
        req.script_path = std::path::Path::new("/var/www/html/app/index.php").into();
        req.path_info = Some("/a b".to_string());
        req.remote_addr = "10.0.0.1:54321".parse().unwrap();
        req.trace_id = "0af7651916cd43dd8448eb211c80319c".into();
        req.span_id = "00f067aa0ba902b7".into();
        req.parent_span_id = "b7ad6b7169203331".into();
        req.traceparent = "00-0af7651916cd43dd8448eb211c80319c-00f067aa0ba902b7-00".into();
        // Not `set_request_data`: see `denied_path_server_var_keeps_leading_slash`.
        fill_request_data(&req);

        let script_name = "/app/index.php";
        assert_eq!(
            read_accessor(req_script_name_cb).as_deref(),
            Some(script_name)
        );
        assert_eq!(server_var_values("SCRIPT_NAME"), [script_name]);
        assert_eq!(server_var_values("DOCUMENT_URI"), [script_name]);
        assert_eq!(read_accessor(req_path_info_cb).as_deref(), Some("/a b"));
        assert_eq!(server_var_values("PATH_INFO"), ["/a b"]);
        assert_eq!(server_var_values("PHP_SELF"), ["/app/index.php/a b"]);
        let filename = "/var/www/html/app/index.php";
        assert_eq!(
            read_accessor(req_script_filename_cb).as_deref(),
            Some(filename)
        );
        assert_eq!(server_var_values("SCRIPT_FILENAME"), [filename]);
        // SAFETY: reads this thread's `REQUEST_DATA` only.
        assert_eq!(unsafe { req_remote_port_cb() }, 54321);
        assert_eq!(server_var_values("REMOTE_PORT"), ["54321"]);
        assert_eq!(read_accessor(req_denied_pattern_cb), None);
        assert!(server_var_values("OXPHP_DENIED_PATH").is_empty());
        for (accessor, key, id) in [
            (
                req_trace_id_cb as unsafe extern "C" fn(*mut usize) -> *const c_char,
                "OXPHP_TRACE_ID",
                "0af7651916cd43dd8448eb211c80319c",
            ),
            (req_span_id_cb, "OXPHP_SPAN_ID", "00f067aa0ba902b7"),
            (
                req_parent_span_id_cb,
                "OXPHP_PARENT_SPAN_ID",
                "b7ad6b7169203331",
            ),
            (
                req_traceparent_cb,
                "OXPHP_TRACEPARENT",
                "00-0af7651916cd43dd8448eb211c80319c-00f067aa0ba902b7-00",
            ),
        ] {
            assert_eq!(read_accessor(accessor).as_deref(), Some(id), "{key}");
            assert_eq!(server_var_values(key), [id]);
        }
    }

    /// The slot is reused, so a field one request set must not answer for the
    /// next: a deny fallback's pattern, its PATH_INFO, a trace id.
    #[test]
    fn script_fields_do_not_outlive_their_request() {
        // SAFETY: writes one process-wide flag and touches nothing else.
        unsafe { bindings::oxphp_bridge_set_superglobals_enabled(true) };
        let mut denied = queued_request(None).script;
        denied.script_path = std::path::Path::new("/var/www/html/_security/denied.php").into();
        denied.denied_meta = Some(Arc::new(crate::config::DeniedMeta {
            path: "uploads/shell.php".to_string(),
            pattern: "uploads/**".to_string(),
            fallback_script_uri: "/_security/denied.php".to_string(),
            source: crate::config::DenySource::PhpDenyPaths,
        }));
        denied.trace_id = "0af7651916cd43dd8448eb211c80319c".into();
        fill_request_data(&denied);
        assert_eq!(
            read_accessor(req_denied_pattern_cb).as_deref(),
            Some("uploads/**")
        );
        assert_eq!(
            read_accessor(req_path_info_cb).as_deref(),
            Some("/uploads/shell.php")
        );
        assert_eq!(
            read_accessor(req_script_name_cb).as_deref(),
            Some("/_security/denied.php")
        );
        assert_eq!(
            server_var_values("PHP_SELF"),
            ["/_security/denied.php/uploads/shell.php"]
        );

        let mut plain = queued_request(None).script;
        // Present but empty: PATH_INFO is still registered, as "".
        plain.path_info = Some(String::new());
        fill_request_data(&plain);
        assert_eq!(read_accessor(req_denied_pattern_cb), None);
        assert!(server_var_values("OXPHP_DENIED_PATTERN").is_empty());
        assert_eq!(read_accessor(req_path_info_cb).as_deref(), Some(""));
        assert_eq!(server_var_values("PATH_INFO"), [""]);
        assert_eq!(
            read_accessor(req_script_name_cb).as_deref(),
            Some("/index.php")
        );
        assert_eq!(read_accessor(req_trace_id_cb).as_deref(), Some(""));
        assert!(server_var_values("OXPHP_TRACE_ID").is_empty());

        let mut no_path_info = queued_request(None).script;
        no_path_info.path_info = None;
        fill_request_data(&no_path_info);
        assert_eq!(read_accessor(req_path_info_cb), None);
        assert!(server_var_values("PATH_INFO").is_empty());
        assert_eq!(server_var_values("PHP_SELF"), ["/index.php"]);
    }

    /// A `Request` built in the worker script before `oxphp_worker()` is live.
    #[test]
    fn boot_script_accessors_agree_with_server_vars() {
        // SAFETY: writes one process-wide flag and touches nothing else.
        unsafe { bindings::oxphp_bridge_set_superglobals_enabled(true) };
        set_boot_server_vars(
            std::path::Path::new("/var/www/html/worker.php"),
            std::path::Path::new("/var/www/html"),
        );
        assert_eq!(read_accessor(req_script_name_cb).as_deref(), Some("/"));
        assert_eq!(server_var_values("SCRIPT_NAME"), ["/"]);
        assert_eq!(
            read_accessor(req_script_filename_cb).as_deref(),
            Some("/var/www/html/worker.php")
        );
        assert_eq!(
            server_var_values("SCRIPT_FILENAME"),
            ["/var/www/html/worker.php"]
        );
    }

    /// A worker clears its slot only on exit, so what one oversized request left
    /// has to go when the next request fills the slot.
    #[test]
    fn filling_the_slot_gives_back_what_an_oversized_request_left() {
        use crate::php::request_buffers::{RETAINED_BYTES, RETAINED_PAIRS};

        let over = RETAINED_BYTES + 1024;
        let long = "x".repeat(over);
        let long_path = format!("/{long}");
        let long_query = format!("/?q={long}");
        let many_cookies = "a=1;".repeat(RETAINED_PAIRS * 8);
        for uri in [long_path.as_str(), long_query.as_str()] {
            // SAFETY: writes one process-wide flag and touches nothing else.
            unsafe { bindings::oxphp_bridge_set_superglobals_enabled(true) };
            let mut req = queued_request(None).script;
            req.uri = uri.parse().unwrap();
            req.method = http::Method::from_bytes(long.as_bytes()).unwrap();
            req.headers
                .insert(header::HOST, HeaderValue::from_str(&long).unwrap());
            req.headers.insert(
                header::COOKIE,
                HeaderValue::from_str(&format!("{many_cookies}b={long}")).unwrap(),
            );
            req.headers
                .insert(header::CONTENT_TYPE, HeaderValue::from_str(&long).unwrap());
            fill_request_data(&req);
            let oversized = strings_held_in_the_slot()
                .into_iter()
                .filter(|(_, capacity)| *capacity > RETAINED_BYTES)
                .count();
            assert!(oversized >= 2, "the request did not fill the slot");

            fill_request_data(&queued_request(None).script);

            for (name, capacity) in strings_held_in_the_slot() {
                assert!(capacity <= RETAINED_BYTES, "{name} kept {capacity} bytes");
            }
            REQUEST_DATA.with(|rd| {
                let data = rd.borrow();
                for (name, list) in [
                    ("server_vars", &data.server_vars),
                    ("headers_raw", &data.headers_raw),
                    ("cookies_parsed", &data.cookies_parsed),
                ] {
                    let (bytes, pairs) = list.capacities();
                    assert!(bytes <= RETAINED_BYTES, "{name} kept {bytes} bytes");
                    assert!(
                        pairs <= RETAINED_PAIRS,
                        "{name} kept room for {pairs} pairs"
                    );
                }
            });
        }
    }

    fn strings_held_in_the_slot() -> Vec<(&'static str, usize)> {
        REQUEST_DATA.with(|rd| {
            let data = rd.borrow();
            vec![
                ("method_str", data.method_str.capacity()),
                ("path_str", data.path_str.capacity()),
                ("full_uri_str", data.full_uri_str.capacity()),
                ("host_str", data.host_str.capacity()),
                ("query_string_raw", data.query_string_raw.capacity()),
                ("cookie_string", data.cookie_string.capacity()),
                ("method_cstr", data.method_cstr.capacity()),
                ("query_string", data.query_string.capacity()),
                ("content_type_string", data.content_type_string.capacity()),
            ]
        })
    }

    /// Fill the request slot from a request carrying `lines`, each appended as
    /// a field line of its own the way hyper and h2 store them.
    fn fill_with_header_lines(lines: &[(http::HeaderName, &[u8])]) {
        unsafe { bindings::oxphp_bridge_set_superglobals_enabled(true) };
        let mut headers = http::HeaderMap::new();
        for (name, value) in lines {
            headers.append(name, http::HeaderValue::from_bytes(value).unwrap());
        }
        let mut req = queued_request(None).script;
        req.headers = headers;
        // Not `set_request_data`: see `denied_path_server_var_keeps_leading_slash`.
        fill_request_data(&req);
    }

    /// Every `$_SERVER` value registered under `key`, in registration order.
    fn server_var_values(key: &str) -> Vec<String> {
        REQUEST_DATA.with(|rd| {
            rd.borrow()
                .server_vars
                .iter()
                .filter(|(k, _)| *k == key.as_bytes())
                .map(|(_, v)| std::str::from_utf8(v).unwrap().to_owned())
                .collect()
        })
    }

    /// Every object-API header value stored under `name`.
    fn raw_header_values(name: &str) -> Vec<String> {
        REQUEST_DATA.with(|rd| {
            rd.borrow()
                .headers_raw
                .iter()
                .filter(|(k, _)| *k == name.as_bytes())
                .map(|(_, v)| std::str::from_utf8(v).unwrap().to_owned())
                .collect()
        })
    }

    #[test]
    fn repeated_header_lines_reach_php_as_one_joined_value() {
        let x_foo = http::HeaderName::from_static("x-foo");
        fill_with_header_lines(&[(x_foo.clone(), b"one"), (x_foo, b"two")]);
        assert_eq!(server_var_values("HTTP_X_FOO"), ["one, two"]);
        assert_eq!(raw_header_values("x-foo"), ["one, two"]);
    }

    #[test]
    fn repeated_header_with_a_non_ascii_line_is_left_out_whole() {
        let x_bin = http::HeaderName::from_static("x-bin");
        fill_with_header_lines(&[(x_bin.clone(), b"ok"), (x_bin, b"\x80")]);
        assert!(server_var_values("HTTP_X_BIN").is_empty());
        assert!(raw_header_values("x-bin").is_empty());
    }

    /// Names reach `$_SERVER` as they are, so a dot let through here would make
    /// a key PHP never makes, and an underscore the key of the dashed header.
    #[test]
    fn header_name_with_a_dot_or_an_underscore_gets_no_server_key() {
        fill_with_header_lines(&[
            (http::HeaderName::from_static("x-forwarded-for"), b"9.9.9.9"),
            (http::HeaderName::from_static("x.forwarded.for"), b"6.6.6.6"),
            (http::HeaderName::from_static("x_forwarded_for"), b"7.7.7.7"),
        ]);
        assert_eq!(server_var_values("HTTP_X_FORWARDED_FOR"), ["9.9.9.9"]);
        assert!(server_var_values("HTTP_X.FORWARDED.FOR").is_empty());
        assert_eq!(raw_header_values("x.forwarded.for"), ["6.6.6.6"]);
        assert_eq!(raw_header_values("x_forwarded_for"), ["7.7.7.7"]);
    }

    #[test]
    fn repeated_content_type_reaches_php_as_its_first_line() {
        let ct = header::CONTENT_TYPE;
        fill_with_header_lines(&[(ct.clone(), b"text/plain"), (ct, b"text/x-second")]);
        assert_eq!(server_var_values("CONTENT_TYPE"), ["text/plain"]);
        assert_eq!(raw_header_values("content-type"), ["text/plain"]);
        // What `SG(request_info).content_type` is pointed at: the value PHP
        // picks the body parser and takes a multipart boundary from.
        REQUEST_DATA.with(|rd| {
            assert_eq!(
                rd.borrow().content_type_string.to_bytes(),
                Some(&b"text/plain"[..])
            );
        });
    }

    #[test]
    fn repeated_host_reaches_php_as_its_first_line() {
        let host = header::HOST;
        fill_with_header_lines(&[(host.clone(), b"a.example"), (host, b"b.example:8443")]);
        assert_eq!(server_var_values("HTTP_HOST"), ["a.example"]);
        assert_eq!(raw_header_values("host"), ["a.example"]);
        assert_eq!(server_var_values("SERVER_NAME"), ["a.example"]);
    }

    /// `SERVER_NAME`, `SERVER_PORT` and the request object's host and port.
    fn host_and_port() -> (Vec<String>, Vec<String>, String, u16) {
        let (host, port) = REQUEST_DATA.with(|rd| {
            let data = rd.borrow();
            (data.host_str.clone(), data.port_val)
        });
        (
            server_var_values("SERVER_NAME"),
            server_var_values("SERVER_PORT"),
            host,
            port,
        )
    }

    /// RFC 9110 section 4.2.3 reads an empty port as the scheme's default, and
    /// `SERVER_PORT` gives the port `port()` gives.
    #[test]
    fn host_with_an_empty_port_reaches_php_with_the_default_port() {
        for (value, name) in [(&b"a.example:"[..], "a.example"), (b"[::1]:", "[::1]")] {
            fill_with_header_lines(&[(header::HOST, value)]);
            assert_eq!(
                host_and_port(),
                (
                    vec![name.to_owned()],
                    vec!["80".to_owned()],
                    name.to_owned(),
                    80
                ),
                "{}",
                String::from_utf8_lossy(value)
            );
        }
    }

    /// A trusted proxy's host is not held to the `Host` rules, and a port
    /// that is not a number in digits reads as the default in `SERVER_PORT`
    /// as in `port()`.
    #[test]
    fn forwarded_host_port_that_is_no_number_reads_as_the_default() {
        // SAFETY: writes one process-wide flag and touches nothing else.
        unsafe { bindings::oxphp_bridge_set_superglobals_enabled(true) };
        for value in [
            "a.example:abc",
            "a.example:",
            "a.example:65536",
            "a.example:+8080",
        ] {
            let mut req = queued_request(None).script;
            req.forwarded_host = Some(value.into());
            fill_request_data(&req);
            assert_eq!(
                host_and_port(),
                (
                    vec!["a.example".to_owned()],
                    vec!["80".to_owned()],
                    "a.example".to_owned(),
                    80
                ),
                "{value}"
            );
        }
    }

    /// `X-Forwarded-Port` outranks the port the host names, and a TLS request
    /// whose host names none, or an empty one, is on 443.
    #[test]
    fn forwarded_port_and_tls_decide_the_port_alike_for_both_apis() {
        // SAFETY: writes one process-wide flag and touches nothing else.
        unsafe { bindings::oxphp_bridge_set_superglobals_enabled(true) };
        let expect = |port: u16| {
            (
                vec!["a.example".to_owned()],
                vec![port.to_string()],
                "a.example".to_owned(),
                port,
            )
        };
        let mut req = queued_request(None).script;
        req.headers
            .insert(header::HOST, HeaderValue::from_static("a.example:8080"));
        req.forwarded_port = Some(8443);
        fill_request_data(&req);
        assert_eq!(host_and_port(), expect(8443));

        req.forwarded_port = None;
        req.is_tls = true;
        for value in ["a.example", "a.example:"] {
            req.headers
                .insert(header::HOST, HeaderValue::from_static(value));
            fill_request_data(&req);
            assert_eq!(host_and_port(), expect(443), "{value}");
        }
    }

    /// A `Host` that is not text gives PHP what an absent one does, so
    /// `SERVER_NAME` and `SERVER_PORT` are never missing.
    #[test]
    fn host_that_is_not_text_reads_as_an_absent_one() {
        fill_with_header_lines(&[(header::HOST, b"caf\xc3\xa9.example")]);
        assert_eq!(
            host_and_port(),
            (
                vec!["localhost".to_owned()],
                vec!["80".to_owned()],
                String::new(),
                80
            )
        );
    }

    #[test]
    fn repeated_content_length_reaches_php_as_its_first_line() {
        // The shape HTTP/2 can deliver: h2 frames the body by the first line
        // and keeps the rest in the map. hyper never delivers it over HTTP/1.
        let cl = header::CONTENT_LENGTH;
        fill_with_header_lines(&[(cl.clone(), b"5"), (cl, b"7")]);
        assert_eq!(server_var_values("CONTENT_LENGTH"), ["5"]);
        assert_eq!(raw_header_values("content-length"), ["5"]);
        REQUEST_DATA.with(|rd| assert_eq!(rd.borrow().content_length, 5));
    }

    /// Pushes onto the `Vec<bool>` behind `seen`, for every pair it is handed,
    /// whether `REQUEST_DATA` could be borrowed mutably at that moment.
    unsafe extern "C" fn push_whether_request_data_is_free(
        _key: *const c_char,
        _key_len: usize,
        _val: *const c_char,
        _val_len: usize,
        seen: *mut c_void,
    ) {
        let free = REQUEST_DATA.with(|rd| rd.try_borrow_mut().is_ok());
        (*seen.cast::<Vec<bool>>()).push(free);
    }

    /// Up to PHP 8.4.26 / 8.5.11 an allocation past `memory_limit` while PHP
    /// copies a pair longjmps out of the walk, past every destructor in it: a
    /// `REQUEST_DATA` guard alive there stays taken for good. The bailout
    /// profile drives that end to end, but only on those releases — later ones
    /// let the allocation through and report the error once the call has
    /// returned, or end the process, past PHP's hard memory limit or on the
    /// system refusing the memory — so this holds the rule on any engine.
    #[test]
    fn pair_callbacks_hand_out_pairs_with_the_request_data_borrow_released() {
        let mut req = queued_request(None).script;
        req.headers
            .insert(header::COOKIE, HeaderValue::from_static("a=1"));
        // Not `set_request_data`: see `denied_path_server_var_keeps_leading_slash`.
        fill_request_data(&req);

        let walks: [(&str, unsafe extern "C" fn(PairsCb, *mut c_void)); 2] = [
            ("headers", req_headers_all_cb),
            ("cookies", req_cookies_all_cb),
        ];
        for (name, walk) in walks {
            let mut seen: Vec<bool> = Vec::new();
            unsafe {
                walk(
                    push_whether_request_data_is_free,
                    (&mut seen as *mut Vec<bool>).cast(),
                )
            };
            assert!(!seen.is_empty(), "{name}: no pair was handed out");
            assert!(
                seen.iter().all(|&free| free),
                "{name}: a pair was handed out with REQUEST_DATA borrowed"
            );
        }
    }

    /// `take_from_queue` moves a process-wide tick, so every test that reads it
    /// takes this lock rather than count another test's pickups as its own.
    fn pickup_tick() -> tokio::sync::MutexGuard<'static, ()> {
        crate::metrics::POOL_STARTS_TEST_LOCK.blocking_lock()
    }

    fn queued_request(deadline: Option<Instant>) -> WorkerIncomingRequest {
        let (response_tx, _) = oneshot::channel();
        WorkerIncomingRequest {
            script: ScriptRequest {
                request_id: "test-pickup".into(),
                script_path: std::path::Path::new("/var/www/html/index.php").into(),
                method: http::Method::GET,
                uri: http::Uri::from_static("/"),
                headers: http::HeaderMap::new(),
                body: Bytes::new(),
                remote_addr: "127.0.0.1:0".parse().unwrap(),
                document_root: Arc::new(std::path::PathBuf::from("/var/www/html")),
                path_policy: crate::path_guard::test_policy("/var/www/html"),
                cancel_state: Arc::new(crate::bridge::cancel::CancellationState::new()),
                trace_id: Default::default(),
                span_id: Default::default(),
                parent_span_id: Default::default(),
                traceparent: Default::default(),
                is_tls: false,
                version: http::Version::HTTP_11,
                path_info: None,
                forwarded_proto: None,
                forwarded_host: None,
                forwarded_port: None,
                denied_meta: None,
                profiling_mode: crate::profiling::ProfilingMode::Off,
            },
            response_tx,
            permit: Arc::new(tokio::sync::Semaphore::new(1))
                .try_acquire_owned()
                .unwrap(),
            deadline,
        }
    }

    fn in_a_minute() -> Option<Instant> {
        Some(Instant::now() + std::time::Duration::from_secs(60))
    }

    fn a_second_ago() -> Option<Instant> {
        Some(
            Instant::now()
                .checked_sub(std::time::Duration::from_secs(1))
                .unwrap(),
        )
    }

    #[test]
    fn pickup_runs_a_waiting_request_and_counts_it_as_begun() {
        let _tick = pickup_tick();
        for deadline in [in_a_minute(), None] {
            let before = crate::metrics::pool_starts();
            assert_eq!(queued_request(deadline).take_from_queue(), Pickup::Run);
            assert_eq!(
                crate::metrics::pool_starts(),
                before + 1,
                "deadline {deadline:?}"
            );
        }
    }

    #[test]
    fn pickup_drops_a_request_whose_client_left_without_beginning_it() {
        // Fail-fast mode included: with no deadline there is nothing to claim,
        // and the pickup used to run whatever it was handed.
        let _tick = pickup_tick();
        for deadline in [in_a_minute(), None] {
            let req = queued_request(deadline);
            req.script
                .cancel_state
                .set(crate::bridge::cancel::CancelReason::ClientAbort);
            let before = crate::metrics::pool_starts();
            assert_eq!(
                req.take_from_queue(),
                Pickup::Cancelled { expired: false },
                "deadline {deadline:?}"
            );
            assert_eq!(
                crate::metrics::pool_starts(),
                before,
                "deadline {deadline:?}"
            );
        }
    }

    /// An expired request whose client left is answered as closed, not as an
    /// overload — the refusal has nobody to reach, and the series counting it
    /// is read as a statement about the pool.
    #[test]
    fn pickup_answers_an_expired_request_whose_client_left_as_closed() {
        let _tick = pickup_tick();
        let req = queued_request(a_second_ago());
        req.script
            .cancel_state
            .set(crate::bridge::cancel::CancelReason::ClientAbort);
        let before = crate::metrics::pool_starts();
        assert_eq!(req.take_from_queue(), Pickup::Cancelled { expired: true });
        assert_eq!(crate::metrics::pool_starts(), before);
    }

    /// The conjunct on the other side of the deadline: every reason but the
    /// client's own is written by the worker holding a request, and this one
    /// has not reached a worker, so an expired request still refuses.
    #[test]
    fn pickup_refuses_an_expired_request_the_drain_cancelled() {
        let _tick = pickup_tick();
        let req = queued_request(a_second_ago());
        req.script
            .cancel_state
            .set(crate::bridge::cancel::CancelReason::Shutdown);
        let before = crate::metrics::pool_starts();
        assert_eq!(req.take_from_queue(), Pickup::Expired);
        assert_eq!(crate::metrics::pool_starts(), before);
    }

    #[test]
    fn pickup_leaves_a_request_the_waiting_side_claimed_alone_even_once_its_client_left() {
        // The waiting side answered it on its own deadline; the worker must not
        // answer it a second time, as closed or otherwise.
        let _tick = pickup_tick();
        let req = queued_request(in_a_minute());
        assert!(req.script.cancel_state.claim_from_queue());
        req.script
            .cancel_state
            .set(crate::bridge::cancel::CancelReason::ClientAbort);
        let before = crate::metrics::pool_starts();
        assert_eq!(req.take_from_queue(), Pickup::Abandoned);
        assert_eq!(crate::metrics::pool_starts(), before);
    }

    /// The dispatch side reads a request's wait off the stamp this leaves, so
    /// it has to be left on every request a worker takes — including one it
    /// then refuses, whose answer is what keeps that wait out of the histogram,
    /// and one whose client left while it waited, whose wait is recorded if
    /// the worker reached it inside its budget — and on none the waiting side
    /// answered, which it never took.
    #[test]
    fn pickup_stamps_every_request_it_takes_and_none_the_waiting_side_answered() {
        let _tick = pickup_tick();
        for deadline in [in_a_minute(), None, a_second_ago()] {
            for client_left in [false, true] {
                let req = queued_request(deadline);
                if client_left {
                    req.script
                        .cancel_state
                        .set(crate::bridge::cancel::CancelReason::ClientAbort);
                }
                let _ = req.take_from_queue();
                assert!(
                    req.script.cancel_state.taken_at().is_some(),
                    "deadline {deadline:?}, client left: {client_left}"
                );
            }
        }
        let req = queued_request(in_a_minute());
        assert!(req.script.cancel_state.claim_from_queue());
        assert_eq!(req.take_from_queue(), Pickup::Abandoned);
        assert_eq!(req.script.cancel_state.taken_at(), None);
    }

    /// Records, as it is released, whether `DEFERRED_DRAIN` could be
    /// borrowed then.
    struct DrainBorrowProbe(Arc<std::sync::Mutex<Option<bool>>>);

    impl Drop for DrainBorrowProbe {
        fn drop(&mut self) {
            let free = DEFERRED_DRAIN
                .try_with(|d| d.try_borrow_mut().is_ok())
                .unwrap_or(false);
            *self.0.lock().unwrap() = Some(free);
        }
    }

    /// A deferred promise's result can carry the last reference to a
    /// `Shared\Pool`, whose teardown runs `$destroy`. A bailout there is held
    /// back until the poll has returned, and is raised over whatever the poll
    /// still holds: the result has to go after the `DEFERRED_DRAIN` borrow, or
    /// the next tick's `has_deferred_drains_callback` finds it taken and
    /// panics.
    #[test]
    fn deferred_drain_poll_releases_results_after_the_borrow() {
        let seen = Arc::new(std::sync::Mutex::new(None));
        let (tx, rx) = tokio::sync::oneshot::channel::<AsyncResult>();
        DEFERRED_DRAIN.with(|d| {
            d.borrow_mut().push(DeferredDrain {
                id: 1,
                owner: 0,
                rx,
                cleanup: None,
                deadline: Some(Instant::now() + std::time::Duration::from_secs(5)),
            })
        });
        tx.send(AsyncResult {
            success: true,
            serialized_value: std::ptr::null_mut(),
            serialized_value_len: 0,
            exception_class: None,
            exception_message: None,
            keepalive: Some(Box::new(DrainBorrowProbe(Arc::clone(&seen)))),
        })
        .unwrap();

        unsafe { poll_deferred_drains_callback() };

        assert_eq!(
            *seen.lock().unwrap(),
            Some(true),
            "released, after the borrow was dropped"
        );
        assert_eq!(unsafe { has_deferred_drains_callback() }, 0);
    }

    /// Push a deferred drain whose budget ran out on a task that has not
    /// answered, for a closure whose code is (or is not) in request memory.
    fn push_expired_drain(
        code_in_request_memory: bool,
    ) -> tokio::sync::oneshot::Sender<AsyncResult> {
        let (tx, rx) = tokio::sync::oneshot::channel::<AsyncResult>();
        let mut cleanup = PromiseCleanup::new();
        cleanup.code_in_request_memory = code_in_request_memory;
        DEFERRED_DRAIN.with(|d| {
            d.borrow_mut().push(DeferredDrain {
                id: 1,
                owner: 0,
                rx,
                cleanup: Some(cleanup),
                deadline: Some(Instant::now()),
            })
        });
        tx
    }

    /// Past its budget a deferred drain lets go of a task whose code is in
    /// OPcache's shared memory, though the task has not answered.
    #[test]
    fn deferred_drain_past_its_budget_releases_a_task_with_shared_code() {
        let _tx = push_expired_drain(false);

        unsafe { poll_deferred_drains_callback() };

        assert_eq!(unsafe { has_deferred_drains_callback() }, 0);
    }

    /// A task whose code is in the dispatching request's memory is held past
    /// the budget, with no deadline left, until it answers.
    #[test]
    fn deferred_drain_past_its_budget_waits_for_a_task_with_request_code() {
        let tx = push_expired_drain(true);

        unsafe { poll_deferred_drains_callback() };

        assert_eq!(unsafe { has_deferred_drains_callback() }, 1);
        let deadline = DEFERRED_DRAIN.with(|d| d.borrow()[0].deadline);
        assert_eq!(deadline, None, "waits with no deadline");

        unsafe { poll_deferred_drains_callback() };
        assert_eq!(unsafe { has_deferred_drains_callback() }, 1);

        tx.send(AsyncResult {
            success: true,
            serialized_value: std::ptr::null_mut(),
            serialized_value_len: 0,
            exception_class: None,
            exception_message: None,
            keepalive: None,
        })
        .unwrap();
        unsafe { poll_deferred_drains_callback() };

        assert_eq!(unsafe { has_deferred_drains_callback() }, 0);
    }
}
