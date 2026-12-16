pub mod compression;
pub mod connection;
pub mod error_pages;
pub mod internal;
pub mod listen;
pub mod rate_limit;
pub mod response;
pub mod routing;
pub mod send_timeout;
pub mod tls;
pub mod write_progress;

use std::net::SocketAddr;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::Duration;

use hyper::service::service_fn;
use hyper_util::rt::TokioIo;
use hyper_util::server::conn::auto::Builder;
use tokio::net::TcpStream;

use std::path::PathBuf;

use crate::config::{H2Config, ServerConfig};
use crate::events::EventDispatcher;
use crate::executor::ScriptExecutor;
use crate::metrics::Metrics;
use crate::server::response::static_file::FileCache;
use crate::server::routing::RouteConfig;
use crate::server::write_progress::{ProgressIo, WriteProgress};

/// What ended a connection, to the extent that decides how loudly to say so.
#[derive(Copy, Clone, Debug, Eq, PartialEq)]
pub enum ConnectionEnd {
    /// The peer went away mid-message: a cancelled fetch, a closed tab, a
    /// client that stopped waiting. Nothing here is the server's doing, and
    /// on a public listener it is the commonest thing that happens.
    ClientGone,
    /// A deadline of ours fired — the peer was too slow, or sent nothing.
    Timeout,
    /// A response was cut short on purpose (`ResponseCut`): its request failed
    /// after the headers had gone out, or the drain ended its stream. The
    /// client learns of it from the transfer failing; a script failure behind
    /// it is logged where it was raised. Only HTTP/1.1 ends a connection this
    /// way: HTTP/2 resets the stream and keeps the connection.
    Cut,
    /// Anything else, including everything unrecognised.
    Fault,
}

