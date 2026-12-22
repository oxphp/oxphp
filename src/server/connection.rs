use std::convert::Infallible;
use std::net::SocketAddr;
use std::time::Instant;

use bytes::Bytes;
use http::{header, Method, Request, Response, StatusCode};
use http_body_util::{BodyExt, Limited};
use hyper::body::Body as _;
use hyper::body::Incoming;

use crate::bridge::cancel::{CancelReason, CancellationState};
use crate::events::{MetadataEntry, RequestComplete, RequestReceived, ResponseBuilding};
use crate::executor::ExecuteResult;
use crate::metrics::Metrics;
use crate::php::response_spool;
use crate::php::worker_registry::cancel_request;
use crate::request_origin::{self, metadata as origin_keys};
use crate::server::compression;
use crate::server::response::static_file;
use crate::server::routing::RouteResult;
use crate::server::write_progress::WriteProgress;
use crate::server::Server;
use crate::trace_context::metadata as trace_keys;
use crate::types::{full_body, ResponseBody, ScriptRequest};

/// Maximum request body size for POST/PUT/PATCH (10 MB).
const MAX_REQUEST_BODY: usize = 10 * 1024 * 1024;

/// Returns true if the method defines semantics for a request body.
/// Used in tests; hot path in dispatch_request inlines the check to reuse `is_query`.
#[cfg(test)]
fn method_expects_body(method: &Method) -> bool {
    matches!(
        *method,
        Method::POST | Method::PUT | Method::PATCH | Method::DELETE
    ) || is_query_method(method)
}

/// Returns true if the method is QUERY (RFC 10008).
fn is_query_method(method: &Method) -> bool {
    method.as_str() == "QUERY"
}

/// Give a request the `Host` header the authority of its target names.
///
/// hyper puts that authority in the request URI and not among the headers,
/// while `$_SERVER['HTTP_HOST']`, `SERVER_NAME`, `SERVER_PORT` and the request
/// object's `host()` are read from `Host`, the last three unless a trusted
/// proxy forwards a host. An HTTP/2 request carries it in the `:authority`
/// pseudo-header, and RFC 9113 section 8.3.1 forbids taking the target from a
/// `Host` field when `:authority` is present. An HTTP/1.x request carries it
/// in an absolute-form target (`GET http://example.com/ HTTP/1.1`), and RFC
/// 9112 section 3.2.2 has an origin server ignore the `Host` header next to
/// one. Either way the authority replaces a `Host` sent with it, less the
/// userinfo it may carry before an `@`, which RFC 9112 section 3.2 leaves out
/// of `Host`.
///
/// The URI parser also finds an authority in an HTTP/1.x target with no
/// scheme: the authority-form `CONNECT example.com:443`, and a malformed
/// target with no leading `/` such as `index.php`. That rule covers neither,
/// and their `Host` stays as it came; the first is refused further on as a
/// `CONNECT`, the second by `check_request_target`.
///
/// The URI parser lets through an authority whose host is empty, such as
/// `:80`, and RFC 9110 sections 4.2.1 and 4.2.2 have a recipient reject an
/// `http` or `https` URI like that. It names no host to take, and the request
/// is refused, an HTTP/2 `CONNECT` naming none included. It also lets through
/// a port that is no number, as in `http://a.example:abc/`, and a host or port
/// [`host_is_valid`] refuses in a `Host` header is refused here too.
///
/// Over HTTP/2 a server may also treat a `Host` naming another host as
/// malformed: that request is refused, as nginx refuses it. Host names are
/// compared without regard to case; ports are compared as written. HTTP/1.x
/// has no such rule, and its `Host` is not compared with the target's.
///
/// `Err` holds the status and body of the refusal.
fn host_from_authority(
    parts: &mut http::request::Parts,
) -> Result<(), (StatusCode, &'static [u8])> {
    let Some(host) = request_origin::target_authority(&parts.uri, parts.version) else {
        return Ok(());
    };
    if parts.uri.host().is_some_and(str::is_empty) {
        return Err((
            StatusCode::BAD_REQUEST,
            b"400 Bad Request: empty host in the request target",
        ));
    }
    if !host_is_valid(host.as_bytes()) {
        return Err((
            StatusCode::BAD_REQUEST,
            b"400 Bad Request: invalid host in the request target",
        ));
    }
    if parts.version == http::Version::HTTP_2
        && parts
            .headers
            .get_all(header::HOST)
            .iter()
            .any(|line| !line.as_bytes().eq_ignore_ascii_case(host.as_bytes()))
    {
        return Err((
            StatusCode::BAD_REQUEST,
            b"400 Bad Request: Host does not match the host and port in :authority",
        ));
    }
    // An authority is printable ASCII, which a field value always accepts.
    if let Ok(value) = header::HeaderValue::from_str(host) {
        // `insert` panics when the map has to grow and cannot, even with `Host`
        // in it (http 1.4).
        if parts.headers.try_insert(header::HOST, value).is_err() {
            return Err((
                StatusCode::REQUEST_HEADER_FIELDS_TOO_LARGE,
                b"431 Request Header Fields Too Large: too many header fields",
            ));
        }
    }
    Ok(())
}

/// Whether `value` is `uri-host [ ":" port ]`, the `Host` grammar of RFC 9110
/// section 7.2, with a host that is not empty, as RFC 9110 section 4.2.1 has
/// it for every `http` and `https` URI.
///
/// The host is a reg-name, which an IPv4 address also is, or an IP literal in
/// brackets (RFC 3986 section 3.2.2): an IPv6 address or an IPvFuture.
/// `Ipv6Addr`'s parser takes the IPv6address forms of RFC 3986, none of which
/// has a zone identifier, and nothing else (Rust 1.91.1,
/// `core/src/net/parser.rs`). The port may be empty, as RFC 3986 section
/// 3.2.3 allows, and is otherwise a number up to 65535.
fn host_is_valid(value: &[u8]) -> bool {
    let unreserved_or_sub_delim =
        |b: u8| b.is_ascii_alphanumeric() || b"-._~!$&'()*+,;=".contains(&b);
    let port = if let Some(literal) = value.strip_prefix(b"[") {
        let Some(end) = literal.iter().position(|&b| b == b']') else {
            return false;
        };
        let ip_literal = match &literal[..end] {
            [b'v' | b'V', future @ ..] => {
                future.iter().position(|&b| b == b'.').is_some_and(|dot| {
                    let (version, address) = (&future[..dot], &future[dot + 1..]);
                    !version.is_empty()
                        && version.iter().all(u8::is_ascii_hexdigit)
                        && !address.is_empty()
                        && address
                            .iter()
                            .all(|&b| unreserved_or_sub_delim(b) || b == b':')
                })
            }
            content => std::str::from_utf8(content)
                .is_ok_and(|text| text.parse::<std::net::Ipv6Addr>().is_ok()),
        };
        if !ip_literal {
            return false;
        }
        &literal[end + 1..]
    } else {
        let end = value.iter().position(|&b| b == b':');
        let (mut name, port) = value.split_at(end.unwrap_or(value.len()));
        if name.is_empty() {
            return false;
        }
        while let Some((&b, rest)) = name.split_first() {
            name = match (b, rest) {
                (b'%', [high, low, rest @ ..])
                    if high.is_ascii_hexdigit() && low.is_ascii_hexdigit() =>
                {
                    rest
                }
                _ if unreserved_or_sub_delim(b) => rest,
                _ => return false,
            };
        }
        port
    };
    match port {
        [] => true,
        [b':', digits @ ..] => digits
            .iter()
            .try_fold(0u16, |port, &digit| {
                digit.is_ascii_digit().then_some(())?;
                port.checked_mul(10)?.checked_add(u16::from(digit - b'0'))
            })
            .is_some(),
        _ => false,
    }
}

/// Refuse a request whose `Host` RFC 9112 section 3.2 has a server answer with
/// `400`: one sent on more than one line or with a value [`host_is_valid`]
/// refuses, whatever the version, and none at all in an HTTP/1.1 request.
/// RFC 9110 section 7.2 lets a client leave `Host` out only when it sends the
/// host as an `:authority` pseudo-header, so an HTTP/2 request with neither
/// is refused as well. One with an `:authority` is left to `host_from_authority`,
/// which takes the host from it and holds `Host` to it.
///
/// A refused request gets a `400` with the body this returns.
fn check_host(parts: &http::request::Parts) -> Result<(), &'static [u8]> {
    if parts.version == http::Version::HTTP_2 && parts.uri.authority().is_some() {
        return Ok(());
    }
    let mut lines = parts.headers.get_all(header::HOST).iter();
    match (lines.next(), lines.next()) {
        (None, _) if parts.version <= http::Version::HTTP_10 => Ok(()),
        (None, _) => Err(b"400 Bad Request: missing Host header"),
        (Some(_), Some(_)) => Err(b"400 Bad Request: more than one Host header"),
        (Some(value), None) if host_is_valid(value.as_bytes()) => Ok(()),
        (Some(_), None) => Err(b"400 Bad Request: invalid Host header"),
    }
}

