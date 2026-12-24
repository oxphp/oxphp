use std::net::SocketAddr;
use std::path::{Path, PathBuf};
use std::sync::Arc;

use bytes::Bytes;
use futures_util::StreamExt;
use http::{HeaderMap, HeaderName, HeaderValue, Method, Uri, Version};
use http_body_util::{combinators::BoxBody, BodyExt, Full, StreamBody};
use hyper::body::{Body, Frame, SizeHint};

use crate::php::stream_wait::StreamReceiver;
use crate::server::write_progress::WriteProgress;

/// Convenience alias for a boxed error that is Send + Sync.
/// Used throughout the codebase for fallible operations.
pub type BoxError = Box<dyn std::error::Error + Send + Sync>;

/// One item of a streamed response body: a chunk, or the `Err` that ends it
/// cut short, which the client sees as a transfer that failed.
pub type StreamChunk = std::io::Result<Bytes>;

/// The error that cuts a response short on purpose, so that ending the
/// connection over it is not reported as a server fault.
#[derive(Debug)]
pub struct ResponseCut;

impl std::fmt::Display for ResponseCut {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("response cut short")
    }
}

impl std::error::Error for ResponseCut {}

impl ResponseCut {
    pub fn error() -> std::io::Error {
        std::io::Error::other(ResponseCut)
    }
}

/// The chunks a streamed body receives, its cut held back until the client can
/// have what was written before it.
///
/// hyper drops what it has not written yet when a body fails: HTTP/1.1 closes
/// the connection without flushing its write buffer, and HTTP/2's reset
/// discards the stream's frames still queued, its response headers included
/// (hyper 1.12, h2 0.4.17). A cut sent right behind a stream's last chunk would
/// take that chunk with it.
///
/// Over HTTP/1, with the connection's `write_progress`, the cut waits for the
/// next flush to complete: hyper flushes its IO only once its write buffer is
/// empty, so by then every chunk before the cut is in the socket. A client
/// that stops reading holds that flush up for as long as it stops, so the cut
/// also goes once a whole [`CUT_STALL_LIMIT`] passes in which the socket took
/// nothing, and what it had not taken by then is lost.
///
/// An HTTP/2 connection writes for all its streams, so a flush says nothing of
/// one stream's frames. There the cut waits for the connection to go quiet: a
/// whole [`CUT_QUIET`] in which its socket took nothing and does not refuse a
/// write, which a connection with frames it may send does not leave. At most
/// [`CUT_STALL_LIMIT`] from the cut, so that neither a connection kept busy by
/// other streams nor a client that stops reading holds it longer. Not a
/// guarantee: frames the client's flow control holds back count as nothing
/// left to send, and a runtime too busy to run the connection for that long
/// lets the cut go first.
///
/// Without `write_progress` the cut waits two pending polls, which on an idle
/// runtime lets the connection's task write what came before.
///
/// The cut is only delayed, never dropped.
pub fn receive_chunks(
    rx: StreamReceiver,
    write_progress: Option<Arc<WriteProgress>>,
) -> impl futures_util::Stream<Item = StreamChunk> + Send + Unpin + 'static {
    HeldBackCut {
        chunks: rx,
        write_progress,
        cut: None,
    }
}

/// A cut waiting on a connection goes anyway at the end of a window this long
/// in which the socket took nothing, and over HTTP/2 this long after it came.
pub const CUT_STALL_LIMIT: std::time::Duration = std::time::Duration::from_secs(10);

/// How long an HTTP/2 connection writes nothing, with its socket free, before
/// a cut held back takes it to have nothing left of the stream to send.
pub const CUT_QUIET: std::time::Duration = std::time::Duration::from_millis(50);

type Turns = std::pin::Pin<Box<dyn std::future::Future<Output = ()> + Send + Sync>>;

struct HeldBackCut {
    chunks: StreamReceiver,
    write_progress: Option<Arc<WriteProgress>>,
    cut: Option<(std::io::Error, Hold)>,
}

enum Hold {
    Turns(Turns),
    Flush {
        progress: Arc<WriteProgress>,
        /// The count as the cut arrived: any flush past it found hyper's
        /// buffer empty.
        flushed: u64,
        /// The count as the current stall window began.
        written: u64,
        stall: std::pin::Pin<Box<tokio::time::Sleep>>,
    },
    Quiet {
        progress: Arc<WriteProgress>,
        /// The count as the current quiet window began.
        written: u64,
        since: tokio::time::Instant,
        quiet: std::pin::Pin<Box<tokio::time::Sleep>>,
    },
}