/// Classifies the error a connection ended with.
///
/// By type, walking the `source()` chain, because the text is not a place to
/// look: hyper writes "connection closed before message completed" for the
/// ordinary case of a client hanging up, which says nothing an operator can
/// match on and reads like a failure. The chain is walked rather than just
/// its head because the error arrives boxed through `hyper_util`'s connection
/// future and an I/O cause sits one link down.
///
/// Unrecognised errors are `Fault`: a new shape of failure should be loud
/// until someone has looked at it.
///
/// Bounded rather than walked to the end. Nothing in this dependency set
/// builds a chain that cycles, but `source()` is a trait method and a chain
/// that returned to itself would spin this connection's task at full tilt,
/// holding one of `MAX_CONNECTIONS`, and never log the line it was called to
/// choose. Sixteen links is far past anything real, so the bound costs the
/// honest cases nothing and the dishonest one a `Fault`.
pub fn classify_connection_end(err: &(dyn std::error::Error + 'static)) -> ConnectionEnd {
    let mut cause = Some(err);
    for _ in 0..16 {
        let Some(e) = cause else { break };
        if let Some(h) = e.downcast_ref::<hyper::Error>() {
            if h.is_timeout() {
                return ConnectionEnd::Timeout;
            }
            // hyper's own name for "the peer stopped sending mid-message".
            if h.is_incomplete_message() {
                return ConnectionEnd::ClientGone;
            }
        }
        if let Some(io) = e.downcast_ref::<std::io::Error>() {
            // `source()` of an `io::Error` skips the error it wraps, so the
            // marker is looked for here rather than one link down.
            if io
                .get_ref()
                .is_some_and(|inner| inner.is::<crate::types::ResponseCut>())
            {
                return ConnectionEnd::Cut;
            }
            use std::io::ErrorKind::*;
            match io.kind() {
                TimedOut => return ConnectionEnd::Timeout,
                ConnectionReset | ConnectionAborted | BrokenPipe | NotConnected | UnexpectedEof => {
                    return ConnectionEnd::ClientGone
                }
                _ => {}
            }
        }
        cause = e.source();
    }
    ConnectionEnd::Fault
}

/// RAII guard that calls `Metrics::connection_closed()` on drop.
struct ConnectionGuard(Arc<Metrics>);

impl Drop for ConnectionGuard {
    fn drop(&mut self) {
        self.0.connection_closed();
    }
}

/// Core HTTP server managing connections, routing, and shutdown.
pub struct Server {
    pub(crate) route_config: Arc<RouteConfig>,
    pub(crate) file_cache: Arc<FileCache>,
    pub(crate) executor: Arc<dyn ScriptExecutor>,
    pub(crate) metrics: Arc<Metrics>,
    pub(crate) dispatcher: Arc<EventDispatcher>,
    tls_acceptor: Option<tokio_rustls::TlsAcceptor>,
    pub(crate) compression: crate::server::compression::Levels,
    pub(crate) max_query_body: usize,
    /// Pre-computed `Cache-Control` header value, e.g. `"public, max-age=2592000"`.
    /// `None` = caching disabled.
    pub(crate) static_cache_control: Option<http::HeaderValue>,
    /// Pre-configured HTTP builder reused across all connections.
    http_builder: Builder<send_timeout::StreamExecutor>,
    /// `SEND_TIMEOUT_SECONDS` on each connection's socket.
    send_timeout: Option<Duration>,
    shutdown: Arc<AtomicBool>,
    /// Broadcast latch that flips to `true` when draining begins. Each
    /// connection subscribes and, on flip, calls hyper's `graceful_shutdown()`.
    /// Flipped via `send_replace` (stores even with zero receivers) and
    /// observed via `wait_for` (checks the current value before waiting), so
    /// a SIGTERM on an idle server and the accept→subscribe race are both
    /// covered without retaining an extra receiver.
    drain_tx: tokio::sync::watch::Sender<bool>,
}

impl Server {
    /// Create a new server from configuration.
    #[allow(clippy::too_many_arguments)]
    pub fn new(
        config: &ServerConfig,
        h2: &H2Config,
        executor: Arc<dyn ScriptExecutor>,
        metrics: Arc<Metrics>,
        dispatcher: Arc<EventDispatcher>,
        tls_acceptor: Option<tokio_rustls::TlsAcceptor>,
        compression: compression::Levels,
        max_query_body: usize,
        entry_file: Option<PathBuf>,
        worker_mode_enabled: bool,
        static_cache_control: Option<http::HeaderValue>,
        static_revalidate: bool,
        shutdown: Arc<AtomicBool>,
    ) -> Self {
        let mut route_config = RouteConfig::new(config, entry_file.as_deref(), worker_mode_enabled);
        if worker_mode_enabled {
            if let Some(entry) = entry_file {
                route_config.set_worker_route(entry);
            }
        }
        let file_cache = Arc::new(FileCache::with_revalidation(200, static_revalidate));

        // Pre-build the HTTP connection builder once — reused for every connection
        let mut http_builder = Builder::new(send_timeout::StreamExecutor::new(config.send_timeout));
        http_builder
            .http1()
            .timer(hyper_util::rt::TokioTimer::new())
            // Use vectored I/O (writev) to send headers + body in a single syscall.
            // Leave `pipeline_flush` off: with it on, hyper keeps pulling a
            // response body into its write buffer without limit instead of
            // waiting for the socket, so a client that reads slowly makes the
            // server hold a whole streamed body in memory. It also replaces
            // writev with a copy of every chunk into one flat buffer.
            .writev(true);
        if config.header_read_timeout > Duration::ZERO {
            http_builder
                .http1()
                .header_read_timeout(config.header_read_timeout);
        }
        // HTTP/2: increase flow-control windows from default 64KB to avoid stalls
        // on typical PHP responses (10-500KB). Connection window bounds total
        // concurrent transfer; per-stream window bounds individual responses.
        //
        // keep_alive PING/PONG detects dead connections (not Window Stall — a
        // client that responds to PINGs but holds a stream's window at 0 is
        // bounded only for bodies `send_timeout` times; a response in memory
        // stays pinned until the connection ends).
        // max_concurrent_streams caps per-connection parallelism, bounding the
        // number of stalled streams an attacker can hold open simultaneously.
        // max_header_list_size limits total decoded header bytes (HPACK bomb).
        // max_pending_accept_reset_streams: explicit Rapid Reset (CVE-2023-44487) cap
        {
            let mut h2b = http_builder.http2();
            h2b.timer(hyper_util::rt::TokioTimer::new())
                .initial_connection_window_size(8 * 1024 * 1024)
                .initial_stream_window_size(4 * 1024 * 1024)
                .max_concurrent_streams(h2.max_concurrent_streams)
                .max_pending_accept_reset_streams(h2.max_pending_accept_reset)
                .max_header_list_size(h2.max_header_list_bytes);
            if let Some(interval) = h2.keepalive_interval {
                h2b.keep_alive_interval(interval)
                    .keep_alive_timeout(h2.keepalive_timeout);
            }
        }

        let (drain_tx, _) = tokio::sync::watch::channel(false);

        Self {
            route_config: Arc::new(route_config),
            file_cache,
            executor,
            metrics,
            dispatcher,
            tls_acceptor,
            compression,
            max_query_body,
            static_cache_control,
            http_builder,
            send_timeout: config.send_timeout,
            shutdown,
            drain_tx,
        }
    }

    pub fn metrics(&self) -> &Arc<Metrics> {
        &self.metrics
    }

    /// Whether TLS is enabled on this server instance.
    pub(crate) fn is_tls(&self) -> bool {
        self.tls_acceptor.is_some()
    }

    /// Signal the server to stop accepting new connections.
    pub fn shutdown(&self) {
        self.executor.shutdown();
        self.shutdown.store(true, Ordering::SeqCst);
        // Wake every live connection so it can send GOAWAY / Connection: close.
        // send_replace, not send: it stores the value even when no receiver is
        // currently subscribed (SIGTERM on an idle server).
        self.drain_tx.send_replace(true);
        // Latch the bridge drain flag so the worker-thread stream-flush path
        // and the C fiber scheduler observe the shutdown. On host builds
        // (no `php` feature) `bridge::ffi` is the mock and this is a no-op.
        unsafe { crate::bridge::ffi::oxphp_bridge_set_draining() };
    }

    /// Returns true if shutdown has been initiated.
    pub fn is_shutdown(&self) -> bool {
        self.shutdown.load(Ordering::SeqCst)
    }

    /// Returns the number of currently active connections.
    pub fn active_connections(&self) -> usize {
        self.metrics.active_connections()
    }

    /// Handle a single TCP connection (may serve multiple HTTP requests via keep-alive).
    pub async fn handle_connection(
        self: &Arc<Self>,
        stream: TcpStream,
        remote_addr: SocketAddr,
    ) -> Result<(), crate::types::BoxError> {
        if self.is_shutdown() {
            return Ok(());
        }

        // Disable Nagle's algorithm — send small responses immediately instead of
        // waiting up to 40ms for more data. Critical for HTTP keep-alive latency.
        let _ = stream.set_nodelay(true);

        self.metrics.connection_opened();
        let _guard = ConnectionGuard(Arc::clone(&self.metrics));

        // Per-connection close signal. Flips to `true` after `serve_connection`
        // returns (clean close, RST, or error). Each in-flight request races
        // its dispatch.await against this watch so HTTP/2 stream resets and
        // HTTP/1.1 between-request closes proactively cancel the worker.
        let (closed_tx, closed_rx) = tokio::sync::watch::channel(false);

        // Read by a response cut short, so that its client can take what the
        // connection still holds for it before the cut.
        let write_progress = WriteProgress::new();

        let server = Arc::clone(self); // 1 Arc clone for the connection
        let service = service_fn({
            let closed_rx = closed_rx.clone();
            let write_progress = Arc::clone(&write_progress);
            move |req: hyper::Request<hyper::body::Incoming>| {
                let server = Arc::clone(&server); // 1 Arc clone per request (was 10)
                let closed_rx = closed_rx.clone();
                if req.version() >= http::Version::HTTP_2 {
                    write_progress.mark_http2();
                }
                let write_progress = Some(Arc::clone(&write_progress));
                async move {
                    connection::handle_request(req, &server, remote_addr, closed_rx, write_progress)
                        .await
                        .map(send_timeout::watch)
                }
            }
        });

        // `wait_for` checks the current value before waiting, so a flip that
        // landed between accept and this subscribe is still observed — no
        // accept→subscribe race.
        let mut drain_rx = self.drain_tx.subscribe();
        let socket = ProgressIo::new(stream, write_progress).with_send_timeout(self.send_timeout);
        let result = if let Some(ref acceptor) = self.tls_acceptor {
            // The handshake itself must also observe the drain latch: rustls
            // has no handshake timeout, and a client that connects and then
            // stalls mid-handshake would otherwise pin active_connections()
            // for the whole drain window.
            let tls_stream = tokio::select! {
                accepted = acceptor.accept(socket) => accepted?,
                _ = await_drain(&mut drain_rx) => {
                    // Deliberate wind-down, not a failure: an Err here would
                    // surface as a Connection-error log line on every deploy.
                    tracing::debug!("TLS handshake abandoned: server draining");
                    return Ok(());
                }
            };
            let io = TokioIo::new(tls_stream);
            self.serve_with_drain(io, service, &mut drain_rx).await
        } else {
            let io = TokioIo::new(socket);
            self.serve_with_drain(io, service, &mut drain_rx).await
        };

        // Notify any in-flight handler that the connection is done. This lets
        // them race their dispatch against the watch and trigger client-abort
        // cancellation on the worker side.
        let _ = closed_tx.send(true);

        // Returned as it came, not restated into a string: the caller decides
        // how loudly to log it, and the only thing that can tell a client
        // hanging up from a fault of ours is the error's type.
        result
    }

    /// Serve one connection, winding it down gracefully when the drain latch
    /// flips. Shared by the TLS and cleartext arms of `handle_connection` so the
    /// drain/`graceful_shutdown` logic lives in exactly one place.
    async fn serve_with_drain<I, S, B>(
        &self,
        io: I,
        service: S,
        drain_rx: &mut tokio::sync::watch::Receiver<bool>,
    ) -> Result<(), Box<dyn std::error::Error + Send + Sync>>
    where
        I: hyper::rt::Read + hyper::rt::Write + Unpin + Send + 'static,
        S: hyper::service::Service<
                hyper::Request<hyper::body::Incoming>,
                Response = hyper::Response<B>,
            > + Send
            + 'static,
        S::Future: Send + 'static,
        S::Error: Into<Box<dyn std::error::Error + Send + Sync>>,
        B: hyper::body::Body + Send + 'static,
        B::Data: Send,
        B::Error: Into<Box<dyn std::error::Error + Send + Sync>>,
    {
        let conn = self.http_builder.serve_connection(io, service);
        tokio::pin!(conn);
        tokio::select! {
            res = conn.as_mut() => res,
            _ = await_drain(drain_rx) => {
                // GOAWAY (h2) / Connection: close (h1), then finish in-flight work.
                conn.as_mut().graceful_shutdown();
                let res = conn.as_mut().await;
                if res.as_ref().is_err_and(|e| is_unread_connection_cancelled(e.as_ref())) {
                    // Deliberate wind-down, not a failure: an Err here would
                    // surface as a Connection-error log line on every deploy.
                    tracing::debug!("Connection closed before its first bytes were read: server draining");
                    return Ok(());
                }
                res
            }
        }
    }
}

/// Resolves once the drain latch is set. The value `wait_for` returns holds a
/// read guard that is not `Send`; dropped here, it is never stored in the
/// `select!` that awaits this, which would make the whole connection future
/// non-spawnable.
async fn await_drain(drain_rx: &mut tokio::sync::watch::Receiver<bool>) {
    let _ = drain_rx.wait_for(|&draining| draining).await;
}

/// Whether `err` is how a connection ends whose graceful shutdown began before
/// its first bytes were read. `hyper_util`'s auto builder reads them to tell
/// HTTP/1 from HTTP/2 before serving anything, and a shutdown begun during that
/// read ends it with this error and nothing else (hyper-util 0.1.20,
/// `server/conn/auto`). Nothing on the connection was read or answered: what
/// the client had sent, if anything, goes unanswered with it.
fn is_unread_connection_cancelled(err: &(dyn std::error::Error + 'static)) -> bool {
    err.downcast_ref::<std::io::Error>()
        .is_some_and(|io| io.kind() == std::io::ErrorKind::Interrupted)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::{Error, ErrorKind};

    fn boxed(err: Error) -> Box<dyn std::error::Error + Send + Sync> {
        Box::new(err)
    }

    #[test]
    fn a_version_read_cancelled_by_the_drain_is_a_wind_down() {
        // What hyper-util's auto builder ends such a connection with.
        let err = boxed(Error::new(ErrorKind::Interrupted, "Cancelled"));
        assert!(is_unread_connection_cancelled(err.as_ref()));
    }

    #[test]
    fn other_io_failures_during_a_drain_are_not() {
        for kind in [
            ErrorKind::ConnectionReset,
            ErrorKind::UnexpectedEof,
            ErrorKind::TimedOut,
            ErrorKind::Other,
        ] {
            let err = boxed(Error::new(kind, "x"));
            assert!(!is_unread_connection_cancelled(err.as_ref()), "{kind:?}");
        }
    }
}