/// Refuse a request target in none of the forms its method may take, or an
/// absolute URI with no host, and give an absolute-form target with an empty
/// path the path `/`.
///
/// RFC 9112 section 3.2 gives an HTTP/1.x request target four forms: a path
/// starting with `/` (origin-form), an absolute URI (absolute-form), the
/// `host:port` of a `CONNECT` (authority-form) and the `*` of a server-wide
/// `OPTIONS` (asterisk-form). The URI parser takes `*` with any method, and
/// reads any other target with neither a leading `/` nor a `scheme://` as an
/// authority-form one, whatever the method, where it parses as one at all:
/// `index.php`, `mailto:u@x` and `:80` get through. Of these `mailto:u@x` is
/// an absolute URI, but one with no host, which RFC 9110 sections 4.2.1 and
/// 4.2.2 give every `http` and `https` URI. An HTTP/2 request carries
/// the target in `:path`, which RFC 9113 section 8.3.1 has start with `/`
/// unless it is the `*` of an `OPTIONS`; the HTTP/2 layer does not look at how
/// it starts, and lets a request with no `:authority` leave it out. A `:path`
/// holding only a fragment reaches this as an empty one, which is refused
/// without an `:authority` and read as `/` with one.
/// RFC 9112 section 3 has a server answer an invalid request line with `400`
/// or a redirect rather than correct it and serve the request, and nginx
/// refuses every one of these with `400`, `OPTIONS *` too. A `CONNECT` has
/// been answered by the time this runs, so its authority-form target never
/// gets here.
///
/// An absolute-form target may have an empty path, as `http://example.com?x=1`
/// has. The same request in origin-form carries the path `/`, which RFC 9112
/// section 3.2.1 has a client send for an empty one, so the path and query
/// become `/?x=1` and `REQUEST_URI` starts with a `/` as it does for that
/// request; the path the router and the request object read was `/` already.
/// An empty path with no query reads as `/` as it is, the server-wide
/// `OPTIONS` of RFC 9112 section 3.2.4 among them, and is left alone.
///
/// A refused request gets a `400` with the body this returns.
fn check_request_target(parts: &mut http::request::Parts) -> Result<(), &'static [u8]> {
    const INVALID: &[u8] = b"400 Bad Request: invalid request target";
    // None for an authority with no scheme in front of it.
    let Some(target) = parts.uri.path_and_query().map(|pq| pq.as_str()) else {
        return Err(INVALID);
    };
    if target == "*" {
        return if parts.method == Method::OPTIONS {
            Ok(())
        } else {
            Err(INVALID)
        };
    }
    // An empty path and query reads as `/` here. Over HTTP/2 it also comes of
    // a `:path` left out, which the HTTP/2 layer allows without an
    // `:authority`, or of one holding only a fragment, which the parser drops;
    // without an `:authority` such a URI has no path at all.
    if target.starts_with('/') && !parts.uri.path().is_empty() {
        return Ok(());
    }
    if parts.version == http::Version::HTTP_2 {
        return Err(INVALID);
    }
    // Over HTTP/1.x what is left is an absolute-form target whose authority is
    // followed by a query: the parser ends the authority at a `/`, `?` or `#`
    // and drops the fragment, and an empty path and query reads as `/`. A `/`
    // in front of a query that parsed is a path and query that parses, and a
    // scheme and an authority with it make a URI.
    let path_and_query = format!("/{target}");
    let mut uri = parts.uri.clone().into_parts();
    if let Ok(path_and_query) = path_and_query.parse() {
        uri.path_and_query = Some(path_and_query);
        if let Ok(uri) = http::Uri::from_parts(uri) {
            parts.uri = uri;
        }
    }
    Ok(())
}

/// True when `method` is QUERY but the request carries no `Content-Type`.
/// Per RFC 10008 §4 such a request lacks media-type information and is
/// malformed, so it is rejected with a 4xx (we use 400 Bad Request). 415
/// (Unsupported Media Type) is reserved for a Content-Type that is present
/// but unsupported, not for a missing one.
fn query_lacks_content_type(method: &Method, headers: &http::HeaderMap) -> bool {
    is_query_method(method) && !headers.contains_key(http::header::CONTENT_TYPE)
}

/// A metadata value, empty if the key is absent. `Arc::default()` holds the
/// empty text without an allocation.
#[inline]
fn metadata_shared(metadata: &[MetadataEntry], key: &str) -> std::sync::Arc<str> {
    metadata
        .iter()
        .find(|(k, _)| k == key)
        .map_or_else(std::sync::Arc::default, |(_, v)| v.clone())
}

/// Parse Content-Length from raw bytes without UTF-8 validation.
/// Content-Length is always ASCII digits — no need for `to_str()` + `parse()`.
fn parse_content_length(bytes: &[u8]) -> Option<usize> {
    if bytes.is_empty() || bytes.len() > 20 {
        return None;
    }
    let mut n: usize = 0;
    for &b in bytes {
        let d = b.wrapping_sub(b'0');
        if d > 9 {
            return None;
        }
        n = n.checked_mul(10)?.checked_add(d as usize)?;
    }
    Some(n)
}

/// Drop-guard that fires `cancel_request(state, ClientAbort)` if the
/// dispatch future is dropped before completing. Disarmed via
/// `disarm()` once the future has returned a result.
///
/// It is also where `oxphp_request_cancelled_total` is incremented, once per
/// guard and for whatever reason the cell ends up holding. The guard is the
/// one thing a cancelled request cannot get past: `disarm()` takes `self`, so
/// `Drop` runs on the path where the dispatch returned normally too, and the
/// reason it reads there is whatever the worker stored. And where a client
/// abort takes the request future out from under the dispatch, the dispatch
/// never returns at all — so counting anywhere downstream of it misses
/// exactly the case the counter exists for.
///
/// What bounds it is the dispatch scope, not the response. A response sent
/// early — a stream, or `oxphp_finish_request()` — leaves that scope while
/// the handler is still running, so a cancellation raised afterwards (a
/// stream's flush finding its client gone, say) is read by nothing: not here,
/// the guard having already gone, and nowhere else either. That gap is older
/// than this guard — the site that used to count read the same zero off the
/// early-sent response — and is tracked on its own.
struct ClientAbortGuard<'a> {
    state: std::sync::Arc<CancellationState>,
    metrics: &'a Metrics,
    /// The reason carried by the answer this request got, where it got one.
    answered: Option<u8>,
}

impl<'a> ClientAbortGuard<'a> {
    fn new(state: std::sync::Arc<CancellationState>, metrics: &'a Metrics) -> Self {
        Self {
            state,
            metrics,
            answered: None,
        }
    }

    /// `mark_done()` IS the disarm — `Drop` below stops cancelling on the
    /// flag. It still counts: a request the worker cancelled itself
    /// (`Timeout`, `Shutdown`) comes back through here.
    ///
    /// What it counts is `answered` — the reason on the response that came
    /// back — and not the cell as it reads at this moment. The two differ
    /// for a window the worker opens on every request: it publishes its
    /// response and only then unregisters, so a drain sweep arriving between
    /// the two writes into the cell of a request that has already been
    /// answered `200`, and reading the cell here would file that request
    /// under `shutdown`. The response is also simply the better authority —
    /// it is what the client got, and what the status beside it was chosen
    /// from.
    ///
    /// `None` means no response at all reached this scope: a static file or
    /// a `404`, which never had a cell to fill, or a worker whose channel
    /// was dropped out from under the request, where the cell is the only
    /// account of what happened. Those fall through to it.
    fn disarm(mut self, answered: Option<u8>) {
        self.state.mark_done();
        self.answered = answered;
    }
}

impl Drop for ClientAbortGuard<'_> {
    fn drop(&mut self) {
        if !self.state.is_done() {
            cancel_request(&self.state, CancelReason::ClientAbort);
        }
        // `None` is the ordinary case and `observe_cancelled` ignores it.
        let reason = self.answered.unwrap_or_else(|| self.state.get() as u8);
        self.metrics.observe_cancelled(reason);
    }
}