impl Hold {
    fn new(write_progress: Option<Arc<WriteProgress>>) -> Self {
        match write_progress {
            Some(progress) if progress.is_http2() => Hold::Quiet {
                written: progress.written(),
                progress,
                since: tokio::time::Instant::now(),
                quiet: Box::pin(tokio::time::sleep(CUT_QUIET)),
            },
            Some(progress) => Hold::Flush {
                flushed: progress.flushed(),
                written: progress.written(),
                progress,
                stall: Box::pin(tokio::time::sleep(CUT_STALL_LIMIT)),
            },
            None => Hold::Turns(Box::pin(async {
                tokio::task::yield_now().await;
                tokio::task::yield_now().await;
            })),
        }
    }

    /// Ready once the cut may go.
    fn poll(&mut self, cx: &mut std::task::Context<'_>) -> std::task::Poll<()> {
        match self {
            Hold::Turns(turns) => turns.as_mut().poll(cx),
            Hold::Flush {
                progress,
                flushed,
                written,
                stall,
            } => {
                // Before reading the count, so that a flush completing in
                // between still wakes this task.
                progress.wake_on_flush(cx.waker());
                if progress.flushed() != *flushed {
                    return std::task::Poll::Ready(());
                }
                loop {
                    std::task::ready!(std::future::Future::poll(stall.as_mut(), cx));
                    let now = progress.written();
                    if now == *written {
                        return std::task::Poll::Ready(());
                    }
                    *written = now;
                    stall
                        .as_mut()
                        .reset(tokio::time::Instant::now() + CUT_STALL_LIMIT);
                }
            }
            Hold::Quiet {
                progress,
                written,
                since,
                quiet,
            } => loop {
                std::task::ready!(std::future::Future::poll(quiet.as_mut(), cx));
                let now = progress.written();
                if (now == *written && !progress.blocked()) || since.elapsed() >= CUT_STALL_LIMIT {
                    return std::task::Poll::Ready(());
                }
                *written = now;
                quiet
                    .as_mut()
                    .reset(tokio::time::Instant::now() + CUT_QUIET);
            },
        }
    }
}

impl futures_util::Stream for HeldBackCut {
    type Item = StreamChunk;

    fn poll_next(
        mut self: std::pin::Pin<&mut Self>,
        cx: &mut std::task::Context<'_>,
    ) -> std::task::Poll<Option<StreamChunk>> {
        let this = &mut *self;
        if this.cut.is_none() {
            match std::task::ready!(std::pin::Pin::new(&mut this.chunks).poll_next(cx)) {
                Some(Err(cut)) => this.cut = Some((cut, Hold::new(this.write_progress.take()))),
                other => return std::task::Poll::Ready(other),
            }
        }
        if let Some((_, hold)) = &mut this.cut {
            std::task::ready!(hold.poll(cx));
        }
        std::task::Poll::Ready(this.cut.take().map(|(cut, _)| Err(cut)))
    }
}

/// Unified response body type supporting both buffered and streaming responses.
/// Uses `std::io::Error` as the error type to be compatible with `ReaderStream`.
///
/// Buffered bytes stay inline because nearly every response is one, and boxing
/// them would cost each of those an allocation.
pub enum ResponseBody {
    Full(Full<Bytes>),
    Boxed(BoxBody<Bytes, std::io::Error>),
}

impl Body for ResponseBody {
    type Data = Bytes;
    type Error = std::io::Error;

    fn poll_frame(
        self: std::pin::Pin<&mut Self>,
        cx: &mut std::task::Context<'_>,
    ) -> std::task::Poll<Option<Result<Frame<Bytes>, std::io::Error>>> {
        match self.get_mut() {
            Self::Full(body) => std::pin::Pin::new(body)
                .poll_frame(cx)
                .map_err(|never| match never {}),
            Self::Boxed(body) => std::pin::Pin::new(body).poll_frame(cx),
        }
    }

    fn is_end_stream(&self) -> bool {
        match self {
            Self::Full(body) => body.is_end_stream(),
            Self::Boxed(body) => body.is_end_stream(),
        }
    }