/// Handle a single HTTP request with event-driven pipeline.
///
/// `closed_rx` is signalled by the owning connection when hyper's
/// `serve_connection` returns. Racing the dispatch against it lets us
/// cancel in-flight workers on HTTP/2 stream resets and HTTP/1.1
/// between-request closes.
///
/// A close that arrives while this handler is still running is not one of
/// those, and needs nothing from this select: hyper keeps reading the socket
/// for exactly that case, so an EOF mid-message ends the connection and drops
/// this future with it, which fires the guard below.
///
/// That rests on hyper having nothing pending on the request body — it reads
/// the socket only once the body is done with. `dispatch_request` collects the
/// bodies it expects before dispatching, so by then there is nothing left to
/// read; a message carrying a body this server never reads (a `GET` with one,
/// or a method it does not buffer) parks hyper on the body channel instead,
/// and the close is not seen until the handler returns. Nor is it seen while a
/// pipelined next request sits unread in hyper's buffer.
///
/// A client that stops waiting without closing — a dropped route, or a caller
/// that abandons the response and holds the socket open — sends nothing to
/// detect on any protocol, and its request runs to completion for nobody.
pub async fn handle_request(
    req: Request<Incoming>,
    server: &Server,
    remote_addr: SocketAddr,
    mut closed_rx: tokio::sync::watch::Receiver<bool>,
    write_progress: Option<std::sync::Arc<WriteProgress>>,
) -> Result<Response<ResponseBody>, Infallible> {
    let start = Instant::now();
    let (mut parts, body) = req.into_parts();
    // Before `RequestReceived`: plugins read their cookies there.
    crate::plugin::cookies::join_cookie_field_lines(&mut parts.headers);

    // Weigh Accept-Encoding before parts are consumed by the pipeline, and
    // without allocating for the one field line every client actually sends.
    // Which coding wins depends on where the bytes are headed, so the weights
    // are kept and resolved separately on each path.
    let accepted = compression::Acceptable::from_headers(&parts.headers, server.compression);

    // ── RequestReceived event ──
    // Handlers: RequestIdGenerator (-100), TrustedProxyHandler (-80),
    //           RateLimitHandler (-50), MetricsRequestHandler (0)
    let mut received_event = RequestReceived {
        parts,
        remote_addr,
        request_id: std::sync::Arc::default(),
        early_response: None,
        // Everything that adds an entry is off by default, and an empty `Vec`
        // allocates nothing, so requests that have none pay nothing for this.
        metadata: Vec::new(),
        profiling_mode: None,
    };
    server.dispatcher.dispatch(&mut received_event);

    // Read back remote_addr — TrustedProxyHandler may have overwritten it
    // with the real client IP extracted from Forwarded / X-Forwarded-For.
    let remote_addr = received_event.remote_addr;

    // Take ownership — no clone
    let request_id = std::mem::take(&mut received_event.request_id);
    let metadata = std::mem::take(&mut received_event.metadata);
    let profiling_mode = received_event.profiling_mode;

    // Check for early response (e.g., 429 from rate limiter)
    if let Some(early_resp) = received_event.early_response {
        let status = early_resp.status().as_u16();
        let response_size = early_resp.body().size_hint().exact().unwrap_or(0);
        let elapsed = start.elapsed();

        // Dispatch RequestComplete for the early response
        let mut complete_event = RequestComplete {
            request_id,
            method: received_event.parts.method.clone(),
            uri: received_event.parts.uri.clone(),
            status,
            duration: elapsed,
            remote_addr,
            request_body_size: 0,
            response_size,
            metadata,
            php_errors: Vec::new(),
            profile_tree: None,
            late_profile_tree: None,
            queue_wait_us: None,
            php_exec_us: None,
            shed_reason: None,
            route: None,
            user_agent: received_event
                .parts
                .headers
                .get(header::USER_AGENT)
                .cloned(),
            host: received_event.parts.headers.get(header::HOST).cloned(),
            version: received_event.parts.version,
            is_tls: server.is_tls(),
        };
        server.dispatcher.dispatch(&mut complete_event);

        return Ok(early_resp);
    }

    let mut parts = received_event.parts;
    // Clone method (cheap enum copy) and URI (shares its bytes) before parts
    // are consumed
    let method = parts.method.clone();
    let uri = parts.uri.clone();
    // The headers go to the executor with the request. Cloning the value
    // shares its bytes rather than copying them.
    let user_agent = parts.headers.get(header::USER_AGENT).cloned();
    let host = parts.headers.get(header::HOST).cloned();
    let version = parts.version;
    crate::plugin::cookies::strip_plugin_cookies(&mut parts);

    // Per-request cancellation state. Worker holds one Arc (stashed in its
    // TLS slot); this scope holds the other through the ClientAbortGuard,
    // so the byte the bridge reads is alive even if either side drops first.
    let cancel_state = std::sync::Arc::new(CancellationState::new());

    // Race the dispatch against the connection-closed watch in an inner
    // scope so the pinned dispatch future (which borrows `request_id`,
    // `metadata`, `server`) is fully dropped before those values are moved
    // into `RequestComplete` / `ResponseBuilding` below.
    let result = {
        let dispatch = dispatch_request(
            parts,
            body,
            server,
            remote_addr,
            &request_id,
            &metadata,
            profiling_mode,
            cancel_state.clone(),
            accepted.artifact(),
            write_progress,
        );

        // Drop guard fires cancel_request(ClientAbort) if the dispatch future
        // is dropped before completing (hyper saw the client go away). Disarmed
        // on the success path. Declared after `dispatch` so on a future-drop
        // its Drop runs after the dispatch local has already gone.
        let guard = ClientAbortGuard::new(cancel_state, &server.metrics);

        // If the connection ends first (HTTP/2 stream RST, HTTP/1.1 close
        // between requests, or any other serve_connection completion), drop
        // the guard to fire cancel_request(ClientAbort) on the worker, then
        // keep awaiting the dispatch so the worker can ship its (likely
        // 499 / 500) response.
        tokio::pin!(dispatch);
        tokio::select! {
            biased;
            r = &mut dispatch => {
                guard.disarm(r.as_ref().ok().and_then(|(_, _, exec)| exec.cancel_reason));
                r
            }
            _ = closed_rx.changed() => {
                // Fires cancel_request(ClientAbort) via Drop on the worker side.
                drop(guard);
                // Wait for the worker to actually finish so we get a real
                // response back instead of synthesising one and racing the
                // worker.
                dispatch.await
            }
        }
    };

    let (response, request_body_size, mut php_exec) = match result {
        Ok((resp, body_size, exec)) => (resp, body_size, exec),
        Err(e) => {
            tracing::error!(error = %e, path = %uri.path(), request_id = %request_id, "Internal server error");
            (
                Response::builder()
                    .status(StatusCode::INTERNAL_SERVER_ERROR)
                    .header(header::CONTENT_TYPE, "text/plain; charset=utf-8")
                    .body(full_body(Bytes::from_static(b"500 Internal Server Error")))
                    .unwrap(),
                0,
                PhpExecData::default(),
            )
        }
    };

    // ── ResponseBuilding event ──
    // Handlers: TraceContextResponseHandler (-95), ErrorPagesHandler (60),
    // ServerHeaderHandler (100), SecurityHeadersHandler (100).
    // ErrorPagesHandler must run before SecurityHeadersHandler: a custom error
    // page replaces the response (dropping app headers), and the security
    // fallbacks are re-applied only because they run later.
    let mut building_event = ResponseBuilding {
        request_id, // move in (handlers only read &str)
        response,
        metadata,
    };
    server.dispatcher.dispatch(&mut building_event);
    let response = building_event.response;
    let request_id = building_event.request_id; // move back out
    let metadata = std::mem::take(&mut building_event.metadata);

    // ── Compression (after error pages, before metrics/logging) ──
    let mut response = response;
    if let Some(wanted) = response
        .extensions_mut()
        .remove::<static_file::ArtifactWanted>()
    {
        schedule_artifact(server, wanted);
    }
    let response = if let Some(coding) = accepted.per_request() {
        let pre_size = response.body().size_hint().exact().unwrap_or(0);
        let compressed =
            compression::maybe_compress(response, coding, server.compression.level(coding)).await;
        let post_size = compressed.body().size_hint().exact().unwrap_or(0);
        if post_size < pre_size {
            server.metrics.record_compression(pre_size - post_size);
        }
        compressed
    } else {
        response
    };

    // Whatever happened above, a body this server would compress for some
    // client varies by Accept-Encoding — including the identity copy this one
    // is getting. Without the header a shared cache stores that copy under the
    // bare URL and serves it to clients that would have taken a compressed one.
    let mut response = response;
    compression::mark_varies_by_encoding(&mut response, server.compression);
    let response = response;

    // ── RequestComplete event ──
    // Handlers: MetricsResponseHandler (0), AccessLogHandler (100)
    let status = response.status().as_u16();
    let response_size = response.body().size_hint().exact().unwrap_or(0);

    // RequestComplete dispatches synchronously for every response — access log and
    // metrics are never withheld for the lifetime of a long-lived stream. For a
    // streaming or `finish_request()` response, `php_errors` is the snapshot taken
    // when the headers went out (empty at header time for a stream; the rest
    // accumulate on the worker thread and are dropped at teardown). A fatal thrown
    // *after* such a response has already committed its status is therefore not
    // attached to the root span — a documented streaming boundary, symmetric with
    // a sub-500 stream that a late error cannot re-flag. The common non-streaming
    // 5xx (a plain PHP fatal) carries its exception here: its errors are final by
    // send time.
    let elapsed = start.elapsed();
    let mut complete_event = RequestComplete {
        request_id, // move — no clone
        method,
        uri,
        status,
        duration: elapsed,
        remote_addr,
        request_body_size: request_body_size as u64,
        response_size,
        metadata,
        php_errors: std::mem::take(&mut php_exec.php_errors),
        profile_tree: php_exec.profile_tree.take(),
        late_profile_tree: php_exec.late_profile_tree.take(),
        queue_wait_us: php_exec.queue_wait_us,
        php_exec_us: php_exec.php_exec_us,
        shed_reason: php_exec.shed_reason,
        route: php_exec.route.take(),
        user_agent,
        host,
        version,
        is_tls: server.is_tls(),
    };
    server.dispatcher.dispatch(&mut complete_event);

    Ok(response)
}

/// How many artifacts may be built at once. The build is CPU-bound at a
/// quality chosen for size alone, and it competes with the runtime and the PHP
/// pool for the same cores; a cold cache wants one per distinct file, which on
/// a site with a few hundred assets is a burst large enough to swamp the
/// blocking pool that every `tokio::fs` call on the static path also uses.
/// A quarter of the cores caps that without stalling the build-out: nothing
/// waits on an artifact, so the only cost of a small cap is that the last file
/// gets its stored copy a few seconds later.
static ARTIFACT_BUILDS: std::sync::LazyLock<tokio::sync::Semaphore> =
    std::sync::LazyLock::new(|| {
        let cpu = std::thread::available_parallelism()
            .map(|n| n.get())
            .unwrap_or(4);
        tokio::sync::Semaphore::new((cpu / 4).max(1))
    });

/// Build one coding's artifact for a cached static file, off the request path.
///
/// The compression runs at a quality no request could afford to wait for
/// (tens of milliseconds per file), so it goes to the blocking pool and this
/// request is served the per-request way. Requests that arrive before the job
/// lands are served that way too; the artifact takes over from the first hit
/// after it is stored. A file whose artifact is already being built is skipped
/// rather than queued — the claim is what keeps a cold cache under load from
/// compressing the same file once per concurrent request — and so is one that
/// finds no permit free, since the next hit asks again.
fn schedule_artifact(server: &Server, wanted: static_file::ArtifactWanted) {
    let Ok(permit) = ARTIFACT_BUILDS.try_acquire() else {
        return;
    };
    let Some(claim) = server.file_cache.claim_artifact(&wanted.key, wanted.coding) else {
        return;
    };
    let cache = std::sync::Arc::clone(&server.file_cache);
    tokio::task::spawn_blocking(move || {
        // Both released on every exit, including a panic inside this task.
        let _permit = permit;
        let _claim = claim;
        match compression::compress_artifact(&wanted.bytes, wanted.coding) {
            Some(artifact) => cache.insert_artifact(
                &wanted.key,
                wanted.coding,
                wanted.modified,
                Bytes::from(artifact),
            ),
            // Compression did not shrink these bytes. Recorded so the entry
            // stops asking — otherwise every hit would repeat this work.
            None => cache.reject_artifact(&wanted.key, wanted.coding, wanted.modified),
        }
    });
}

/// Typed data produced by PHP execution and propagated to `RequestComplete`.
/// Static-file and error paths leave all fields at defaults.
#[derive(Default)]
struct PhpExecData {
    php_errors: Vec<crate::types::PhpScriptError>,
    profile_tree: Option<std::sync::Arc<crate::profiling::SpanTree>>,
    late_profile_tree: Option<crate::profiling::LateSpanTree>,
    queue_wait_us: Option<u64>,
    php_exec_us: Option<u64>,
    /// The cancel reason on the response the pool returned, for the abort
    /// guard to count. `None` on the paths that return no such response.
    cancel_reason: Option<u8>,
    /// Why admission refused the request, when the answer says it did.
    shed_reason: Option<crate::executor::admission::ShedReason>,
    /// The route template the script set.
    route: Option<Box<str>>,
}

/// Wait for the pool's answer, and no longer than the request is allowed to
/// wait for one.
///
/// The wait budget is one deadline covering both waits a request can face —
/// for a queue slot, then inside the queue for a worker — stamped on arrival
/// at whatever the budget was worth then, which `QUEUE_WAIT_TIMEOUT_MS` bounds
/// from above. The pool enforces the second half when it takes the request off
/// the channel, which answers it only as early as the next pickup and not at
/// all when no pickup is coming: an application calling back into this same
/// server occupies a worker while it waits for one, so where every worker is
/// held that way the queue cannot move until a request that cannot finish
/// does. The clock on this side is the one that keeps running.
///
/// What the deadline gates is whether a worker has the request, never how long
/// the request has taken: a worker that claimed it first keeps it, whatever it
/// then spends on it. A budget that bounded running handlers would refuse a
/// request a worker started on well inside its deadline, purely for taking
/// longer than the *wait* was allowed to be.
async fn await_queued(
    queued: crate::executor::Queued,
    cancel_state: &CancellationState,
    metrics: &crate::metrics::Metrics,
    starts_on_arrival: u64,
    rejected: &mut bool,
) -> Result<crate::types::ScriptResponse, ()> {
    let crate::executor::Queued {
        mut rx,
        deadline,
        wait_at_ceiling,
    } = queued;
    // Fail-fast mode has no wait to bound, so it arms no timer.
    let Some(deadline) = deadline else {
        return rx.await.map_err(|_| ());
    };

    tokio::select! {
        // Poll the answer first. Nothing rests on it for the race it looks
        // like it settles: a worker holding this request has already taken the
        // claim below, so a timer firing next to a finished response loses
        // that claim and comes back to this same channel. It saves a response
        // that beat the deadline from taking the long way round through a
        // refusal it cannot win. The order does decide one thing — a sender
        // dropped without any claim, as a pool being torn down does, reads
        // here as the worker-error `500` and on the other arm as the
        // deadline's `529` — and for a pool that is gone neither is wrong.
        biased;
        resp = &mut rx => return resp.map_err(|_| ()),
        _ = tokio::time::sleep_until(tokio::time::Instant::from_std(deadline)) => {}
    }

    // Losing the claim means a worker already has the request — running it, or
    // refusing it on this same deadline, having reached it a moment sooner.
    // Either way the answer comes back through the channel, so keep waiting
    // for it rather than adding a second one.
    if !cancel_state.claim_from_queue() {
        return rx.await.map_err(|_| ());
    }

    // Both things are true of this request — its client left and its budget
    // ran out — and only one of them describes what happened. A refusal
    // nobody is waiting for is not one the pool handed out, and
    // `oxphp_admission_refused_total{reason="wait_timeout"}` is read as the
    // case for shortening `QUEUE_WAIT_TIMEOUT_MS`: an argument about the
    // pool, which a client's own patience has no business making. The
    // cancellation is already counted where it happened, in the abort guard
    // that filled this cell.
    //
    // `ClientAbort` and not merely "cancelled": it is the absent client that
    // makes the refusal pointless, and `client_closed()` is the only answer
    // this reasoning licenses. Every other reason is a worker's own, and a
    // request still in the queue has no worker to have written one.
    if cancel_state.get() == CancelReason::ClientAbort {
        // Still set, because what this flag gates is the queue-wait histogram
        // and not the refusal count: no worker picked this request up, so its
        // wait is not a pickup latency whatever the reason it ended.
        *rejected = true;
        return Ok(crate::types::ScriptResponse::client_closed());
    }

    *rejected = true;
    metrics.request_admission_refused(crate::executor::admission::ShedReason::WaitTimeout);
    // Whether this wait ever stood a chance. Unchanged means the pool began
    // no request at all for the whole budget, so this one was not outrun by
    // others — there was no work being started to be outrun by.
    //
    // Only asked of a wait that was given the configured budget. "The pool
    // began nothing while this request waited" is a statement about the pool
    // only for as long as the wait was, and a shortened budget can fall below
    // the spacing between two starts — measured, a pool serving 42 clients
    // through a 200 ms handler with the budget down at 62 ms reported 108 of
    // these, every one of them a wait that ended between two starts on a pool
    // that was working the whole time.
    if wait_at_ceiling && crate::metrics::pool_starts() == starts_on_arrival {
        metrics.admission_wait_wasted();
    }
    Ok(crate::types::ScriptResponse::overloaded(
        crate::executor::admission::ShedReason::WaitTimeout,
    ))
}

/// A plain-text refusal of the request `parts` describes. After one of an
/// HTTP/1.x `CONNECT` the connection is closed, as nginx closes it: what the
/// client sent behind the `CONNECT` was meant for the tunnel, not for this
/// server, and hyper 1.12 keeps the connection open after any answer to a
/// `CONNECT` that is not a 2xx. HTTP/2 forbids a Connection header, and there
/// the stream ends.
fn refusal(
    parts: &http::request::Parts,
    status: StatusCode,
    reason: &'static [u8],
) -> http::Result<Response<ResponseBody>> {
    let mut response = Response::builder()
        .status(status)
        .header(header::CONTENT_TYPE, "text/plain; charset=utf-8");
    if parts.method == Method::CONNECT && parts.version != http::Version::HTTP_2 {
        // In the request's version: hyper makes an HTTP/1.1 answer to an
        // HTTP/1.0 request asking for keep-alive a keep-alive one.
        response = response
            .version(parts.version)
            .header(header::CONNECTION, "close");
    }
    response.body(full_body(Bytes::from_static(reason)))
}

fn file_gone(response: &Response<ResponseBody>) -> bool {
    response
        .extensions()
        .get::<static_file::FileGone>()
        .is_some()
}

async fn serve_static(
    server: &Server,
    parts: &http::request::Parts,
    file_path: &std::path::Path,
    coding: Option<compression::Coding>,
) -> Result<Response<ResponseBody>, crate::types::BoxError> {
    // Read-only cache check: read lock, no LRU update, no stat() syscall
    let cache_key = file_path.to_string_lossy();
    let was_cached = server.file_cache.content_cached(&cache_key);

    let response = static_file::serve(
        file_path,
        &server.file_cache,
        &server.metrics,
        server.route_config.canonical_root(),
        server.route_config.symlink_allow(),
        &parts.method,
        &parts.headers,
        server.static_cache_control.as_ref(),
        coding,
        server.compression,
    )
    .await?;

    if file_gone(&response) {
        return Ok(response);
    }
    if was_cached {
        server.metrics.static_cache_hit();
    } else {
        server.metrics.static_cache_miss();
    }
    Ok(response)
}