    fn size_hint(&self) -> SizeHint {
        match self {
            Self::Full(body) => body.size_hint(),
            Self::Boxed(body) => body.size_hint(),
        }
    }
}

impl ResponseBody {
    /// A body that is not buffered bytes.
    pub fn boxed<B>(body: B) -> Self
    where
        B: Body<Data = Bytes, Error = std::io::Error> + Send + Sync + 'static,
    {
        Self::Boxed(BodyExt::boxed(body))
    }
}

/// Create a `ResponseBody` from a `Bytes` value (buffered, non-streaming).
#[inline]
pub fn full_body(bytes: Bytes) -> ResponseBody {
    ResponseBody::Full(Full::new(bytes))
}

/// Create a streaming `ResponseBody` from an optional first chunk and a
/// stream's queue. The first chunk (if non-empty) is sent before the queue's.
/// The body ends as the queue does: complete, or cut short as
/// [`receive_chunks`] holds the cut back.
pub fn stream_body(
    first_chunk: Bytes,
    rx: StreamReceiver,
    write_progress: Option<Arc<WriteProgress>>,
) -> ResponseBody {
    let rx_stream = receive_chunks(rx, write_progress);

    if first_chunk.is_empty() {
        ResponseBody::boxed(StreamBody::new(
            rx_stream.map(|r: Result<Bytes, std::io::Error>| r.map(Frame::data)),
        ))
    } else {
        let first =
            futures_util::stream::once(async move { Ok::<Bytes, std::io::Error>(first_chunk) });
        let combined = first.chain(rx_stream);
        ResponseBody::boxed(StreamBody::new(
            combined.map(|r: Result<Bytes, std::io::Error>| r.map(Frame::data)),
        ))
    }
}

/// Request sent from Tokio task to PHP worker thread.
#[derive(Debug)]
pub struct ScriptRequest {
    pub request_id: Arc<str>,
    pub script_path: Arc<Path>,
    pub method: Method,
    pub uri: Uri,
    pub headers: HeaderMap,
    pub body: Bytes,
    pub remote_addr: SocketAddr,
    pub document_root: Arc<PathBuf>,
    /// Where this request's script may live: the canonical document root plus
    /// the allowed symlink targets. The worker checks the opened script
    /// against it before handing the file to PHP.
    pub path_policy: Arc<crate::path_guard::PathPolicy>,
    /// Per-request cancellation state shared with the dispatch task.
    /// Holding an Arc on this side keeps the AtomicU8 alive even if
    /// the tokio future is dropped before the worker finishes.
    pub cancel_state: std::sync::Arc<crate::bridge::cancel::CancellationState>,
    /// W3C Trace Context: trace ID (32 hex chars, empty if tracing disabled).
    pub trace_id: Arc<str>,
    /// W3C Trace Context: span ID (16 hex chars, empty if tracing disabled).
    pub span_id: Arc<str>,
    /// W3C Trace Context: parent span ID (16 hex chars or empty).
    pub parent_span_id: Arc<str>,
    /// W3C Trace Context: the `traceparent` this hop hands on, sampled flag
    /// included (55 chars, empty if tracing disabled).
    pub traceparent: Arc<str>,
    /// Whether this request arrived over TLS.
    pub is_tls: bool,
    /// HTTP version of the request (e.g., HTTP/1.0, HTTP/1.1, HTTP/2).
    pub version: Version,
    /// Extra path after the script component (CGI `PATH_INFO`). In Traditional
    /// mode this is the segment after a `.php` prefix (e.g. `/user/42` for
    /// `/app.php/user/42`). In Framework mode it is set only when the request
    /// explicitly names the entry file with a trailing segment (`/index.php/news`
    /// → `/news`); an application route carries `None` and exposes the path via
    /// `REQUEST_URI`.
    pub path_info: Option<String>,
    /// Original protocol from trusted proxy (e.g. "https").
    /// Set from `Forwarded: proto=` or `X-Forwarded-Proto` header.
    pub forwarded_proto: Option<Arc<str>>,
    /// Original host from trusted proxy (e.g. "example.com:8443").
    /// Set from `Forwarded: host=` or `X-Forwarded-Host` header.
    pub forwarded_host: Option<Arc<str>>,
    /// Public port from a trusted proxy's `X-Forwarded-Port` header.
    /// Takes priority over the port suffix of `forwarded_host`/`Host` when
    /// building `SERVER_PORT`. `None` when the header is absent or invalid.
    pub forwarded_port: Option<u16>,
    /// Metadata for `$_SERVER['OXPHP_DENIED_*']` population — set only when
    /// this request was routed here by the `PHP_DENY_FALLBACK` script, after
    /// a `PHP_DENY_PATHS` match or a `.oxphpdeny` deny rule.
    /// Boxed behind `Arc` so the field stays 8 bytes when `None` (the
    /// dominant case) and the rare-path clone is one atomic increment
    /// instead of three String clones.
    pub denied_meta: Option<Arc<crate::config::DeniedMeta>>,
    /// Profiling mode selected for this request. The profiler plugin (or any
    /// future mode-aware plugin) writes this on the Tokio thread via
    /// `PluginRequestActions::set_profiling_mode`; the worker thread reads
    /// it and passes it into `ProfilingContext::reset` at RINIT.
    pub profiling_mode: crate::profiling::ProfilingMode,
}