#[allow(clippy::too_many_arguments)]
async fn dispatch_request(
    mut parts: http::request::Parts,
    body: Incoming,
    server: &Server,
    remote_addr: SocketAddr,
    request_id: &std::sync::Arc<str>,
    metadata: &[MetadataEntry],
    profiling_mode_override: Option<crate::profiling::ProfilingMode>,
    cancel_state: std::sync::Arc<crate::bridge::cancel::CancellationState>,
    coding: Option<compression::Coding>,
    write_progress: Option<std::sync::Arc<WriteProgress>>,
) -> Result<(Response<ResponseBody>, usize, PhpExecData), crate::types::BoxError> {
    // Before `host_from_authority`, which puts the host of an absolute-form
    // target in place of the `Host` the client sent.
    if let Err(reason) = check_host(&parts) {
        return Ok((
            refusal(&parts, StatusCode::BAD_REQUEST, reason)?,
            0,
            PhpExecData::default(),
        ));
    }

    // Before routing, so a static file is refused the same as a script.
    if let Err((status, reason)) = host_from_authority(&mut parts) {
        return Ok((refusal(&parts, status, reason)?, 0, PhpExecData::default()));
    }

    // A CONNECT asks for a tunnel, which this server never opens, and RFC
    // 9110 section 9.1 has an origin server answer a method it does not
    // implement with 501. A route's successful answer would not reach the
    // client anyway: RFC 9110 section 9.3.6 has the tunnel start right after
    // a 2xx's header, so hyper sends that header without the body, and sends
    // nothing for one carrying a Content-Length (over HTTP/2, a non-zero one).
    if parts.method == Method::CONNECT {
        return Ok((
            refusal(
                &parts,
                StatusCode::NOT_IMPLEMENTED,
                b"501 Not Implemented: CONNECT is not supported",
            )?,
            0,
            PhpExecData::default(),
        ));
    }

    // After the CONNECT refusal: the authority-form target of a CONNECT is one
    // this would refuse.
    if let Err(reason) = check_request_target(&mut parts) {
        return Ok((
            Response::builder()
                .status(StatusCode::BAD_REQUEST)
                .header(header::CONTENT_TYPE, "text/plain; charset=utf-8")
                .body(full_body(Bytes::from_static(reason)))?,
            0,
            PhpExecData::default(),
        ));
    }

    let uri_path = parts.uri.path();
    let mut retried = false;
    let (route_result, served) = loop {
        let route = server
            .route_config
            .resolve_request(uri_path, &server.file_cache)
            .await;
        let RouteResult::Serve(file_path) = &*route else {
            break (route, None);
        };
        let response = serve_static(server, &parts, file_path, coding).await?;
        // A cached route outlives its file. Choose again, as for a URL never
        // asked for, but once: without a document root the route is always the
        // entry file, whether it exists or not.
        if retried || !file_gone(&response) {
            break (route, Some(response));
        }
        server
            .route_config
            .forget(uri_path, file_path, &server.file_cache);
        retried = true;
    };

    let mut request_body_size = 0usize;

    let (response, exec_data) = match &*route_result {
        RouteResult::Serve(_) => (
            served.expect("the loop above serves every Serve route"),
            PhpExecData::default(),
        ),
        RouteResult::Execute(script_path, path_info, denied_meta) => {
            let script_path = script_path.clone();
            let path_info = path_info.clone();
            let denied_meta = denied_meta.clone();
            if let Some(meta) = &denied_meta {
                server.metrics.denied(meta.source);
            }
            let is_query = is_query_method(&parts.method);

            // RFC 10008 §4: a QUERY request without media-type information is
            // malformed. Reject with 400 (Bad Request) — 415 (Unsupported Media
            // Type) is reserved for a Content-Type that is present but unsupported.
            if query_lacks_content_type(&parts.method, &parts.headers) {
                return Ok((
                    Response::builder()
                        .status(StatusCode::BAD_REQUEST)
                        .header(header::CONTENT_TYPE, "text/plain; charset=utf-8")
                        .body(full_body(Bytes::from_static(
                            b"400 Bad Request: QUERY requires a Content-Type",
                        )))?,
                    0,
                    PhpExecData::default(),
                ));
            }

            // Collect body for methods that carry a payload.
            // QUERY uses a separate configurable limit (MAX_QUERY_BODY, default 512 KB).
            let body_bytes = if is_query
                || matches!(
                    parts.method,
                    Method::POST | Method::PUT | Method::PATCH | Method::DELETE
                ) {
                let limit = if is_query {
                    server.max_query_body
                } else {
                    MAX_REQUEST_BODY
                };

                // Early rejection via Content-Length header — zero I/O, no body read
                if let Some(cl) = parts.headers.get(http::header::CONTENT_LENGTH) {
                    if parse_content_length(cl.as_bytes()).is_some_and(|len| len > limit) {
                        return Ok((
                            Response::builder()
                                .status(StatusCode::PAYLOAD_TOO_LARGE)
                                .header(header::CONTENT_TYPE, "text/plain; charset=utf-8")
                                .body(full_body(Bytes::from_static(b"413 Payload Too Large")))?,
                            0,
                            PhpExecData::default(),
                        ));
                    }
                }

                // Streaming limit — safety net for chunked transfers or lying Content-Length
                let limited = Limited::new(body, limit);
                match BodyExt::collect(limited).await {
                    Ok(collected) => collected.to_bytes(),
                    Err(e) => {
                        if e.downcast_ref::<http_body_util::LengthLimitError>()
                            .is_some()
                        {
                            return Ok((
                                Response::builder()
                                    .status(StatusCode::PAYLOAD_TOO_LARGE)
                                    .header(header::CONTENT_TYPE, "text/plain; charset=utf-8")
                                    .body(full_body(Bytes::from_static(
                                        b"413 Payload Too Large",
                                    )))?,
                                0,
                                PhpExecData::default(),
                            ));
                        }
                        return Err(e);
                    }
                }
            } else {
                Bytes::new()
            };

            request_body_size = body_bytes.len();

            // Profiling mode fallback: if no plugin opted in, default to
            // ApmOnly when the APM plugin is compiled in (preserves pre-PR
            // behaviour) and Off otherwise. NB: `plugin-profiler` being in
            // the default feature set does not change this default —
            // profiler runs are opt-in per request via trigger
            // (bearer/header/cookie/sample), so an always-on default would
            // silently profile every request. The profiler plugin upgrades
            // the mode to ProfileAll inside on_request_start when a trigger
            // matches.
            let profiling_mode = profiling_mode_override.unwrap_or({
                #[cfg(feature = "plugin-apm")]
                {
                    crate::profiling::ProfilingMode::ApmOnly
                }
                #[cfg(not(feature = "plugin-apm"))]
                {
                    crate::profiling::ProfilingMode::Off
                }
            });

            let script_request = ScriptRequest {
                request_id: request_id.clone(),
                script_path,
                method: parts.method,
                uri: parts.uri,
                headers: parts.headers,
                body: body_bytes,
                remote_addr,
                document_root: server.route_config.document_root_arc(),
                path_policy: server.route_config.path_policy(),
                cancel_state,
                trace_id: metadata_shared(metadata, trace_keys::TRACE_ID),
                span_id: metadata_shared(metadata, trace_keys::SPAN_ID),
                parent_span_id: metadata_shared(metadata, trace_keys::PARENT_SPAN_ID),
                traceparent: metadata_shared(metadata, trace_keys::TRACEPARENT),
                is_tls: server.is_tls(),
                version: parts.version,
                path_info,
                forwarded_proto: metadata
                    .iter()
                    .find(|(k, _)| k == origin_keys::FORWARDED_PROTO)
                    .map(|(_, v)| v.clone()),
                forwarded_host: metadata
                    .iter()
                    .find(|(k, _)| k == origin_keys::FORWARDED_HOST)
                    .map(|(_, v)| v.clone()),
                forwarded_port: metadata
                    .iter()
                    .find(|(k, _)| k == origin_keys::FORWARDED_PORT)
                    .and_then(|(_, v)| v.parse::<u16>().ok()),
                denied_meta,
                profiling_mode,
            };

            // The request itself is about to be handed to the executor, and
            // the queue deadline has to be answerable from this side after
            // that: the pool reads it at pickup, and the case this covers is
            // the one where no pickup happens. The pickup itself is read back
            // through the same state, which is where the pool stamps it.
            let deadline_cancel = script_request.cancel_state.clone();

            let queue_start = Instant::now();
            // Paired with the reading taken if this request is ever refused on
            // its deadline: the two together say whether the pool began any
            // work at all while it waited.
            //
            // Taken on arrival rather than on entry to the queue, because the
            // budget it is paired with is stamped on arrival too. A request
            // that spends most of that budget waiting for a slot is queued
            // behind a line that is moving, and a reading taken at the end of
            // that wait would report it as a wait nobody could have served.
            // The gate takes its own reading for the wait that ends there.
            let starts_on_arrival = crate::metrics::pool_starts();
            // Guard, not a matching decrement: it discounts the request from
            // `pending_requests` however this scope ends, including the client
            // vanishing mid-await and taking the whole future with it.
            let pending = server.metrics.request_queued();
            // `Admitting` means the queue was full and the request is waiting
            // for a slot. `Err(())` below is the worker dropping the response
            // channel, never a shed — a shed arrives as an ordinary response.
            //
            // `busy_workers` is deliberately not claimed here. Nothing this
            // scope can observe distinguishes "queued" from "running", and a
            // gauge named for worker threads must not count either the waiting
            // set or the channel backlog; it is derived from the worker
            // registry at scrape time instead.
            let mut rejected = false;
            let settled = match server.executor.execute(script_request) {
                ExecuteResult::Immediate(resp) => Ok(resp),
                ExecuteResult::Rejected(resp) => {
                    rejected = true;
                    Ok(resp)
                }
                ExecuteResult::Deferred(queued) => {
                    await_queued(
                        queued,
                        &deadline_cancel,
                        &server.metrics,
                        starts_on_arrival,
                        &mut rejected,
                    )
                    .await
                }
                ExecuteResult::Admitting(admission) => match admission.await {
                    Ok(queued) => {
                        await_queued(
                            queued,
                            &deadline_cancel,
                            &server.metrics,
                            starts_on_arrival,
                            &mut rejected,
                        )
                        .await
                    }
                    Err(resp) => {
                        rejected = true;
                        Ok(resp)
                    }
                },
            };

            let (mut script_response, exec_data) = match settled {
                Ok(resp) => {
                    drop(pending);
                    let php_exec_us = resp.execution_time_us;
                    // From dispatch to the moment a worker took the request
                    // off the queue: waiting for admission plus waiting in it.
                    // The pool stamps that moment where it happens. Inferring
                    // it from the answer instead, by subtracting the script's
                    // execution time, left in the handoff of the answer to
                    // this task and, in worker mode, the worker preparing the
                    // request before the script's timer starts — reported as
                    // queueing, and on a cheap script several times what the
                    // script itself cost.
                    //
                    // No stamp, no reading. That covers every answer this side
                    // makes without a worker — shed on arrival, refused at the
                    // gate, answered on the queue deadline after winning the
                    // claim — and `rejected` records the same answers here.
                    let queue_wait_us = deadline_cancel
                        .taken_at()
                        .map(|at| at.saturating_duration_since(queue_start).as_micros() as u64);
                    // A stamp alone is not enough. A worker that reaches a
                    // request past its queue deadline has taken it, and
                    // refuses it through the ordinary response channel; the
                    // wait behind that answer is the whole budget, describing
                    // a refusal rather than a pickup, and
                    // `oxphp_admission_refused_total` counts those instead.
                    // `resp.refused` is the only thing that says so. This has
                    // to hold for the trace attribute below as well as the
                    // histogram — a span claiming a second of queue wait for a
                    // request that was refused is the same lie, told where it
                    // is harder to cross-check.
                    //
                    // Neither flag means "refused" exactly — a deadline that
                    // passed on a request whose client had already gone is
                    // answered `499` and counted as a cancellation, not as a
                    // refusal. What both mean is the thing this line is
                    // deciding: the wait did not end in a worker taking the
                    // request inside its budget, so there is no pickup latency
                    // to record.
                    let queue_wait_us = queue_wait_us.filter(|_| !rejected && !resp.refused);
                    if let Some(us) = queue_wait_us {
                        server.metrics.record_queue_wait(us);
                    }
                    (
                        resp,
                        PhpExecData {
                            queue_wait_us,
                            php_exec_us: Some(php_exec_us),
                            ..PhpExecData::default()
                        },
                    )
                }
                Err(()) => {
                    drop(pending);
                    server.metrics.request_dropped();
                    return Ok((
                        Response::builder()
                            .status(StatusCode::INTERNAL_SERVER_ERROR)
                            .header(header::CONTENT_TYPE, "text/plain; charset=utf-8")
                            .body(full_body(Bytes::from_static(b"500 PHP Worker Error")))
                            .unwrap(),
                        request_body_size,
                        PhpExecData::default(),
                    ));
                }
            };

            // Graceful-drain replies (Shutdown → 503) advertise a short
            // retry window so clients can hit a recovered/replacement
            // instance. Userland-set Retry-After wins.
            if script_response.cancel_reason == CancelReason::Shutdown as u8
                && script_response.status == 503
                && !script_response.headers.contains_key(header::RETRY_AFTER)
            {
                script_response
                    .headers
                    .insert(header::RETRY_AFTER, http::HeaderValue::from_static("5"));
            }

            // Move PHP errors and profile tree into typed exec data.
            let exec_data = PhpExecData {
                php_errors: std::mem::take(&mut script_response.errors),
                profile_tree: script_response.profile_tree.take(),
                late_profile_tree: script_response.late_profile_tree.take(),
                cancel_reason: Some(script_response.cancel_reason),
                shed_reason: script_response.shed_reason,
                route: script_response.route.take(),
                ..exec_data
            };

            let mut response = Response::builder()
                .status(script_response.status)
                .body(response_spool::body(
                    script_response.spool,
                    script_response.body,
                    script_response.stream_rx,
                    write_progress,
                ))
                .unwrap();
            *response.headers_mut() = script_response.headers;
            (response, exec_data)
        }
        RouteResult::NotFound => (
            Response::builder()
                .status(StatusCode::NOT_FOUND)
                .header(header::CONTENT_TYPE, "text/plain; charset=utf-8")
                .body(full_body(Bytes::from_static(b"404 Not Found")))?,
            PhpExecData::default(),
        ),
        RouteResult::Denied { status, source } => {
            // Counted under the feature that denied the request.
            server.metrics.denied(*source);
            (
                Response::builder()
                    .status(
                        StatusCode::from_u16(*status).unwrap_or(StatusCode::INTERNAL_SERVER_ERROR),
                    )
                    .body(full_body(Bytes::new()))?,
                PhpExecData::default(),
            )
        }
    };

    Ok((response, request_body_size, exec_data))
}

#[cfg(test)]
mod tests {
    use super::*;

    use crate::events::EventHandler;
    use crate::handlers::request_id::RequestIdGenerator;

    #[test]
    fn host_from_authority_refuses_a_request_whose_header_map_is_full() {
        let (mut parts, ()) = Request::builder()
            .version(http::Version::HTTP_2)
            .uri("https://example.com/")
            .body(())
            .unwrap()
            .into_parts();
        for i in 0.. {
            let name = header::HeaderName::from_bytes(format!("x{i}").as_bytes()).unwrap();
            let value = header::HeaderValue::from_static("");
            if parts.headers.try_append(name, value).is_err() {
                break;
            }
        }
        assert_eq!(parts.headers.keys_len(), parts.headers.capacity());

        assert_eq!(
            host_from_authority(&mut parts),
            Err((
                StatusCode::REQUEST_HEADER_FIELDS_TOO_LARGE,
                b"431 Request Header Fields Too Large: too many header fields".as_slice()
            ))
        );
    }

    #[test]
    fn host_is_valid_follows_the_uri_host_and_port_grammar() {
        let valid: &[&[u8]] = &[
            b"a.example",
            b"a.example.",
            b"A.Example:8080",
            b"a.example:",
            b"a.example:0",
            b"a.example:65535",
            b"a.example:0080",
            b"127.0.0.1:3000",
            b"a%41.example",
            b"my_host-1~x",
            b"!$&'()*+,;=",
            b"[::1]",
            b"[::1]:",
            b"[2001:db8::1]:443",
            b"[::ffff:1.2.3.4]",
            b"[1:2:3:4:5:6:7::]",
            b"[v1.a:b]",
            b"[V1F.x~!]",
        ];
        let invalid: &[&[u8]] = &[
            b"",
            b":",
            b":80",
            b"a.example:65536",
            b"a.example:99999999999",
            b"a.example:+80",
            b"a.example:-1",
            b"a.example:abc",
            b"a.example:80:80",
            b"a.example: 80",
            b"a%zz.example",
            b"a%4",
            b"%",
            b"a b",
            b"a/b",
            b"a?b",
            b"a#b",
            b"a\"b",
            b"u@a.example",
            b"a[b]",
            b"a]",
            b"caf\xc3\xa9.example",
            b"[]",
            b"[]:80",
            b"[::1",
            b"[::1]x",
            b"[::1]]",
            b"[::1]:abc",
            b"[fe80::1%25eth0]",
            b"[::1/64]",
            b"[a.example]",
            b"[1.2.3.4]",
            b"[:]",
            b"[1::2::3]",
            b"[12345::]",
            b"[::1.02.3.4]",
            b"[v.a]",
            b"[v1.]",
            b"[vx.a]",
            b"[v1a]",
            b"[v1.a/b]",
        ];
        for value in valid {
            assert!(host_is_valid(value), "{}", value.escape_ascii());
        }
        for value in invalid {
            assert!(!host_is_valid(value), "{}", value.escape_ascii());
        }
    }

    /// Builds the pieces `await_queued` needs, with `deadline` measured from
    /// now. The pickup reading is taken here rather than passed in, so a test
    /// that wants it to have moved says so explicitly.
    fn queued_for(
        deadline: Option<std::time::Duration>,
    ) -> (
        tokio::sync::oneshot::Sender<crate::types::ScriptResponse>,
        crate::executor::Queued,
        crate::bridge::cancel::CancellationState,
        crate::metrics::Metrics,
    ) {
        let (tx, rx) = tokio::sync::oneshot::channel();
        let queued = crate::executor::Queued {
            rx,
            deadline: deadline.map(|d| std::time::Instant::now() + d),
            // The configured budget unless a test says otherwise: the
            // shortened-budget case has one of its own below.
            wait_at_ceiling: true,
        };
        (
            tx,
            queued,
            crate::bridge::cancel::CancellationState::new(),
            crate::metrics::Metrics::new(),
        )
    }

    /// A worker's answer, distinguishable from the 529 the deadline produces.
    fn ok_response() -> crate::types::ScriptResponse {
        crate::types::ScriptResponse::default()
    }

    /// Fail-fast mode arms no timer, so a worker that takes longer than any
    /// budget would have allowed is still waited for. The delay here outlives
    /// the budget the neighbouring tests refuse on by three times over.
    #[tokio::test(flavor = "current_thread")]
    async fn await_queued_without_a_deadline_waits_for_the_worker() {
        let (tx, queued, cancel, metrics) = queued_for(None);
        let mut rejected = false;
        let handle = tokio::spawn(async move {
            tokio::time::sleep(std::time::Duration::from_millis(150)).await;
            let _ = tx.send(ok_response());
        });

        let resp = await_queued(
            queued,
            &cancel,
            &metrics,
            crate::metrics::pool_starts(),
            &mut rejected,
        )
        .await
        .expect("the worker answered");

        handle.await.unwrap();
        assert_eq!(resp.status, 200);
        assert!(!rejected);
        assert!(metrics
            .to_prometheus()
            .contains("oxphp_admission_refused_total{reason=\"wait_timeout\"} 0"));
    }