impl ScriptRequest {
    /// The query string without its `?`, empty when there is none.
    pub fn query_string(&self) -> &str {
        self.uri.query().unwrap_or("")
    }
}

/// A PHP error captured during script execution (E_ERROR/E_WARNING/E_NOTICE, exceptions).
///
/// Distinct from `crate::plugin::PhpError` (enum for plugin-function call errors).
#[derive(Debug, Clone)]
pub struct PhpScriptError {
    /// Severity: "error", "warn", "info" (matches tracing level from error_type_str).
    pub level: &'static str,
    /// PHP error constant name: "E_ERROR", "E_WARNING", etc.
    pub error_type: &'static str,
    pub message: String,
    pub file: String,
    pub line: u32,
    /// Stack trace for exceptions and fatal errors.
    pub stacktrace: Option<String>,
    /// Real Throwable class when this entry is a captured unhandled exception.
    /// Worker mode pre-fills it from `EG(exception)->ce`; the traditional path
    /// fills it from a `zend_throw_exception_hook` snapshot taken at throw time.
    /// `None` only when the hook missed (e.g. an exception thrown without a stack
    /// frame) — then the class is parsed from `message` as a fallback — or for
    /// ordinary warnings/notices.
    pub exception_class: Option<String>,
}

/// The single unhandled exception (or fatal error) that failed a request,
/// normalized for export as an OTel `exception` event on the root span.
#[derive(Debug)]
pub struct CapturedException {
    /// `exception.type` — real Throwable class, or a synthetic name for a
    /// classless fatal (e.g. "E_ERROR").
    pub exception_type: String,
    pub message: Option<String>,
    pub stacktrace: Option<String>,
    pub file: Option<String>,
    pub line: Option<u32>,
}

/// Room a script's response keeps in its header map for what the response
/// handlers and compression add, so that adding them does not grow the map.
pub const HEADERS_ADDED_AFTER_SCRIPT: usize = 8;

/// Most distinct header names a script's response may carry; past it the
/// response is answered `500`. A header map holds at most 24,576 names
/// (`http` 1.4) and panics when an insert would go past that, so the bound
/// sits far enough below it that the response handlers and plugins, which add
/// headers after the script without counting, never meet a full map.
pub const MAX_SCRIPT_HEADER_NAMES: usize = 8192;