    /// A response already on the channel wins over a deadline that has also
    /// come due: `biased` polls it first, and answering work that is done beats
    /// refusing it.
    ///
    /// Repeated, because a `select!` without `biased` chooses between ready
    /// arms at random and one run of it is a coin toss — the property is that
    /// the answer wins *every* time, and only a run of them can say so.
    #[tokio::test(flavor = "current_thread")]
    async fn await_queued_prefers_a_finished_response_to_an_expired_deadline() {
        for attempt in 0..32 {
            // Already in the past when the select runs, so both arms are ready
            // and nothing but the polling order decides between them.
            let (tx, queued, cancel, metrics) = queued_for(None);
            let queued = crate::executor::Queued {
                deadline: Some(std::time::Instant::now() - std::time::Duration::from_secs(1)),
                ..queued
            };
            let mut rejected = false;
            tx.send(ok_response()).unwrap();

            let resp = await_queued(
                queued,
                &cancel,
                &metrics,
                crate::metrics::pool_starts(),
                &mut rejected,
            )
            .await
            .expect("the finished response came back");

            assert_eq!(
                resp.status, 200,
                "attempt {attempt} refused a response that was already in hand"
            );
            assert!(!rejected);
            // The claim is untouched: this side never had to take it, so a
            // worker arriving afterwards is still free to.
            assert!(cancel.claim_from_queue());
        }
    }

    /// The case the fix exists for: nobody picks the request up, so the
    /// deadline is the only thing that can answer it.
    #[tokio::test(flavor = "current_thread")]
    async fn await_queued_refuses_a_request_no_worker_ever_takes() {
        // A pickup elsewhere while this waits would make it a lost race, not
        // a wasted wait.
        let _tick = crate::metrics::POOL_STARTS_TEST_LOCK.lock().await;
        let (tx, queued, cancel, metrics) = queued_for(Some(std::time::Duration::from_millis(50)));
        let mut rejected = false;
        // Bounds the failure rather than the success: a build that arms no
        // timer would otherwise wait on this channel forever, and a test that
        // hangs reports nothing. Dropping the sender well after the deadline
        // turns that into a failed `expect` without touching the path being
        // measured, which has answered and returned long before.
        tokio::spawn(async move {
            tokio::time::sleep(std::time::Duration::from_millis(500)).await;
            drop(tx);
        });

        let resp = await_queued(
            queued,
            &cancel,
            &metrics,
            crate::metrics::pool_starts(),
            &mut rejected,
        )
        .await
        .expect("the deadline answered");

        assert_eq!(resp.status, 529);
        assert_eq!(
            resp.shed_reason,
            Some(crate::executor::admission::ShedReason::WaitTimeout)
        );
        assert!(rejected);
        let out = metrics.to_prometheus();
        assert!(out.contains("oxphp_admission_refused_total{reason=\"wait_timeout\"} 1"));
        // Nothing came off the queue while it waited, so the wait never stood a
        // chance — which is the distinction this counter carries.
        assert!(out.contains("oxphp_admission_wait_wasted_total 1"));
    }

    /// Same refusal, but the pool was moving: the request lost a race for a
    /// worker rather than never having one. Only the subset counter separates
    /// the two, so it has to stay still here.
    #[tokio::test(flavor = "current_thread")]
    async fn await_queued_does_not_call_a_lost_race_a_wasted_wait() {
        let (tx, queued, cancel, metrics) = queued_for(Some(std::time::Duration::from_millis(50)));
        let mut rejected = false;
        let moved = crate::metrics::pool_starts().wrapping_sub(1);
        // As above: bounds a build that arms no timer, so it fails instead of
        // hanging. Well past the deadline this one answers on.
        tokio::spawn(async move {
            tokio::time::sleep(std::time::Duration::from_millis(500)).await;
            drop(tx);
        });

        let resp = await_queued(queued, &cancel, &metrics, moved, &mut rejected)
            .await
            .expect("the deadline answered");

        assert_eq!(resp.status, 529);
        let out = metrics.to_prometheus();
        assert!(out.contains("oxphp_admission_refused_total{reason=\"wait_timeout\"} 1"));
        assert!(out.contains("oxphp_admission_wait_wasted_total 0"));
    }

    /// The same refusal again, on a wait the server itself had shortened. The
    /// pool may well have started nothing in a window that short, and saying
    /// so would report a working pool as one that picks up nothing at all —
    /// the reading is only meaningful over the window the operator configured.
    #[tokio::test(flavor = "current_thread")]
    async fn await_queued_does_not_judge_a_shortened_wait_against_the_pool() {
        let (tx, queued, cancel, metrics) = queued_for(Some(std::time::Duration::from_millis(50)));
        let queued = crate::executor::Queued {
            wait_at_ceiling: false,
            ..queued
        };
        let mut rejected = false;
        tokio::spawn(async move {
            tokio::time::sleep(std::time::Duration::from_millis(500)).await;
            drop(tx);
        });

        let resp = await_queued(
            queued,
            &cancel,
            &metrics,
            // Nothing started while it waited — the ceiling condition is the
            // only thing standing between this and a false report.
            crate::metrics::pool_starts(),
            &mut rejected,
        )
        .await
        .expect("the deadline answered");

        assert_eq!(resp.status, 529);
        assert!(rejected);
        let out = metrics.to_prometheus();
        assert!(out.contains("oxphp_admission_refused_total{reason=\"wait_timeout\"} 1"));
        assert!(out.contains("oxphp_admission_wait_wasted_total 0"));
    }

    /// The budget ran out on a request whose client had already gone. Both
    /// are true of it, and only one of them is worth reporting: the refusal
    /// reaches nobody, while `oxphp_admission_refused_total{reason=
    /// "wait_timeout"}` is documented as the reason to shorten
    /// `QUEUE_WAIT_TIMEOUT_MS` — a remedy for the pool, aimed here at how long
    /// clients were prepared to wait. The cancellation is counted where it
    /// happened (the abort guard), so this side must leave both refusal series
    /// alone and answer 499.
    #[tokio::test(flavor = "current_thread")]
    async fn await_queued_does_not_charge_a_departed_client_with_an_overload_refusal() {
        let (tx, queued, cancel, metrics) = queued_for(Some(std::time::Duration::from_millis(50)));
        let mut rejected = false;
        // What the abort guard leaves behind when hyper drops the request
        // future: the cell is set long before this deadline comes due.
        assert!(cancel.set(CancelReason::ClientAbort));
        // As in the neighbouring refusal tests: bounds a build that arms no
        // timer so it fails rather than hangs.
        tokio::spawn(async move {
            tokio::time::sleep(std::time::Duration::from_millis(500)).await;
            drop(tx);
        });

        let resp = await_queued(
            queued,
            &cancel,
            &metrics,
            crate::metrics::pool_starts(),
            &mut rejected,
        )
        .await
        .expect("the deadline answered");

        assert_eq!(
            resp.status, 499,
            "a request answered after its client left is a client abort, not an overload refusal"
        );
        assert!(
            rejected,
            "no worker picked this request up, so its wait is a budget that ran out and not a pickup latency — it belongs out of oxphp_queue_wait_us"
        );
        let out = metrics.to_prometheus();
        assert!(
            out.contains("oxphp_admission_refused_total{reason=\"wait_timeout\"} 0"),
            "a refusal nobody receives was counted as one the pool handed out"
        );
        assert!(
            out.contains("oxphp_admission_wait_wasted_total 0"),
            "the departed client moved the counter that argues for a shorter budget"
        );
    }

    /// A worker that claimed the request a moment before the timer fired owns
    /// it: this side answers nothing and counts nothing, or one refusal would
    /// be served twice and counted twice.
    #[tokio::test(flavor = "current_thread")]
    async fn await_queued_leaves_a_claimed_request_to_the_worker() {
        let (tx, queued, cancel, metrics) = queued_for(Some(std::time::Duration::from_millis(50)));
        let mut rejected = false;
        assert!(
            cancel.claim_from_queue(),
            "the worker takes the claim first"
        );
        tokio::spawn(async move {
            tokio::time::sleep(std::time::Duration::from_millis(150)).await;
            let _ = tx.send(ok_response());
        });

        let resp = await_queued(
            queued,
            &cancel,
            &metrics,
            crate::metrics::pool_starts(),
            &mut rejected,
        )
        .await
        .expect("the worker answered");

        assert_eq!(resp.status, 200);
        assert!(!rejected);
        let out = metrics.to_prometheus();
        assert!(out.contains("oxphp_admission_refused_total{reason=\"wait_timeout\"} 0"));
        assert!(out.contains("oxphp_admission_wait_wasted_total 0"));
    }

    /// The same claim, on a request whose client has also gone. Both things
    /// the 499 branch reads are true here, and it must still not fire: the
    /// worker owns the request and an answer is already on its way, so a
    /// second one written from this side would be a response the caller never
    /// asked for and a wait excluded from `oxphp_queue_wait_us` that a worker
    /// did pick up. Which is why that branch sits after the claim and not
    /// before it.
    #[tokio::test(flavor = "current_thread")]
    async fn await_queued_leaves_a_claimed_departed_request_to_the_worker() {
        let (tx, queued, cancel, metrics) = queued_for(Some(std::time::Duration::from_millis(50)));
        let mut rejected = false;
        assert!(cancel.set(CancelReason::ClientAbort));
        assert!(
            cancel.claim_from_queue(),
            "the worker takes the claim first"
        );
        // What the worker answers is not the point — that it is the worker's
        // answer which comes back is. A 200 is the one thing this side would
        // never write for itself.
        tokio::spawn(async move {
            tokio::time::sleep(std::time::Duration::from_millis(150)).await;
            let _ = tx.send(ok_response());
        });

        let resp = await_queued(
            queued,
            &cancel,
            &metrics,
            crate::metrics::pool_starts(),
            &mut rejected,
        )
        .await
        .expect("the worker answered");

        assert_eq!(
            resp.status, 200,
            "this side answered a request a worker had already claimed"
        );
        assert!(
            !rejected,
            "a worker did pick this request up, so its wait is a pickup latency and belongs in oxphp_queue_wait_us"
        );
        let out = metrics.to_prometheus();
        assert!(out.contains("oxphp_admission_refused_total{reason=\"wait_timeout\"} 0"));
    }