/// Response sent from PHP worker thread back to Tokio task.
pub struct ScriptResponse {
    pub status: u16,
    pub headers: HeaderMap,
    pub body: Bytes,
    /// The spool file holding the whole output, when it outgrew memory;
    /// `body` is then empty.
    pub spool: Option<Box<crate::php::response_spool::Spool>>,
    pub execution_time_us: u64,
    /// If Some, response is streaming: `body` is the first chunk (may be empty),
    /// subsequent chunks arrive through this queue, which ends it complete or
    /// cut short.
    pub stream_rx: Option<StreamReceiver>,
    /// PHP errors captured during script execution.
    ///
    /// For a streaming (or `finish_request()` early-sent) response this is the
    /// snapshot taken when the headers went out — empty at header time for a
    /// stream, since the script has barely started. Errors accumulated for the
    /// rest of the stream are not delivered to the dispatch side (a documented
    /// streaming boundary); the common non-streaming response's `errors` is final.
    pub errors: Vec<PhpScriptError>,
    /// Finalized span tree for the request. Produced by `ProfilingContext::finalize()` on the
    /// PHP worker thread. `None` when APM is disabled or no spans were created.
    pub profile_tree: Option<std::sync::Arc<crate::profiling::SpanTree>>,
    /// The span tree of a response sent before its script ended
    /// (`oxphp_finish_request()`, a stream), which is finalized only when the
    /// script ends. `None` on every other response.
    pub late_profile_tree: Option<crate::profiling::LateSpanTree>,
    /// Cancellation reason observed at response-send time, mirrored from
    /// the per-request `CancellationState`. 0 = no cancellation.
    ///
    /// It shapes the response — a drain reply gets a `Retry-After` — and
    /// nothing else. `oxphp_request_cancelled_total{reason}` is counted from
    /// the cancellation state directly, by the abort guard, since the
    /// commonest cancellation of all produces no response for this field to
    /// travel on.
    pub cancel_reason: u8,
    /// Set on the answers admission gives in place of a worker: every
    /// admission refusal, whatever its reason (overload, shutdown, a dead
    /// pool), and the queue's `499` for a request a worker reached past its
    /// budget, its client gone. `shed_reason` marks the refusals alone. The
    /// `499`s the dispatch side answers itself, at the gate and on the queue
    /// deadline, carry neither: `rejected` there already keeps them out of the
    /// histogram.
    ///
    /// Mirrored to the dispatch side like `cancel_reason`, because an answer
    /// decided on a worker thread (a request reached past its queue deadline)
    /// is otherwise indistinguishable from a 529 the application returned. It
    /// keeps those out of `oxphp_queue_wait_us`: the wait behind them is by
    /// definition the one that ended in no pickup, so recording it would
    /// leave the histogram measuring failures alongside the queueing it is
    /// named for.
    pub refused: bool,
    /// Why admission refused this request, on every answer counted in
    /// `oxphp_admission_refused_total` and on nothing else — so a `529` the
    /// application returned itself carries none.
    ///
    /// Travels with the answer because the answer is all that reaches the
    /// dispatch side: overload is refused on the dispatch side and on worker
    /// threads alike, and every one of those refusals answers the same `529`.
    pub shed_reason: Option<crate::executor::admission::ShedReason>,
    /// The route template the script set with `oxphp_apm_route()` before this
    /// response left; `None` when it set none, and on every answer no script
    /// gave.
    pub route: Option<Box<str>>,
}

impl std::fmt::Debug for ScriptResponse {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("ScriptResponse")
            .field("status", &self.status)
            .field("headers", &self.headers)
            .field("body_len", &self.body.len())
            .field("spooled", &self.spool.is_some())
            .field("execution_time_us", &self.execution_time_us)
            .field("streaming", &self.stream_rx.is_some())
            .field("errors_count", &self.errors.len())
            .field("has_profile_tree", &self.profile_tree.is_some())
            .field("has_late_profile_tree", &self.late_profile_tree.is_some())
            .field("route", &self.route)
            .finish()
    }
}

impl Default for ScriptResponse {
    fn default() -> Self {
        Self {
            status: 200,
            headers: HeaderMap::new(),
            body: Bytes::new(),
            spool: None,
            execution_time_us: 0,
            stream_rx: None,
            errors: Vec::new(),
            profile_tree: None,
            late_profile_tree: None,
            cancel_reason: 0,
            refused: false,
            shed_reason: None,
            route: None,
        }
    }
}

impl ScriptResponse {
    /// 499 Client Closed Request — nginx convention for "client gave up".
    /// Used by the worker fast-path when a queued request's client has
    /// disconnected before any PHP runs.
    pub fn client_closed() -> Self {
        Self {
            status: 499,
            cancel_reason: crate::bridge::cancel::CancelReason::ClientAbort as u8,
            ..Default::default()
        }
    }

    /// The same 499, for a queued request whose budget ran out before any
    /// worker reached it.
    ///
    /// `refused` because of the one thing that flag gates: the wait behind
    /// this answer ended with nothing picked up, so it is not a pickup
    /// latency and does not belong in `oxphp_queue_wait_us` — exactly as it
    /// would not had the same wait ended in a 529. What separates the two is
    /// the refusal *count*, which this answer stays out of: there was nobody
    /// left to refuse.
    ///
    /// Distinct from `client_closed()` because that one is also sent to a
    /// departed client whose request a worker *had* picked up, and that wait
    /// is a pickup latency like any other.
    pub fn client_closed_unpicked() -> Self {
        Self {
            refused: true,
            ..Self::client_closed()
        }
    }