    #[test]
    fn test_method_expects_body_standard() {
        assert!(method_expects_body(&Method::POST));
        assert!(method_expects_body(&Method::PUT));
        assert!(method_expects_body(&Method::PATCH));
        assert!(method_expects_body(&Method::DELETE));
    }

    #[test]
    fn test_method_expects_body_query() {
        let query = Method::from_bytes(b"QUERY").unwrap();
        assert!(method_expects_body(&query));
        assert!(is_query_method(&query));
    }

    #[test]
    fn test_method_no_body() {
        assert!(!method_expects_body(&Method::GET));
        assert!(!method_expects_body(&Method::HEAD));
        assert!(!method_expects_body(&Method::OPTIONS));
        assert!(!method_expects_body(&Method::TRACE));
    }

    #[test]
    fn test_query_lacks_content_type() {
        let query = Method::from_bytes(b"QUERY").unwrap();

        // QUERY without Content-Type → malformed (dispatch returns 400).
        let empty = http::HeaderMap::new();
        assert!(query_lacks_content_type(&query, &empty));

        // QUERY with Content-Type → accepted.
        let mut with_ct = http::HeaderMap::new();
        with_ct.insert(
            http::header::CONTENT_TYPE,
            http::HeaderValue::from_static("application/sql"),
        );
        assert!(!query_lacks_content_type(&query, &with_ct));

        // Non-QUERY methods are never rejected by this check, even without a type.
        assert!(!query_lacks_content_type(&Method::POST, &empty));
        assert!(!query_lacks_content_type(&Method::GET, &empty));
    }

    #[test]
    fn test_query_method_case_sensitive() {
        let lowercase = Method::from_bytes(b"query").unwrap();
        assert!(!is_query_method(&lowercase));
        assert!(!method_expects_body(&lowercase));

        let mixed = Method::from_bytes(b"Query").unwrap();
        assert!(!is_query_method(&mixed));
    }

    #[test]
    fn test_parse_content_length() {
        assert_eq!(parse_content_length(b"0"), Some(0));
        assert_eq!(parse_content_length(b"123"), Some(123));
        assert_eq!(parse_content_length(b"524288"), Some(524288));
        assert_eq!(parse_content_length(b"10485760"), Some(10_485_760));
        assert_eq!(parse_content_length(b""), None);
        assert_eq!(parse_content_length(b"abc"), None);
        assert_eq!(parse_content_length(b"12 34"), None);
        assert_eq!(parse_content_length(b"-1"), None);
        // 21 digits — exceeds max length guard
        assert_eq!(parse_content_length(b"123456789012345678901"), None);
    }

    /// Disarming must release the guard's `Arc`, not just neutralise `Drop`.
    /// A `mem::forget`-style disarm keeps the strong count above zero forever,
    /// leaking one 128-byte `Arc<CancellationState>` heap block per successful
    /// request — invisible to functional tests, ~11 GB/day at 1000 rps.
    #[test]
    fn test_disarm_releases_cancel_state() {
        let state = std::sync::Arc::new(CancellationState::new());
        let metrics = Metrics::new();
        let guard = ClientAbortGuard::new(std::sync::Arc::clone(&state), &metrics);
        assert_eq!(std::sync::Arc::strong_count(&state), 2);

        guard.disarm(Some(CancelReason::None as u8));

        assert_eq!(
            std::sync::Arc::strong_count(&state),
            1,
            "disarm must drop the guard's Arc, not leak it"
        );
        assert!(state.is_done(), "disarm must mark the state done");
        assert_eq!(
            state.get(),
            CancelReason::None,
            "disarm must not report a cancellation"
        );
        assert_eq!(
            metrics
                .request_cancelled_client_abort
                .load(std::sync::atomic::Ordering::Relaxed),
            0,
            "a request that finished normally was counted as cancelled"
        );
    }

    /// The counterpart: dropping without disarming must still fire the abort,
    /// so a leak fix cannot degenerate into a guard that never cancels.
    /// A failure here can be collateral — `cancel_request` takes the worker
    /// registry's one poison-intolerant lock.
    #[test]
    fn test_drop_without_disarm_cancels() {
        let state = std::sync::Arc::new(CancellationState::new());
        let metrics = Metrics::new();
        drop(ClientAbortGuard::new(
            std::sync::Arc::clone(&state),
            &metrics,
        ));

        assert_eq!(state.get(), CancelReason::ClientAbort);
        assert_eq!(std::sync::Arc::strong_count(&state), 1);
        assert_eq!(
            metrics
                .request_cancelled_client_abort
                .load(std::sync::atomic::Ordering::Relaxed),
            1,
            "the guard cancelled the request without counting it"
        );
    }

    /// A worker that cancels a request itself — its own timeout, a drain —
    /// takes the disarmed path, because the dispatch future does return. The
    /// guard is still the counting site, so it has to report the reason the
    /// worker stored rather than the one it would have written itself.
    #[test]
    fn test_disarm_counts_the_reason_the_worker_set() {
        let state = std::sync::Arc::new(CancellationState::new());
        let metrics = Metrics::new();
        let guard = ClientAbortGuard::new(std::sync::Arc::clone(&state), &metrics);
        // The cell and the response agree, which is the ordinary case: the
        // worker read this cell to build that response.
        assert!(state.set(CancelReason::Timeout));

        guard.disarm(Some(CancelReason::Timeout as u8));

        assert_eq!(
            metrics
                .request_cancelled_timeout
                .load(std::sync::atomic::Ordering::Relaxed),
            1,
            "a worker-side timeout stopped being counted"
        );
        assert_eq!(
            metrics
                .request_cancelled_client_abort
                .load(std::sync::atomic::Ordering::Relaxed),
            0,
            "the guard overwrote the worker's reason with its own"
        );
    }

    /// The two disagree in exactly one window, and the response wins it.
    ///
    /// A worker publishes its response and only then unregisters, so a drain
    /// sweep landing between the two reaches a request that has already been
    /// answered and fills its cell. Counting the cell at that point files a
    /// request the client received `200` for under `reason="shutdown"` — a
    /// false reading in the one counter this whole path exists to make
    /// worth trusting. The window is narrow; the counter is not sampled.
    #[test]
    fn a_cancellation_arriving_after_the_answer_is_not_counted() {
        let state = std::sync::Arc::new(CancellationState::new());
        let metrics = Metrics::new();
        let guard = ClientAbortGuard::new(std::sync::Arc::clone(&state), &metrics);

        // The drain, reaching a request whose 200 is already on its way out.
        assert!(state.set(CancelReason::Shutdown));
        guard.disarm(Some(CancelReason::None as u8));

        assert_eq!(
            metrics
                .request_cancelled_shutdown
                .load(std::sync::atomic::Ordering::Relaxed),
            0,
            "a request answered 200 was counted as cancelled by the drain"
        );
    }

    /// And the fallback still reads the cell, for the answers that never
    /// arrive: a worker channel dropped out from under a request leaves the
    /// cell as the only account of what happened to it.
    #[test]
    fn an_unanswered_request_is_still_counted_from_the_cell() {
        let state = std::sync::Arc::new(CancellationState::new());
        let metrics = Metrics::new();
        let guard = ClientAbortGuard::new(std::sync::Arc::clone(&state), &metrics);

        assert!(state.set(CancelReason::Shutdown));
        guard.disarm(None);

        assert_eq!(
            metrics
                .request_cancelled_shutdown
                .load(std::sync::atomic::Ordering::Relaxed),
            1,
            "a request the drain cancelled and nobody answered went uncounted"
        );
    }

    #[test]
    fn test_request_id_generation() {
        let handler = RequestIdGenerator;
        let (parts, _) = http::Request::builder()
            .method(http::Method::GET)
            .uri("/test")
            .body(())
            .unwrap()
            .into_parts();

        let mut event = RequestReceived {
            parts,
            remote_addr: SocketAddr::new(std::net::Ipv4Addr::new(127, 0, 0, 1).into(), 8080),
            request_id: Default::default(),
            early_response: None,
            metadata: Vec::new(),
            profiling_mode: None,
        };

        handler.handle(&mut event);
        assert_eq!(event.request_id.len(), 20);
        assert!(event.request_id.chars().all(|c| c.is_ascii_hexdigit()));
    }

    #[test]
    fn test_request_id_uniqueness() {
        let handler = RequestIdGenerator;
        let ids: Vec<std::sync::Arc<str>> = (0..100)
            .map(|_| {
                let (parts, _) = http::Request::builder()
                    .method(http::Method::GET)
                    .uri("/test")
                    .body(())
                    .unwrap()
                    .into_parts();

                let mut event = RequestReceived {
                    parts,
                    remote_addr: SocketAddr::new(
                        std::net::Ipv4Addr::new(127, 0, 0, 1).into(),
                        8080,
                    ),
                    request_id: Default::default(),
                    early_response: None,
                    metadata: Vec::new(),
                    profiling_mode: None,
                };

                handler.handle(&mut event);
                event.request_id
            })
            .collect();

        let mut deduped = ids.clone();
        deduped.sort();
        deduped.dedup();
        assert_eq!(ids.len(), deduped.len());
    }
}