    /// The answer for a request cancelled after a worker took it and before
    /// any of its PHP ran. A drain past its deadline gets `503`, as a request
    /// it cuts short inside PHP does when nothing set another status, and the
    /// connection adds the drain's `Retry-After`; anything else is a client
    /// that left. The other reasons are set only while PHP runs.
    pub fn cancelled_before_start(reason: crate::bridge::cancel::CancelReason) -> Self {
        match reason {
            crate::bridge::cancel::CancelReason::Shutdown => Self {
                status: 503,
                cancel_reason: reason as u8,
                ..Default::default()
            },
            _ => Self::client_closed(),
        }
    }

    /// 529 body shared by every path that refuses for overload — the fail-fast
    /// shed, a wait budget that ran out at the gate or in the queue, and the
    /// worker-side pickup check — so they cannot drift apart.
    ///
    /// Lives here rather than beside the pool because the dispatch task
    /// answers with it too, and that task is compiled whether or not PHP is.
    ///
    /// Takes the reason so that none of those paths can answer without
    /// naming it.
    pub fn overloaded(reason: crate::executor::admission::ShedReason) -> Self {
        Self {
            status: 529,
            headers: HeaderMap::from_iter([
                (
                    HeaderName::from_static("content-type"),
                    HeaderValue::from_static("text/plain; charset=utf-8"),
                ),
                (
                    HeaderName::from_static("retry-after"),
                    HeaderValue::from_static("3"),
                ),
            ]),
            body: Bytes::from_static(b"Site is overloaded"),
            refused: true,
            shed_reason: Some(reason),
            ..Default::default()
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_script_response_default() {
        let resp = ScriptResponse::default();
        assert_eq!(resp.status, 200);
        assert!(resp.headers.is_empty());
        assert!(resp.body.is_empty());
        assert_eq!(resp.execution_time_us, 0);
        assert!(resp.stream_rx.is_none());
        assert!(resp.errors.is_empty());
    }

    #[test]
    fn a_drain_cut_before_any_php_ran_is_answered_as_the_drain_answers() {
        use crate::bridge::cancel::CancelReason;
        let cut = ScriptResponse::cancelled_before_start(CancelReason::Shutdown);
        assert_eq!(
            (cut.status, cut.cancel_reason),
            (503, CancelReason::Shutdown as u8),
            "not a 499: the client is still there, and is owed the retry window"
        );
        let left = ScriptResponse::cancelled_before_start(CancelReason::ClientAbort);
        assert_eq!(
            (left.status, left.cancel_reason),
            (499, CancelReason::ClientAbort as u8)
        );
    }

    #[tokio::test]
    async fn test_stream_body_with_first_chunk() {
        let (mut tx, rx) = crate::php::stream_wait::stream_queue();
        tx.try_room(6)
            .ok()
            .unwrap()
            .send(Bytes::from_static(b"chunk2"));
        tx.finish(None, false);

        let body = stream_body(Bytes::from_static(b"chunk1"), rx, None);
        let collected = body.collect().await.unwrap().to_bytes();
        assert_eq!(&collected[..], b"chunk1chunk2");
    }

    #[tokio::test]
    async fn test_stream_body_empty_first_chunk() {
        let (tx, rx) = crate::php::stream_wait::stream_queue();
        tx.finish(Some(Bytes::from_static(b"only")), false);

        let body = stream_body(Bytes::new(), rx, None);
        let collected = body.collect().await.unwrap().to_bytes();
        assert_eq!(&collected[..], b"only");
    }

    #[tokio::test]
    async fn test_stream_body_empty() {
        let (tx, rx) = crate::php::stream_wait::stream_queue();
        tx.finish(None, false);

        let body = stream_body(Bytes::new(), rx, None);
        let collected = body.collect().await.unwrap().to_bytes();
        assert!(collected.is_empty());
    }

    #[tokio::test]
    async fn a_stream_whose_sender_went_without_finishing_it_is_cut() {
        let (mut tx, rx) = crate::php::stream_wait::stream_queue();
        tx.try_room(4)
            .ok()
            .unwrap()
            .send(Bytes::from_static(b"part"));
        drop(tx);

        let err = stream_body(Bytes::new(), rx, None).collect().await.err();
        assert!(err.is_some_and(|e| e.get_ref().is_some_and(|inner| inner.is::<ResponseCut>())));
    }

    /// A socket that takes every write (`true`), or refuses every write, as
    /// one whose client has stopped reading (`false`).
    struct Socket(bool);

    impl tokio::io::AsyncWrite for Socket {
        fn poll_write(
            self: std::pin::Pin<&mut Self>,
            _: &mut std::task::Context<'_>,
            buf: &[u8],
        ) -> std::task::Poll<std::io::Result<usize>> {
            if self.0 {
                std::task::Poll::Ready(Ok(buf.len()))
            } else {
                std::task::Poll::Pending
            }
        }

        fn poll_flush(
            self: std::pin::Pin<&mut Self>,
            _: &mut std::task::Context<'_>,
        ) -> std::task::Poll<std::io::Result<()>> {
            std::task::Poll::Ready(Ok(()))
        }

        fn poll_shutdown(
            self: std::pin::Pin<&mut Self>,
            _: &mut std::task::Context<'_>,
        ) -> std::task::Poll<std::io::Result<()>> {
            std::task::Poll::Ready(Ok(()))
        }
    }

    /// Writes a frame to `socket` and returns how the write went.
    async fn write_frame(
        socket: &mut crate::server::write_progress::ProgressIo<Socket>,
    ) -> std::task::Poll<std::io::Result<usize>> {
        std::future::poll_fn(|cx| {
            std::task::Poll::Ready(tokio::io::AsyncWrite::poll_write(
                std::pin::Pin::new(&mut *socket),
                cx,
                b"frame",
            ))
        })
        .await
    }

    fn is_cut(frame: Option<Result<Frame<Bytes>, std::io::Error>>) -> bool {
        frame.is_some_and(|frame| {
            frame
                .err()
                .is_some_and(|e| e.get_ref().is_some_and(|inner| inner.is::<ResponseCut>()))
        })
    }

    #[tokio::test(start_paused = true)]
    async fn an_http2_cut_waits_while_the_socket_refuses_writes_up_to_the_stall_limit() {
        let progress = WriteProgress::new();
        progress.mark_http2();
        let mut socket =
            crate::server::write_progress::ProgressIo::new(Socket(false), Arc::clone(&progress));
        assert!(write_frame(&mut socket).await.is_pending() && progress.blocked());

        let (tx, rx) = crate::php::stream_wait::stream_queue();
        tx.finish(None, true);
        let mut body = stream_body(Bytes::new(), rx, Some(progress));
        let held = CUT_STALL_LIMIT - std::time::Duration::from_secs(1);
        assert!(
            tokio::time::timeout(held, body.frame()).await.is_err(),
            "the cut went while the socket still refused the connection's writes"
        );
        let end = tokio::time::timeout(std::time::Duration::from_secs(2), body.frame())
            .await
            .expect("the cut waited past the stall limit");
        assert!(is_cut(end));
    }

    /// Writes the socket took within the last [`CUT_QUIET`] hold the cut even
    /// at a moment it refuses none, as between a connection's frames.
    #[tokio::test(start_paused = true)]
    async fn an_http2_cut_waits_while_the_connection_keeps_writing() {
        let progress = WriteProgress::new();
        progress.mark_http2();
        let mut socket =
            crate::server::write_progress::ProgressIo::new(Socket(true), Arc::clone(&progress));

        let (tx, rx) = crate::php::stream_wait::stream_queue();
        tx.finish(None, true);
        let mut body = stream_body(Bytes::new(), rx, Some(progress));
        let pace = CUT_QUIET * 3 / 5;
        for _ in 0..10 {
            assert!(
                tokio::time::timeout(pace, body.frame()).await.is_err(),
                "the cut went while the connection still wrote"
            );
            assert!(write_frame(&mut socket).await.is_ready());
        }
        let end = tokio::time::timeout(CUT_QUIET * 3, body.frame())
            .await
            .expect("the cut waited once the connection went quiet");
        assert!(is_cut(end));
    }
}
