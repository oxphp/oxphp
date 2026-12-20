//! The exporters the OTel plugin hands to the batch span and log processors
//! and to the periodic metric reader.
//!
//! The SDK's batch processor gives the exporter each batch by value and, when
//! the export returns an error, logs it and drops the batch: it neither retries
//! nor counts what it lost. The periodic reader does the same with each
//! collection of metrics. The OTLP exporter can retry on its own, and that is
//! turned off where it is built. This wrapper sits in front of the OTLP
//! exporter — the last place that still holds the batch — to count the exports
//! that fail, to retry, once, an export whose first attempt failed fast, and,
//! over gRPC, to have the export after one the collector did not answer in time
//! open a new connection.
//!
//! The gRPC channel and the HTTP client that exporter sends over are built
//! here too; see [`grpc_channel`] and [`LoggingHttpClient`].

use std::fmt::Write as _;
use std::future::Future;
use std::net::{SocketAddr, ToSocketAddrs};
use std::pin::Pin;
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, PoisonError};
use std::task::{Context, Poll};
use std::time::{Duration, Instant};

use hyper_util::client::legacy::connect::dns::Name;
use hyper_util::client::legacy::connect::HttpConnector;
use opentelemetry_http::{Bytes, HttpError, Request, Response};
use opentelemetry_sdk::error::{OTelSdkError, OTelSdkResult};
use opentelemetry_sdk::logs::{LogBatch, LogExporter};
use opentelemetry_sdk::metrics::data::ResourceMetrics;
use opentelemetry_sdk::metrics::exporter::PushMetricExporter;
use opentelemetry_sdk::metrics::Temporality;
use opentelemetry_sdk::trace::{SpanData, SpanExporter};
use opentelemetry_sdk::Resource;
use tonic::transport::{Channel, ClientTlsConfig};

use crate::plugins::client_errors::{error_chain, without_credentials};

/// Upper bound on how long a failed first attempt may have taken and still be
/// retried; see [`retry_within`].
const RETRY_WITHIN_MAX: Duration = Duration::from_secs(1);

/// Pause before the retry. The error that ends the first attempt comes from
/// the connection's own task; the task that hands requests to that connection
/// can see the connection close a moment later, and a retry it accepts in
/// between fails on the same dead connection.
const RETRY_PAUSE: Duration = Duration::from_millis(100);

/// The window a failed first attempt must fall inside to be retried: half the
/// export timeout, and never more than a second.
///
/// A connection that fails this fast is not the collector being slow: it is a
/// reset on a connection the collector side has already forgotten, a request
/// cancelled because its connection closed, a refused connect. An attempt that
/// ran into the export timeout is never inside the window, so a slow collector
/// is not asked twice for the same batch.
pub(super) fn retry_within(timeout: Duration) -> Duration {
    (timeout / 2).min(RETRY_WITHIN_MAX)
}

/// Whether a failed export ended without an answer from the collector: its
/// connection broke, closed, or could not be made.
///
/// Both exporters hand the error back only as text (opentelemetry-otlp
/// 0.33). Over gRPC it is `TonicTracesClient export failed with gRPC code:
/// <code>`, `TonicMetricsClient` for metrics, followed by `: ` and the chain
/// of the status's source when it has one. tonic gives a status a source when the request failed below gRPC: the
/// chain starts with its `transport error` when no response came, and with
/// hyper's error when a response broke off after its headers — one the
/// collector may have acted on, so it is not sent again. A status the
/// collector answered with — in its trailers, or inferred from the HTTP status
/// of a proxy in between — has none. Over HTTP an error status the collector, or a
/// load balancer in front of it, answered with is `HTTP export failed with
/// status code: <status>`, and every request that got no response is `HTTP
/// export failed: network error`: a reset, a refused connect, a forward proxy
/// (`HTTPS_PROXY`) that refuses to open a tunnel to the collector, and the
/// export timeout too. An attempt that ran out of time never falls inside the
/// retry window.
///
/// The OTLP specification forbids retrying most of those answers, and the
/// delay a throttling collector asks for travels where the text leaves it out:
/// in the gRPC status details, or in the `Retry-After` header. Should an
/// upgrade of opentelemetry-otlp or tonic change the text, retries stop rather
/// than spread to those answers.
fn collector_did_not_answer(error: &str) -> bool {
    if let Some((_, after)) = error.split_once(" export failed with gRPC code: ") {
        return after
            .split_once(": ")
            .is_some_and(|(_, source)| source.starts_with("transport error"));
    }
    error == "HTTP export failed: network error"
}

/// Whether a gRPC export failed because the collector had not answered it by
/// the export timeout: tonic's request timer, which starts once the channel
/// is connected (`TimeoutExpired` in tonic 0.14.5), as opentelemetry-otlp
/// 0.33.1 renders it. A connect that ran out of time reads `deadline has
/// elapsed` instead. Should an upgrade change the text, exporters stop being
/// replaced rather than start being replaced on other failures.
fn got_no_answer_in_time(error: &OTelSdkError) -> bool {
    matches!(error, OTelSdkError::InternalFailure(message)
        if message.split_once(" export failed with gRPC code: ")
            .is_some_and(|(_, after)| after == "Cancelled: transport error: Timeout expired"))
}

/// The client the OTLP/HTTP exporter sends with: reqwest's blocking client.
///
/// The exporter reports every request that got no answer as `HTTP export
/// failed: network error` alone, and reqwest's error prints no cause, so this
/// logs why: a refused connect, a failed TLS handshake, a reset. A
/// response whose body breaks off after its status line is still the
/// collector's answer, and goes to the exporter as that status with an empty
/// body: failed in the client, it would be retried as if no answer had come.
#[derive(Debug)]
pub(super) struct LoggingHttpClient(Option<reqwest::blocking::Client>);

/// The client is dropped on a thread of its own: dropping reqwest's blocking
/// client waits for every name lookup it started, and a lookup an export gave
/// up on keeps running until the resolver answers or gives up. The batch
/// processor's thread drops the exporter, and with it the client, when it
/// exits, and the processor's shutdown joins that thread without a time limit
/// (opentelemetry_sdk 0.33.1).
impl Drop for LoggingHttpClient {
    fn drop(&mut self) {
        if let Some(client) = self.0.take() {
            // Should the thread not start, the closure and the client in it
            // are dropped here instead.
            let _ = std::thread::Builder::new()
                .name("otel-http-client-drop".into())
                .spawn(move || drop(client));
        }
    }
}

/// The largest response body read, as in opentelemetry-http's own clients.
const MAX_RESPONSE_BODY: u64 = 4 * 1024 * 1024;

impl LoggingHttpClient {
    /// Built on a thread of its own, as opentelemetry-otlp builds its default
    /// client: building reqwest's blocking client panics inside a Tokio
    /// runtime, and this is built inside one.
    ///
    /// For an endpoint without TLS, a host with no CA certificates gets a
    /// client that trusts none: on Linux reqwest 0.13.3 builds no client there
    /// at all (rustls-platform-verifier 0.7.0). Only then: a collector behind
    /// an `https://` proxy or redirect still needs the system's certificates.
    pub(super) fn new(timeout: Duration, endpoint_uses_tls: bool) -> Result<Self, String> {
        std::thread::Builder::new()
            .name("otel-http-client-build".into())
            .spawn(move || {
                let builder = || reqwest::blocking::Client::builder().timeout(timeout);
                builder().build().or_else(|error| {
                    if endpoint_uses_tls {
                        return Err(error);
                    }
                    builder().tls_certs_only([]).build().map_err(|_| error)
                })
            })
            .map_err(|e| format!("cannot start the thread building the HTTP client: {e}"))?
            .join()
            .map_err(|_| "the thread building the HTTP client panicked".to_string())?
            .map(|client| Self(Some(client)))
            .map_err(|e| error_chain(&e))
    }

    fn send(&self, request: Request<Bytes>) -> Result<Response<Bytes>, HttpError> {
        use std::io::Read as _;
        let mut response = self
            .0
            .as_ref()
            .expect("the client is taken only when dropped")
            .execute(request.try_into()?)
            .map_err(without_credentials)?;
        let status = response.status();
        let headers = std::mem::take(response.headers_mut());
        let mut body = Vec::new();
        if let Err(error) = (&mut response)
            .take(MAX_RESPONSE_BODY + 1)
            .read_to_end(&mut body)
        {
            tracing::warn!(
                plugin = "otel",
                status = status.as_u16(),
                error = %error_chain(&error),
                "OTLP HTTP response broke off after its status line"
            );
            body.clear();
        }
        if body.len() as u64 > MAX_RESPONSE_BODY {
            return Err(Box::new(opentelemetry_http::ResponseBodyTooLarge::new()));
        }
        let mut answer = Response::builder().status(status).body(Bytes::from(body))?;
        *answer.headers_mut() = headers;
        Ok(answer)
    }
}

#[async_trait::async_trait]
impl opentelemetry_http::HttpClient for LoggingHttpClient {
    async fn send_bytes(&self, request: Request<Bytes>) -> Result<Response<Bytes>, HttpError> {
        let result = self.send(request);
        // An answer over the size limit is a response, and the exporter names
        // it itself.
        if let Some(error) = result
            .as_ref()
            .err()
            .filter(|error| !error.is::<opentelemetry_http::ResponseBodyTooLarge>())
        {
            tracing::warn!(
                plugin = "otel",
                error = %error_chain(error.as_ref()),
                "OTLP HTTP request got no response"
            );
        }
        result
    }
}

/// TCP keepalive on the export connection: the first probe goes out after
/// this long without traffic, the next ones every [`TCP_KEEPALIVE_INTERVAL`].
/// The probes keep the connection in the tables of the NAT gateways and load
/// balancers in between, which may drop an idle one after a few minutes (350
/// seconds on an AWS NAT gateway, four minutes by default on an Azure load
/// balancer) — between exports, the connection is idle. They also find out a
/// peer that is gone: the connection is closed once [`TCP_KEEPALIVE_PROBES`]
/// of them go unanswered, about a minute after the peer last answered. On
/// Linux `TCP_USER_TIMEOUT` takes over that decision: the connection is closed
/// once a probe has gone out and the export timeout has passed since the peer
/// last answered, about 40 seconds in at the default timeout.
const TCP_KEEPALIVE_IDLE: Duration = Duration::from_secs(30);
const TCP_KEEPALIVE_INTERVAL: Duration = Duration::from_secs(10);
const TCP_KEEPALIVE_PROBES: u32 = 3;

/// The channel the OTLP gRPC exporter sends over.
///
/// The channel the exporter builds itself bounds only the request: the export
/// timeout starts once a connection is ready. A connect that hangs holds the
/// export much longer than the timeout — a TLS handshake with a peer that
/// accepted the connection and never answers, for good — and a connection
/// whose far side is gone without a word fails every export sent over it, each
/// after the full timeout, until the operating system gives up on it. This
/// one bounds both by the same timeout:
///
/// - connecting — name lookup, TCP and the TLS handshake together — fails once
///   the export timeout has passed;
/// - on Linux, the connection is closed once what was sent on it has gone
///   unacknowledged for the export timeout, or could not be sent for that long
///   because the peer stopped taking anything (`TCP_USER_TIMEOUT`). The export
///   over a connection that died still fails at the export timeout; the
///   exporter is then built anew (see [`RetryingExporter::reconnecting`]), and
///   the old connection closed shortly after;
/// - the socket carries TCP keepalive; see [`TCP_KEEPALIVE_IDLE`].
///
/// It does not ping the collector (HTTP/2 PING), though pings would find a
/// dead connection on any system. grpc-go — the gRPC server of the OpenTelemetry
/// Collector — counts the pings of a connection across its calls, and by
/// default closes the connection with GOAWAY `too_many_pings` on the third
/// that comes, with nothing written by the server in between, sooner than five
/// minutes after the one before (two hours with no call open), failing the
/// export in flight. Pings frequent enough to find a dead connection within one
/// export get there during the export after one left unanswered past the
/// timeout.
pub(super) fn grpc_channel(
    endpoint: String,
    timeout: Duration,
    tls: Option<ClientTlsConfig>,
) -> Result<Channel, Box<dyn std::error::Error>> {
    // Parsed as a URI, as the exporter parses its own endpoint: a `unix:`
    // socket path is refused here, not sent to a host named after tonic's
    // placeholder authority by the TCP connector below.
    let mut endpoint = Channel::from_shared(endpoint)?
        .timeout(timeout)
        .connect_timeout(timeout);
    if let Some(tls) = tls {
        endpoint = endpoint.tls_config(tls)?;
    }
    // tonic bounds the whole connect made through a connector of its caller by
    // the connect timeout, TLS handshake included.
    Ok(endpoint.connect_with_connector_lazy(grpc_connector(timeout)))
}

/// The TCP connector tonic would build for this channel, plus TCP keepalive
/// and, on Linux, `TCP_USER_TIMEOUT`, with names looked up by
/// [`ThreadResolver`]. Its own connect timeout is split between the addresses
/// a name resolves to, so one address that never answers does not use up the
/// whole of it.
fn grpc_connector(timeout: Duration) -> HttpConnector<ThreadResolver> {
    let mut http = HttpConnector::new_with_resolver(ThreadResolver);
    // https is handled above this connector, by tonic's TLS layer.
    http.enforce_http(false);
    http.set_nodelay(true);
    http.set_connect_timeout(Some(timeout));
    http.set_keepalive(Some(TCP_KEEPALIVE_IDLE));
    http.set_keepalive_interval(Some(TCP_KEEPALIVE_INTERVAL));
    http.set_keepalive_retries(Some(TCP_KEEPALIVE_PROBES));
    // With no limit the socket keeps the system's own: a `TCP_USER_TIMEOUT`
    // that long would also stop keepalive closing a connection whose peer is
    // gone, and nothing else would end an export over it.
    #[cfg(target_os = "linux")]
    http.set_tcp_user_timeout((timeout < super::settings::NO_LIMIT).then_some(timeout));
    http
}

/// Looks up the collector's name for the gRPC connector, on a thread of its
/// own for each lookup.
///
/// hyper-util's own resolver runs `getaddrinfo` in the blocking pool of the
/// runtime the connect runs on (hyper-util 0.1.20), and that runtime, dropped
/// as the server exits, waits for the pool's threads without a limit: a lookup
/// that no resolver answers held the exit until the system's resolver gave up,
/// long after the export had. Nothing waits for a thread of its own, and an
/// answer it gets after the connect gave up goes nowhere. A name is looked up
/// only to connect, so one thread a lookup costs little.
#[derive(Debug, Clone, Copy)]
struct ThreadResolver;

impl tonic::codegen::Service<Name> for ThreadResolver {
    type Response = std::vec::IntoIter<SocketAddr>;
    type Error = std::io::Error;
    type Future = Pin<Box<dyn Future<Output = Result<Self::Response, Self::Error>> + Send>>;

    fn poll_ready(&mut self, _: &mut Context<'_>) -> Poll<Result<(), Self::Error>> {
        Poll::Ready(Ok(()))
    }

    fn call(&mut self, name: Name) -> Self::Future {
        let (answer, answered) = tokio::sync::oneshot::channel();
        let started = std::thread::Builder::new()
            .name("otel-name-lookup".into())
            .spawn(move || {
                // Port 0: the connector puts the endpoint's port on each address.
                let addresses = (name.as_str(), 0)
                    .to_socket_addrs()
                    .map(Iterator::collect::<Vec<_>>);
                let _ = answer.send(addresses);
            });
        Box::pin(async move {
            started?;
            answered
                .await
                .map_err(|_| std::io::Error::other("the name lookup thread stopped"))?
                .map(Vec::into_iter)
        })
    }
}

/// Counters for `/metrics`, written by the export threads of the batch
/// processor and the metric reader — the queue's by whichever thread ends a
/// span — and read by the metrics endpoint.
#[derive(Debug, Default)]
pub(super) struct ExportStats {
    failures: AtomicU64,
    failed_spans: AtomicU64,
    retries: AtomicU64,
    queue_dropped: AtomicU64,
    metric_failures: AtomicU64,
    metric_retries: AtomicU64,
    log_failures: AtomicU64,
    log_failed_records: AtomicU64,
    log_retries: AtomicU64,
    log_queue_dropped: AtomicU64,
}

/// What one export carries, as its log lines and counters tell it.
#[derive(Debug, Clone, Copy)]
enum Batch {
    Spans(usize),
    Metrics,
    Logs(usize),
}

/// What an [`ExportQueue`] holds.
#[derive(Debug, Clone, Copy)]
pub(super) enum Queued {
    Spans,
    LogRecords,
}

impl ExportStats {
    /// An item was dropped because its export queue was full.
    pub(super) fn queue_full(&self, queued: Queued) {
        let counter = match queued {
            Queued::Spans => &self.queue_dropped,
            Queued::LogRecords => &self.log_queue_dropped,
        };
        counter.fetch_add(1, Ordering::Relaxed);
    }

    fn retried(&self, batch: Batch) {
        let counter = match batch {
            Batch::Spans(_) => &self.retries,
            Batch::Metrics => &self.metric_retries,
            Batch::Logs(_) => &self.log_retries,
        };
        counter.fetch_add(1, Ordering::Relaxed);
    }

    fn failed(&self, batch: Batch) {
        match batch {
            Batch::Spans(spans) => {
                self.failures.fetch_add(1, Ordering::Relaxed);
                self.failed_spans.fetch_add(spans as u64, Ordering::Relaxed);
            }
            Batch::Metrics => {
                self.metric_failures.fetch_add(1, Ordering::Relaxed);
            }
            Batch::Logs(records) => {
                self.log_failures.fetch_add(1, Ordering::Relaxed);
                self.log_failed_records
                    .fetch_add(records as u64, Ordering::Relaxed);
            }
        }
    }

    pub(super) fn collect(&self, out: &mut String) {
        let counters = [
            (
                "oxphp_otel_export_failures_total",
                "OTLP span exports that failed, after the retry where one was made. Their spans are not sent again.",
                &self.failures,
            ),
            (
                "oxphp_otel_export_failed_spans_total",
                "Spans carried by the OTLP exports that failed.",
                &self.failed_spans,
            ),
            (
                "oxphp_otel_export_retries_total",
                "OTLP span exports retried after a first attempt that failed fast, without an answer from the collector.",
                &self.retries,
            ),
            (
                "oxphp_otel_export_queue_dropped_spans_total",
                "Spans dropped before export because the export queue (OTEL_BSP_MAX_QUEUE_SIZE) was full.",
                &self.queue_dropped,
            ),
            (
                "oxphp_otel_metric_export_failures_total",
                "OTLP metric exports that failed, after the retry where one was made. They are not sent again.",
                &self.metric_failures,
            ),
            (
                "oxphp_otel_metric_export_retries_total",
                "OTLP metric exports retried after a first attempt that failed fast, without an answer from the collector.",
                &self.metric_retries,
            ),
            (
                "oxphp_otel_log_export_failures_total",
                "OTLP log exports that failed, after the retry where one was made. Their records are not sent again.",
                &self.log_failures,
            ),
            (
                "oxphp_otel_log_export_failed_records_total",
                "Log records carried by the OTLP log exports that failed.",
                &self.log_failed_records,
            ),
            (
                "oxphp_otel_log_export_retries_total",
                "OTLP log exports retried after a first attempt that failed fast, without an answer from the collector.",
                &self.log_retries,
            ),
            (
                "oxphp_otel_log_queue_dropped_records_total",
                "Log records dropped before export because the export queue (OTEL_BLRP_MAX_QUEUE_SIZE) was full.",
                &self.log_queue_dropped,
            ),
        ];
        for (name, help, value) in counters {
            let _ = writeln!(out, "# HELP {name} {help}");
            let _ = writeln!(out, "# TYPE {name} counter");
            let _ = writeln!(out, "{name} {}", value.load(Ordering::Relaxed));
        }
    }
}

/// The items handed to a batch processor and not yet to its exporter.
///
/// The span and log processors drop an item that finds their queue full and
/// keep the count to themselves: opentelemetry_sdk 0.33.1 logs the first drop,
/// and the total only at shutdown. An item is admitted here first, against the
/// same size. The processor's queue never holds more items than this count, so
/// it never fills, and an item that does not fit is dropped here, where it is
/// counted.
#[derive(Debug)]
pub(super) struct ExportQueue {
    capacity: usize,
    queued: AtomicUsize,
    stats: Arc<ExportStats>,
    holds: Queued,
    warned: AtomicBool,
}

impl ExportQueue {
    pub(super) fn new(capacity: usize, stats: Arc<ExportStats>, holds: Queued) -> Self {
        Self {
            capacity,
            queued: AtomicUsize::new(0),
            stats,
            holds,
            warned: AtomicBool::new(false),
        }
    }

    /// Take a place for one item: false, and counted, when there is none.
    pub(super) fn admit(&self) -> bool {
        let admitted = self
            .queued
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |queued| {
                (queued < self.capacity).then_some(queued + 1)
            })
            .is_ok();
        if !admitted {
            self.stats.queue_full(self.holds);
            if !self.warned.swap(true, Ordering::Relaxed) {
                match self.holds {
                    Queued::Spans => tracing::warn!(
                        plugin = "otel",
                        queue_size = self.capacity,
                        "OTel export queue is full, spans are dropped; \
                         oxphp_otel_export_queue_dropped_spans_total counts them, \
                         and this is logged once"
                    ),
                    Queued::LogRecords => tracing::warn!(
                        plugin = "otel",
                        queue_size = self.capacity,
                        "OTel log export queue is full, PHP log records are dropped; \
                         oxphp_otel_log_queue_dropped_records_total counts them, \
                         and this is logged once"
                    ),
                }
            }
        }
        admitted
    }

    /// `count` admitted items have left the processor's queue for its exporter.
    fn taken(&self, count: usize) {
        let _ = self
            .queued
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |queued| {
                debug_assert!(queued >= count, "{count} items taken, {queued} queued");
                // Saturating: a count gone below zero would wrap and fill
                // the queue for good.
                Some(queued.saturating_sub(count))
            });
    }
}

/// The exporter a batch processor hands its batches to: tells the queue a
/// batch has left it, then hands the batch on.
#[derive(Debug)]
pub(super) struct Dequeued<E> {
    inner: E,
    queue: Arc<ExportQueue>,
}

impl<E> Dequeued<E> {
    pub(super) fn new(inner: E, queue: Arc<ExportQueue>) -> Self {
        Self { inner, queue }
    }
}

impl<E: SpanExporter> SpanExporter for Dequeued<E> {
    async fn export(&self, batch: Vec<SpanData>) -> OTelSdkResult {
        self.queue.taken(batch.len());
        self.inner.export(batch).await
    }

    fn shutdown_with_timeout(&self, timeout: Duration) -> OTelSdkResult {
        self.inner.shutdown_with_timeout(timeout)
    }

    fn shutdown(&self) -> OTelSdkResult {
        self.inner.shutdown()
    }

    fn force_flush(&self) -> OTelSdkResult {
        self.inner.force_flush()
    }

    fn set_resource(&mut self, resource: &Resource) {
        self.inner.set_resource(resource);
    }
}

impl<E: LogExporter> LogExporter for Dequeued<E> {
    async fn export(&self, batch: LogBatch<'_>) -> OTelSdkResult {
        self.queue.taken(batch.iter().count());
        self.inner.export(batch).await
    }

    fn shutdown_with_timeout(&self, timeout: Duration) -> OTelSdkResult {
        self.inner.shutdown_with_timeout(timeout)
    }

    fn shutdown(&self) -> OTelSdkResult {
        self.inner.shutdown()
    }

    fn set_resource(&mut self, resource: &Resource) {
        self.inner.set_resource(resource);
    }
}

/// Wraps the OTLP span, metric or log exporter; see the module documentation.
#[derive(Debug)]
pub(super) struct RetryingExporter<E> {
    /// Taken out for each export, so that a replacement does not wait for
    /// one in flight.
    inner: Mutex<Arc<E>>,
    reconnect: Option<Reconnect<E>>,
    /// The resource a replacement exporter is given.
    resource: Option<Resource>,
    stats: Arc<ExportStats>,
    retry_within: Duration,
}

/// Builds the exporter anew, over a connection of its own.
pub(super) type Rebuild<E> = Box<dyn Fn() -> Result<E, String> + Send + Sync>;

/// How the exporter is replaced; see [`RetryingExporter::reconnecting`].
struct Reconnect<E> {
    rebuild: Rebuild<E>,
}

impl<E> std::fmt::Debug for Reconnect<E> {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Reconnect").finish_non_exhaustive()
    }
}

impl<E> RetryingExporter<E> {
    pub(super) fn new(inner: E, stats: Arc<ExportStats>, retry_within: Duration) -> Self {
        Self {
            inner: Mutex::new(Arc::new(inner)),
            reconnect: None,
            resource: None,
            stats,
            retry_within,
        }
    }

    /// After a gRPC export the collector did not answer within the export
    /// timeout, the next one goes through an exporter `rebuild` makes.
    ///
    /// The gRPC exporter's channel keeps one connection for as long as the
    /// connection stays up. Behind a TCP load balancer, which keeps each
    /// connection on one collector, a collector that hangs while its system
    /// still acknowledges the data and the keepalive probes gets every export
    /// sent on that connection, and each runs out the timeout. A new exporter
    /// brings a new channel, whose connection is balanced anew. A collector
    /// that answers within the timeout, even slowly or with an error, keeps
    /// its connection, and so does a channel whose connect failed: it connects
    /// again for the next export anyway.
    pub(super) fn reconnecting(mut self, rebuild: Rebuild<E>) -> Self {
        self.reconnect = Some(Reconnect { rebuild });
        self
    }

    fn current(&self) -> Arc<E> {
        Arc::clone(&self.inner.lock().unwrap_or_else(PoisonError::into_inner))
    }
}

impl<E> RetryingExporter<E> {
    /// Replace the exporter with one `reconnect` builds and `adopt` readies.
    /// Should the build fail, the current one stays.
    fn replace(&self, batch: Batch, reconnect: &Reconnect<E>, adopt: impl FnOnce(&mut E)) {
        match (reconnect.rebuild)() {
            Ok(mut exporter) => {
                adopt(&mut exporter);
                *self.inner.lock().unwrap_or_else(PoisonError::into_inner) = Arc::new(exporter);
                match batch {
                    Batch::Spans(_) => tracing::warn!(
                        plugin = "otel",
                        "OTLP span export got no answer within the timeout; \
                         the next export opens a new connection"
                    ),
                    Batch::Metrics => tracing::warn!(
                        plugin = "otel",
                        "OTLP metric export got no answer within the timeout; \
                         the next export opens a new connection"
                    ),
                    Batch::Logs(_) => tracing::warn!(
                        plugin = "otel",
                        "OTLP log export got no answer within the timeout; \
                         the next export opens a new connection"
                    ),
                }
            }
            Err(error) => match batch {
                Batch::Spans(_) => tracing::error!(
                    plugin = "otel",
                    error = %error,
                    "OTLP span exporter could not be built anew; the next export \
                     goes over the connection that got no answer"
                ),
                Batch::Metrics => tracing::error!(
                    plugin = "otel",
                    error = %error,
                    "OTLP metric exporter could not be built anew; the next export \
                     goes over the connection that got no answer"
                ),
                Batch::Logs(_) => tracing::error!(
                    plugin = "otel",
                    error = %error,
                    "OTLP log exporter could not be built anew; the next export \
                     goes over the connection that got no answer"
                ),
            },
        }
    }

    /// One export through the current exporter, which `attempt` makes: retried
    /// once when it failed fast without an answer, counted when it failed for
    /// good, and the exporter replaced when the collector did not answer it in
    /// time. `adopt` readies a replacement.
    async fn export_with<F>(
        &self,
        batch: Batch,
        mut attempt: impl FnMut(Arc<E>) -> F,
        adopt: impl FnOnce(&mut E),
    ) -> OTelSdkResult
    where
        F: Future<Output = OTelSdkResult>,
    {
        let inner = self.current();
        let started = Instant::now();
        let mut retried = false;
        let mut result = attempt(Arc::clone(&inner)).await;

        // The OTLP exporters report every failed request as `InternalFailure`:
        // a broken connection, the export timeout, or an error status the
        // collector answered with. Only a connection that failed fast is
        // retried. `AlreadyShutdown` and `Timeout` are not worth a second
        // attempt.
        if let Err(error @ OTelSdkError::InternalFailure(message)) = &result {
            if started.elapsed() < self.retry_within && collector_did_not_answer(message) {
                match batch {
                    Batch::Spans(spans) => tracing::warn!(
                        plugin = "otel",
                        spans,
                        error = %error,
                        "OTLP span export failed, retrying once"
                    ),
                    Batch::Metrics => tracing::warn!(
                        plugin = "otel",
                        error = %error,
                        "OTLP metric export failed, retrying once"
                    ),
                    Batch::Logs(records) => tracing::warn!(
                        plugin = "otel",
                        records,
                        error = %error,
                        "OTLP log export failed, retrying once"
                    ),
                }
                self.stats.retried(batch);
                // Blocking is fine here: the batch processor and the metric
                // reader run every export on a thread of their own, not on a
                // runtime worker.
                std::thread::sleep(RETRY_PAUSE);
                retried = true;
                result = attempt(inner).await;
            }
        }

        if let Err(error) = &result {
            self.stats.failed(batch);
            match batch {
                Batch::Spans(spans) => tracing::error!(
                    plugin = "otel",
                    spans,
                    retried,
                    error = %error,
                    "OTLP span export failed, the batch is dropped"
                ),
                Batch::Metrics => tracing::error!(
                    plugin = "otel",
                    retried,
                    error = %error,
                    "OTLP metric export failed and is not sent again"
                ),
                Batch::Logs(records) => tracing::error!(
                    plugin = "otel",
                    records,
                    retried,
                    error = %error,
                    "OTLP log export failed, the batch is dropped"
                ),
            }
            if let Some(reconnect) = &self.reconnect {
                if got_no_answer_in_time(error) {
                    self.replace(batch, reconnect, adopt);
                }
            }
        }
        result
    }
}

impl<E: SpanExporter> SpanExporter for RetryingExporter<E> {
    async fn export(&self, batch: Vec<SpanData>) -> OTelSdkResult {
        let spans = batch.len();
        // The inner exporter consumes the batch, so the retry needs its own copy.
        let copy = batch.clone();
        let mut batches = [batch, copy].into_iter();
        self.export_with(
            Batch::Spans(spans),
            |inner| {
                let batch = batches.next().unwrap_or_default();
                async move { inner.export(batch).await }
            },
            |exporter| {
                if let Some(resource) = &self.resource {
                    exporter.set_resource(resource);
                }
            },
        )
        .await
    }

    fn shutdown_with_timeout(&self, timeout: Duration) -> OTelSdkResult {
        self.current().shutdown_with_timeout(timeout)
    }

    fn shutdown(&self) -> OTelSdkResult {
        self.current().shutdown()
    }

    fn force_flush(&self) -> OTelSdkResult {
        self.current().force_flush()
    }

    fn set_resource(&mut self, resource: &Resource) {
        let inner = self.inner.get_mut().unwrap_or_else(PoisonError::into_inner);
        // Only an export holds a second reference, and the batch processor
        // sets the resource on the thread that runs its exports.
        let unshared = Arc::get_mut(inner);
        debug_assert!(unshared.is_some(), "the resource set during an export");
        if let Some(inner) = unshared {
            inner.set_resource(resource);
        }
        self.resource = Some(resource.clone());
    }
}

/// The metric reader collects into one value it keeps and hands it to every
/// export by reference, so a retry sends the same data without a copy.
impl<E: PushMetricExporter> PushMetricExporter for RetryingExporter<E> {
    async fn export(&self, metrics: &ResourceMetrics) -> OTelSdkResult {
        self.export_with(
            Batch::Metrics,
            |inner| async move { inner.export(metrics).await },
            |_| {},
        )
        .await
    }

    fn force_flush(&self) -> OTelSdkResult {
        self.current().force_flush()
    }

    fn shutdown_with_timeout(&self, timeout: Duration) -> OTelSdkResult {
        self.current().shutdown_with_timeout(timeout)
    }

    fn temporality(&self) -> Temporality {
        self.current().temporality()
    }
}

/// The batch processor hands each export the records by reference, so a
/// retry sends the same records again without a copy.
impl<E: LogExporter> LogExporter for RetryingExporter<E> {
    async fn export(&self, batch: LogBatch<'_>) -> OTelSdkResult {
        let records: Vec<_> = batch.iter().collect();
        self.export_with(
            Batch::Logs(records.len()),
            |inner| {
                let batch = LogBatch::new(&records);
                async move { inner.export(batch).await }
            },
            |exporter| {
                if let Some(resource) = &self.resource {
                    exporter.set_resource(resource);
                }
            },
        )
        .await
    }

    fn shutdown_with_timeout(&self, timeout: Duration) -> OTelSdkResult {
        self.current().shutdown_with_timeout(timeout)
    }

    fn set_resource(&mut self, resource: &Resource) {
        let inner = self.inner.get_mut().unwrap_or_else(PoisonError::into_inner);
        // As for spans: only an export holds a second reference.
        let unshared = Arc::get_mut(inner);
        debug_assert!(unshared.is_some(), "the resource set during an export");
        if let Some(inner) = unshared {
            inner.set_resource(resource);
        }
        self.resource = Some(resource.clone());
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::VecDeque;
    use std::convert::Infallible;
    use std::net::SocketAddr;
    use std::sync::atomic::AtomicUsize;
    use std::sync::Mutex;

    use bytes::Bytes;
    use http_body_util::{BodyExt, Empty, StreamBody};
    use hyper::body::{Frame, Incoming};
    use hyper::service::service_fn;
    use hyper_util::rt::{TokioExecutor, TokioIo};
    use opentelemetry::trace::{
        SpanContext, SpanId, SpanKind, Status, TraceFlags, TraceId, TraceState,
    };
    use opentelemetry::{InstrumentationScope, KeyValue};
    use opentelemetry_sdk::error::OTelSdkError;
    use opentelemetry_sdk::trace::{SpanEvents, SpanLinks};
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::net::{TcpListener, TcpStream};

    use super::super::spans::{EndedSpan, SpanPipeline};
    use super::super::{OtelPlugin, PipelineSettings};
    use crate::config::test_env::with_env;
    use crate::plugin::PluginError;

    // ─── Unit: the wrapper around a scripted exporter ─────────────────────

    /// What one export attempt of [`Scripted`] does: how long it takes, and
    /// how it ends.
    #[derive(Debug, Clone, Copy)]
    enum Outcome {
        Ok,
        InternalFailure,
        /// The export ran out the timeout waiting for the collector's answer.
        NoAnswer,
        Timeout,
        AlreadyShutdown,
    }

    /// An exporter that plays back a script of outcomes and records what it
    /// was handed.
    #[derive(Debug, Default)]
    struct Scripted {
        script: Mutex<VecDeque<(Duration, Outcome)>>,
        exported: Mutex<Vec<Vec<String>>>,
        resource: Mutex<Option<Resource>>,
        flushed: AtomicUsize,
        shut_down: Mutex<Vec<Duration>>,
        /// Calls to `shutdown()` itself, the method the batch processor
        /// calls, as opposed to `shutdown_with_timeout`.
        plain_shutdowns: AtomicUsize,
    }

    impl Scripted {
        fn new(script: &[(Duration, Outcome)]) -> Self {
            Self {
                script: Mutex::new(script.iter().copied().collect()),
                ..Self::default()
            }
        }
    }

    /// The wrapper owns its inner exporter, so the tests hand it this shared
    /// handle and keep another to read the recording back.
    #[derive(Debug)]
    struct Shared(Arc<Scripted>);

    impl Scripted {
        /// Record what an export carried, `names`, and play the next outcome.
        fn play(&self, names: Vec<String>) -> OTelSdkResult {
            self.exported.lock().unwrap().push(names);
            let (took, outcome) = self
                .script
                .lock()
                .unwrap()
                .pop_front()
                .expect("an export the script did not plan for");
            std::thread::sleep(took);
            match outcome {
                Outcome::Ok => Ok(()),
                Outcome::InternalFailure => Err(OTelSdkError::InternalFailure(
                    "TonicTracesClient export failed with gRPC code: Unknown: transport error: \
                     connection error: connection reset"
                        .into(),
                )),
                Outcome::NoAnswer => Err(OTelSdkError::InternalFailure(GRPC_NO_ANSWER.into())),
                Outcome::Timeout => Err(OTelSdkError::Timeout(took)),
                Outcome::AlreadyShutdown => Err(OTelSdkError::AlreadyShutdown),
            }
        }
    }

    impl SpanExporter for Shared {
        async fn export(&self, batch: Vec<SpanData>) -> OTelSdkResult {
            self.0
                .play(batch.iter().map(|s| s.name.to_string()).collect())
        }

        fn shutdown_with_timeout(&self, timeout: Duration) -> OTelSdkResult {
            self.0.shut_down.lock().unwrap().push(timeout);
            Ok(())
        }

        fn shutdown(&self) -> OTelSdkResult {
            self.0.plain_shutdowns.fetch_add(1, Ordering::SeqCst);
            Ok(())
        }

        fn force_flush(&self) -> OTelSdkResult {
            self.0.flushed.fetch_add(1, Ordering::SeqCst);
            Ok(())
        }

        fn set_resource(&mut self, resource: &Resource) {
            *self.0.resource.lock().unwrap() = Some(resource.clone());
        }
    }

    /// [`Shared`] for the metric reader: an export records how many scopes
    /// it carried.
    #[derive(Debug)]
    struct SharedMetrics(Arc<Scripted>);

    impl PushMetricExporter for SharedMetrics {
        async fn export(&self, metrics: &ResourceMetrics) -> OTelSdkResult {
            self.0
                .play(vec![format!("{} scopes", metrics.scope_metrics().count())])
        }

        fn force_flush(&self) -> OTelSdkResult {
            self.0.flushed.fetch_add(1, Ordering::SeqCst);
            Ok(())
        }

        fn shutdown_with_timeout(&self, timeout: Duration) -> OTelSdkResult {
            self.0.shut_down.lock().unwrap().push(timeout);
            Ok(())
        }

        fn temporality(&self) -> Temporality {
            Temporality::Delta
        }
    }

    /// [`Shared`] for the log processor: an export records the bodies of
    /// its records.
    #[derive(Debug)]
    struct SharedLogs(Arc<Scripted>);

    impl LogExporter for SharedLogs {
        async fn export(&self, batch: LogBatch<'_>) -> OTelSdkResult {
            self.0.play(
                batch
                    .iter()
                    .map(|(record, _)| match record.body() {
                        Some(opentelemetry::logs::AnyValue::String(body)) => body.to_string(),
                        other => format!("{other:?}"),
                    })
                    .collect(),
            )
        }

        fn shutdown_with_timeout(&self, timeout: Duration) -> OTelSdkResult {
            self.0.shut_down.lock().unwrap().push(timeout);
            Ok(())
        }

        fn set_resource(&mut self, resource: &Resource) {
            *self.0.resource.lock().unwrap() = Some(resource.clone());
        }
    }

    fn span(name: &'static str) -> SpanData {
        SpanData {
            span_context: SpanContext::new(
                TraceId::from(1),
                SpanId::from(1),
                TraceFlags::SAMPLED,
                false,
                TraceState::default(),
            ),
            parent_span_id: SpanId::INVALID,
            parent_span_is_remote: false,
            span_kind: SpanKind::Server,
            name: name.into(),
            start_time: std::time::UNIX_EPOCH,
            end_time: std::time::UNIX_EPOCH,
            attributes: Vec::new(),
            dropped_attributes_count: 0,
            events: SpanEvents::default(),
            links: SpanLinks::default(),
            status: Status::Unset,
            instrumentation_scope: InstrumentationScope::default(),
        }
    }

    /// Export `batch` through a wrapper around `script` with a retry window of
    /// `within`, and return the result, the recording and the counters.
    fn export_through(
        script: &[(Duration, Outcome)],
        within: Duration,
        batch: Vec<SpanData>,
    ) -> (OTelSdkResult, Arc<Scripted>, Arc<ExportStats>) {
        let inner = Arc::new(Scripted::new(script));
        let stats = Arc::new(ExportStats::default());
        let exporter = RetryingExporter::new(Shared(inner.clone()), stats.clone(), within);
        let rt = tokio::runtime::Builder::new_current_thread()
            .build()
            .unwrap();
        let result = rt.block_on(exporter.export(batch));
        (result, inner, stats)
    }

    fn counters(stats: &ExportStats) -> (u64, u64, u64) {
        (
            stats.failures.load(Ordering::SeqCst),
            stats.failed_spans.load(Ordering::SeqCst),
            stats.retries.load(Ordering::SeqCst),
        )
    }

    const FAST: Duration = Duration::ZERO;

    /// A gRPC export the collector did not answer by the export timeout, as
    /// the stack in `a_connection_whose_peer_never_answers_costs_one_export_and_is_replaced`
    /// reports it.
    const GRPC_NO_ANSWER: &str =
        "TonicTracesClient export failed with gRPC code: Cancelled: transport error: Timeout expired";
    /// Wide enough that a scheduling pause on a loaded host does not push a
    /// zero-length attempt out of it.
    const WINDOW: Duration = Duration::from_millis(250);

    #[test]
    fn a_fast_failure_is_retried_with_the_same_spans() {
        let (result, inner, stats) = export_through(
            &[(FAST, Outcome::InternalFailure), (FAST, Outcome::Ok)],
            WINDOW,
            vec![span("a"), span("b")],
        );

        assert!(
            result.is_ok(),
            "the retry delivered, so the export did: {result:?}"
        );
        let exported = inner.exported.lock().unwrap();
        assert_eq!(
            *exported,
            vec![vec!["a", "b"], vec!["a", "b"]],
            "the retry must carry the batch the first attempt lost"
        );
        assert_eq!(
            counters(&stats),
            (0, 0, 1),
            "(failures, failed_spans, retries)"
        );
    }

    #[test]
    fn a_failure_after_the_window_is_counted_and_not_retried() {
        let (result, inner, stats) = export_through(
            &[(WINDOW * 2, Outcome::InternalFailure)],
            WINDOW,
            vec![span("a"), span("b"), span("c")],
        );

        assert!(result.is_err(), "a lost batch is still an error to the SDK");
        assert_eq!(inner.exported.lock().unwrap().len(), 1, "no second attempt");
        assert_eq!(
            counters(&stats),
            (1, 3, 0),
            "(failures, failed_spans, retries)"
        );
    }

    #[test]
    fn a_timeout_or_shutdown_error_is_counted_and_not_retried() {
        for outcome in [Outcome::Timeout, Outcome::AlreadyShutdown] {
            let (result, inner, stats) =
                export_through(&[(FAST, outcome)], WINDOW, vec![span("a")]);

            assert!(result.is_err(), "{outcome:?}");
            assert_eq!(
                inner.exported.lock().unwrap().len(),
                1,
                "{outcome:?} must not be retried"
            );
            assert_eq!(counters(&stats), (1, 1, 0), "{outcome:?}");
        }
    }

    #[test]
    fn a_retry_that_fails_too_counts_the_batch_once() {
        let (result, inner, stats) = export_through(
            &[
                (FAST, Outcome::InternalFailure),
                (FAST, Outcome::InternalFailure),
            ],
            WINDOW,
            vec![span("a"), span("b")],
        );

        assert!(result.is_err());
        assert_eq!(inner.exported.lock().unwrap().len(), 2);
        assert_eq!(
            counters(&stats),
            (1, 2, 1),
            "(failures, failed_spans, retries)"
        );
    }

    #[test]
    fn the_wrapper_passes_lifecycle_calls_through() {
        let inner = Arc::new(Scripted::default());
        let mut exporter = RetryingExporter::new(
            Shared(inner.clone()),
            Arc::new(ExportStats::default()),
            WINDOW,
        );

        let resource = Resource::builder()
            .with_attribute(KeyValue::new("service.name", "checkout"))
            .build();
        exporter.set_resource(&resource);
        exporter.force_flush().unwrap();
        exporter
            .shutdown_with_timeout(Duration::from_secs(3))
            .unwrap();
        exporter.shutdown().unwrap();

        assert_eq!(
            inner.resource.lock().unwrap().as_ref(),
            Some(&resource),
            "without the resource every exported span loses service.name"
        );
        assert_eq!(inner.flushed.load(Ordering::SeqCst), 1);
        assert_eq!(
            *inner.shut_down.lock().unwrap(),
            vec![Duration::from_secs(3)]
        );
        assert_eq!(inner.plain_shutdowns.load(Ordering::SeqCst), 1);
    }

    /// An exporter that counts the times it is built and hands out `exporter`.
    fn rebuild_to(exporter: &Arc<Scripted>, built: &Arc<AtomicUsize>) -> Rebuild<Shared> {
        let (exporter, built) = (exporter.clone(), built.clone());
        Box::new(move || {
            built.fetch_add(1, Ordering::SeqCst);
            Ok(Shared(exporter.clone()))
        })
    }

    #[test]
    fn an_export_the_collector_does_not_answer_replaces_the_exporter() {
        let first = Arc::new(Scripted::new(&[(FAST, Outcome::NoAnswer)]));
        let second = Arc::new(Scripted::new(&[(FAST, Outcome::Ok)]));
        let built = Arc::new(AtomicUsize::new(0));
        let mut exporter = RetryingExporter::new(
            Shared(first.clone()),
            Arc::new(ExportStats::default()),
            FAST,
        )
        .reconnecting(rebuild_to(&second, &built));
        let resource = Resource::builder()
            .with_attribute(KeyValue::new("service.name", "checkout"))
            .build();
        exporter.set_resource(&resource);
        let rt = tokio::runtime::Builder::new_current_thread()
            .build()
            .unwrap();

        assert!(rt.block_on(exporter.export(vec![span("lost")])).is_err());
        assert_eq!(built.load(Ordering::SeqCst), 1);
        assert!(rt.block_on(exporter.export(vec![span("after")])).is_ok());
        exporter.force_flush().unwrap();

        assert_eq!(*second.exported.lock().unwrap(), vec![vec!["after"]]);
        assert_eq!(
            second.resource.lock().unwrap().as_ref(),
            Some(&resource),
            "the new exporter's spans lose service.name"
        );
        assert_eq!(second.flushed.load(Ordering::SeqCst), 1);
        assert_eq!(first.flushed.load(Ordering::SeqCst), 0);
    }

    /// However long it took: an export that had to connect first spends that
    /// time before the request's own timeout starts.
    #[test]
    fn an_export_that_fails_otherwise_keeps_the_exporter() {
        let first = Arc::new(Scripted::new(&[
            (Duration::from_millis(50), Outcome::InternalFailure),
            (FAST, Outcome::Timeout),
            (FAST, Outcome::Ok),
        ]));
        let built = Arc::new(AtomicUsize::new(0));
        let exporter = RetryingExporter::new(
            Shared(first.clone()),
            Arc::new(ExportStats::default()),
            FAST,
        )
        .reconnecting(rebuild_to(&first, &built));
        let rt = tokio::runtime::Builder::new_current_thread()
            .build()
            .unwrap();

        assert!(rt.block_on(exporter.export(vec![span("reset")])).is_err());
        assert!(rt.block_on(exporter.export(vec![span("timeout")])).is_err());
        assert!(rt.block_on(exporter.export(vec![span("after")])).is_ok());
        assert_eq!(built.load(Ordering::SeqCst), 0);
    }

    /// A metric export goes through the same retry and replacement as a span
    /// export, counted on counters of its own.
    #[test]
    fn a_metric_export_is_retried_replaced_and_counted_as_metrics() {
        let first = Arc::new(Scripted::new(&[
            (FAST, Outcome::InternalFailure),
            (FAST, Outcome::Ok),
            (FAST, Outcome::InternalFailure),
            (FAST, Outcome::NoAnswer),
        ]));
        let second = Arc::new(Scripted::new(&[(FAST, Outcome::Ok)]));
        let built = Arc::new(AtomicUsize::new(0));
        let stats = Arc::new(ExportStats::default());
        let rebuild: Rebuild<SharedMetrics> = {
            let (second, built) = (second.clone(), built.clone());
            Box::new(move || {
                built.fetch_add(1, Ordering::SeqCst);
                Ok(SharedMetrics(second.clone()))
            })
        };
        let exporter = RetryingExporter::new(SharedMetrics(first.clone()), stats.clone(), WINDOW)
            .reconnecting(rebuild);
        let rt = tokio::runtime::Builder::new_current_thread()
            .build()
            .unwrap();
        let metrics = ResourceMetrics::default();

        assert!(
            rt.block_on(exporter.export(&metrics)).is_ok(),
            "the retry delivered"
        );
        assert_eq!(first.exported.lock().unwrap().len(), 2);
        assert!(rt.block_on(exporter.export(&metrics)).is_err());
        assert_eq!(built.load(Ordering::SeqCst), 1, "replaced after no answer");
        assert!(rt.block_on(exporter.export(&metrics)).is_ok());
        assert_eq!(*second.exported.lock().unwrap(), vec![vec!["0 scopes"]]);

        assert_eq!(stats.metric_retries.load(Ordering::SeqCst), 2);
        assert_eq!(stats.metric_failures.load(Ordering::SeqCst), 1);
        assert_eq!(counters(&stats), (0, 0, 0), "the span counters stay");

        assert_eq!(exporter.temporality(), Temporality::Delta);
        exporter.force_flush().unwrap();
        exporter
            .shutdown_with_timeout(Duration::from_secs(3))
            .unwrap();
        assert_eq!(second.flushed.load(Ordering::SeqCst), 1);
        assert_eq!(*second.shut_down.lock().unwrap(), [Duration::from_secs(3)]);
    }

    /// A log export goes through the same retry and replacement as a span
    /// export, counted with its records on counters of its own.
    #[test]
    fn log_export_failures_are_counted_apart_from_spans() {
        use opentelemetry::logs::{LogRecord as _, Logger as _, LoggerProvider as _};

        let first = Arc::new(Scripted::new(&[
            (FAST, Outcome::InternalFailure),
            (FAST, Outcome::Ok),
            (FAST, Outcome::InternalFailure),
            (FAST, Outcome::NoAnswer),
        ]));
        let second = Arc::new(Scripted::new(&[(FAST, Outcome::Ok)]));
        let built = Arc::new(AtomicUsize::new(0));
        let stats = Arc::new(ExportStats::default());
        let rebuild: Rebuild<SharedLogs> = {
            let (second, built) = (second.clone(), built.clone());
            Box::new(move || {
                built.fetch_add(1, Ordering::SeqCst);
                Ok(SharedLogs(second.clone()))
            })
        };
        let mut exporter = RetryingExporter::new(SharedLogs(first.clone()), stats.clone(), WINDOW)
            .reconnecting(rebuild);
        let resource = Resource::builder_empty()
            .with_attribute(KeyValue::new("service.name", "logs"))
            .build();
        LogExporter::set_resource(&mut exporter, &resource);
        let rt = tokio::runtime::Builder::new_current_thread()
            .build()
            .unwrap();

        let provider = opentelemetry_sdk::logs::SdkLoggerProvider::builder().build();
        let logger = provider.logger("test");
        let mut a = logger.create_log_record();
        a.set_body("a".into());
        let mut b = logger.create_log_record();
        b.set_body("b".into());
        let scope = InstrumentationScope::builder("test").build();
        let records = [(&a, &scope), (&b, &scope)];
        let export = || rt.block_on(exporter.export(LogBatch::new(&records)));

        assert!(export().is_ok(), "the retry delivered");
        assert_eq!(first.exported.lock().unwrap().len(), 2);
        assert!(export().is_err());
        assert_eq!(built.load(Ordering::SeqCst), 1, "replaced after no answer");
        assert!(export().is_ok());
        assert_eq!(
            *second.exported.lock().unwrap(),
            vec![vec!["a".to_string(), "b".to_string()]]
        );
        assert_eq!(*second.resource.lock().unwrap(), Some(resource));

        let mut out = String::new();
        stats.collect(&mut out);
        for line in [
            "oxphp_otel_log_export_failures_total 1",
            "oxphp_otel_log_export_failed_records_total 2",
            "oxphp_otel_log_export_retries_total 2",
            "oxphp_otel_export_failures_total 0",
            "oxphp_otel_export_failed_spans_total 0",
            "oxphp_otel_export_retries_total 0",
            "oxphp_otel_metric_export_failures_total 0",
        ] {
            assert!(
                out.lines().any(|l| l == line),
                "missing {line:?} in:\n{out}"
            );
        }

        LogExporter::shutdown_with_timeout(&exporter, Duration::from_secs(3)).unwrap();
        assert_eq!(*second.shut_down.lock().unwrap(), [Duration::from_secs(3)]);
    }

    #[test]
    fn only_the_request_timeout_reads_as_no_answer() {
        let failure = |message: &str| OTelSdkError::InternalFailure(message.into());
        assert!(got_no_answer_in_time(&failure(GRPC_NO_ANSWER)));
        assert!(got_no_answer_in_time(&failure(
            "TonicMetricsClient export failed with gRPC code: Cancelled: transport error: \
             Timeout expired"
        )));
        for other in [
            // Connecting ran out of time.
            "TonicTracesClient export failed with gRPC code: Unknown: transport error: \
             deadline has elapsed",
            "TonicTracesClient export failed with gRPC code: Unknown: transport error: \
             connection error: connection reset",
            // The collector's own answer carries only its code.
            "TonicTracesClient export failed with gRPC code: Cancelled",
            "TonicTracesClient export failed with gRPC code: Unavailable",
            "HTTP export failed: network error",
        ] {
            assert!(!got_no_answer_in_time(&failure(other)), "{other}");
        }
        assert!(!got_no_answer_in_time(&OTelSdkError::Timeout(
            Duration::from_secs(1)
        )));
    }

    #[test]
    fn the_counters_render_as_prometheus_counters() {
        let stats = ExportStats::default();
        stats.failures.store(2, Ordering::SeqCst);
        stats.failed_spans.store(7, Ordering::SeqCst);
        stats.retries.store(5, Ordering::SeqCst);
        stats.queue_dropped.store(3, Ordering::SeqCst);
        stats.metric_failures.store(4, Ordering::SeqCst);
        stats.metric_retries.store(6, Ordering::SeqCst);
        let mut out = String::new();
        stats.collect(&mut out);

        for line in [
            "# TYPE oxphp_otel_export_failures_total counter",
            "oxphp_otel_export_failures_total 2",
            "# TYPE oxphp_otel_export_failed_spans_total counter",
            "oxphp_otel_export_failed_spans_total 7",
            "# TYPE oxphp_otel_export_retries_total counter",
            "oxphp_otel_export_retries_total 5",
            "# TYPE oxphp_otel_export_queue_dropped_spans_total counter",
            "oxphp_otel_export_queue_dropped_spans_total 3",
            "# TYPE oxphp_otel_metric_export_failures_total counter",
            "oxphp_otel_metric_export_failures_total 4",
            "# TYPE oxphp_otel_metric_export_retries_total counter",
            "oxphp_otel_metric_export_retries_total 6",
        ] {
            assert!(
                out.lines().any(|l| l == line),
                "missing {line:?} in:\n{out}"
            );
        }
    }

    /// An exporter that says when each export starts and holds it until the
    /// test lets it go.
    #[derive(Debug)]
    struct Held {
        started: Mutex<std::sync::mpsc::Sender<usize>>,
        release: Mutex<std::sync::mpsc::Receiver<()>>,
        exported: Arc<AtomicUsize>,
    }

    impl SpanExporter for Held {
        async fn export(&self, batch: Vec<SpanData>) -> OTelSdkResult {
            let _ = self.started.lock().unwrap().send(batch.len());
            // Returns at once once the test has dropped its sender.
            let _ = self.release.lock().unwrap().recv();
            self.exported.fetch_add(batch.len(), Ordering::SeqCst);
            Ok(())
        }
    }

    /// The batch processor holds a span in export and two in its queue; the
    /// seven ended after them do not fit and are counted, and every span is
    /// either exported or counted.
    #[test]
    fn spans_that_find_the_export_queue_full_are_counted() {
        let (started_tx, started) = std::sync::mpsc::channel();
        let (release, release_rx) = std::sync::mpsc::channel::<()>();
        let exported = Arc::new(AtomicUsize::new(0));
        let stats = Arc::new(ExportStats::default());
        let exporter = Held {
            started: Mutex::new(started_tx),
            release: Mutex::new(release_rx),
            exported: exported.clone(),
        };
        // One span a batch, and no export on the schedule within the test.
        let vars = [("OTEL_BSP_SCHEDULE_DELAY", Some("3600000"))];
        let pipeline = with_env(&vars, || {
            SpanPipeline::batched(
                exporter,
                2,
                1,
                stats.clone(),
                &Resource::builder_empty().build(),
                Default::default(),
            )
        });

        end_span(&pipeline, "in export");
        assert_eq!(
            started.recv_timeout(Duration::from_secs(5)),
            Ok(1),
            "the first span did not reach the exporter"
        );
        for _ in 0..9 {
            end_span(&pipeline, "after");
        }
        assert_eq!(stats.queue_dropped.load(Ordering::SeqCst), 7);

        drop(release);
        pipeline.shutdown().expect("shutdown");
        assert_eq!(exported.load(Ordering::SeqCst), 3);
    }

    /// The spans of each export, and the bytes of their attribute values.
    #[derive(Debug, Clone, Default)]
    struct Exports(Arc<Mutex<Vec<(usize, usize)>>>);

    impl SpanExporter for Exports {
        async fn export(&self, batch: Vec<SpanData>) -> OTelSdkResult {
            let bytes = batch
                .iter()
                .flat_map(|span| &span.attributes)
                .map(|kv| kv.value.as_str().len())
                .sum();
            self.0.lock().unwrap().push((batch.len(), bytes));
            Ok(())
        }
    }

    /// Spans each with a long attribute, such as an SQL statement: a batch of
    /// them is over the 10^6 bytes a request New Relic takes.
    #[test]
    fn a_burst_of_long_spans_goes_out_in_exports_a_collector_takes() {
        let exports = Exports::default();
        let pipeline = SpanPipeline::batched(
            exports.clone(),
            2048,
            512,
            Arc::default(),
            &Resource::builder_empty().build(),
            Default::default(),
        );
        for _ in 0..600 {
            end_span_with(
                &pipeline,
                "long",
                vec![KeyValue::new("db.query.text", "x".repeat(8192))],
            );
        }
        pipeline.shutdown().expect("shutdown");

        let exports = exports.0.lock().unwrap();
        assert_eq!(exports.iter().map(|&(spans, _)| spans).sum::<usize>(), 600);
        for &(spans, bytes) in exports.iter() {
            assert!(
                bytes < 1_000_000,
                "one export of {spans} spans carries {bytes} bytes of attributes"
            );
        }
    }

    #[test]
    fn the_retry_window_is_half_the_timeout_capped_at_a_second() {
        assert_eq!(
            retry_within(Duration::from_secs(10)),
            Duration::from_secs(1)
        );
        assert_eq!(
            retry_within(Duration::from_millis(500)),
            Duration::from_millis(250)
        );
    }

    // ─── End to end: the real OTLP exporters behind the batch processor ───

    /// The two transports `OTEL_EXPORTER_OTLP_PROTOCOL` selects.
    #[derive(Debug, Clone, Copy)]
    enum Protocol {
        Grpc,
        Http,
    }

    impl Protocol {
        const BOTH: [Protocol; 2] = [Protocol::Grpc, Protocol::Http];

        fn name(self) -> &'static str {
            match self {
                Protocol::Grpc => "grpc",
                Protocol::Http => "http/protobuf",
            }
        }

        /// A collector that accepts every export over this transport, and
        /// counts them.
        async fn ok_server(self) -> (SocketAddr, Arc<AtomicUsize>) {
            match self {
                Protocol::Grpc => grpc_ok_server().await,
                Protocol::Http => {
                    let (addr, calls, _) = http_server(200).await;
                    (addr, calls)
                }
            }
        }
    }

    fn header(headers: &http::HeaderMap, name: &str) -> Option<String> {
        headers
            .get(name)
            .and_then(|v| v.to_str().ok())
            .map(str::to_string)
    }

    /// One request the HTTP collector was sent.
    #[derive(Debug)]
    struct Received {
        method: String,
        path: String,
        content_type: String,
        content_encoding: Option<String>,
        headers: http::HeaderMap,
        body: Bytes,
    }

    /// An OTLP/HTTP endpoint that answers every request with `status` and an
    /// empty body, records what it was sent, and counts the requests. The
    /// exporter reads nothing from an answer but its status.
    async fn http_server(status: u16) -> (SocketAddr, Arc<AtomicUsize>, Arc<Mutex<Vec<Received>>>) {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let calls = Arc::new(AtomicUsize::new(0));
        let received = Arc::new(Mutex::new(Vec::new()));
        let (counted, recorded) = (calls.clone(), received.clone());
        tokio::spawn(async move {
            while let Ok((stream, _)) = listener.accept().await {
                let (calls, received) = (counted.clone(), recorded.clone());
                tokio::spawn(async move {
                    let service = service_fn(move |req: hyper::Request<Incoming>| {
                        let (calls, received) = (calls.clone(), received.clone());
                        async move {
                            let method = req.method().to_string();
                            let path = req.uri().path().to_string();
                            let content_type = req
                                .headers()
                                .get("content-type")
                                .and_then(|v| v.to_str().ok())
                                .unwrap_or_default()
                                .to_string();
                            let content_encoding = header(req.headers(), "content-encoding");
                            let headers = req.headers().clone();
                            let body = match req.into_body().collect().await {
                                Ok(collected) => collected.to_bytes(),
                                Err(_) => Bytes::new(),
                            };
                            received.lock().unwrap().push(Received {
                                method,
                                path,
                                content_type,
                                content_encoding,
                                headers,
                                body,
                            });
                            calls.fetch_add(1, Ordering::SeqCst);
                            Ok::<_, Infallible>(
                                hyper::Response::builder()
                                    .status(status)
                                    .header("content-type", "application/x-protobuf")
                                    .body(Empty::<Bytes>::new())
                                    .unwrap(),
                            )
                        }
                    });
                    let _ = hyper::server::conn::http1::Builder::new()
                        .serve_connection(TokioIo::new(stream), service)
                        .await;
                });
            }
        });
        (addr, calls, received)
    }

    /// A gRPC endpoint that answers every unary call with an empty message and
    /// `grpc-status: 0`, and counts the calls. That is all the OTLP trace
    /// exporter reads from a collector's answer.
    async fn grpc_ok_server() -> (SocketAddr, Arc<AtomicUsize>) {
        grpc_server("0").await
    }

    /// Like [`grpc_ok_server`], answering every call with `grpc-status`.
    async fn grpc_server(status: &'static str) -> (SocketAddr, Arc<AtomicUsize>) {
        grpc_server_with(status, Duration::ZERO).await
    }

    /// Like [`grpc_server`], holding every answer back for `delay`.
    async fn grpc_server_with(
        status: &'static str,
        delay: Duration,
    ) -> (SocketAddr, Arc<AtomicUsize>) {
        let (addr, calls, _) = grpc_recording_server(status, delay).await;
        (addr, calls)
    }

    /// How one gRPC call arrived: the `grpc-encoding` it named, and whether
    /// the compressed flag of its message was set.
    #[derive(Debug)]
    struct GrpcReceived {
        encoding: Option<String>,
        compressed: bool,
        headers: http::HeaderMap,
    }

    /// Like [`grpc_server_with`], also recording how each call arrived.
    async fn grpc_recording_server(
        status: &'static str,
        delay: Duration,
    ) -> (SocketAddr, Arc<AtomicUsize>, Arc<Mutex<Vec<GrpcReceived>>>) {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let calls = Arc::new(AtomicUsize::new(0));
        let received = Arc::new(Mutex::new(Vec::new()));
        let (counted, recorded) = (calls.clone(), received.clone());
        tokio::spawn(async move {
            while let Ok((stream, _)) = listener.accept().await {
                let (calls, received) = (counted.clone(), recorded.clone());
                tokio::spawn(async move {
                    let service = service_fn(move |req: hyper::Request<Incoming>| {
                        let (calls, received) = (calls.clone(), received.clone());
                        async move {
                            let encoding = header(req.headers(), "grpc-encoding");
                            let headers = req.headers().clone();
                            let body = match req.into_body().collect().await {
                                Ok(collected) => collected.to_bytes(),
                                Err(_) => Bytes::new(),
                            };
                            // A gRPC message starts with a one-byte compressed
                            // flag and a four-byte length.
                            let compressed = body.first() == Some(&1);
                            received.lock().unwrap().push(GrpcReceived {
                                encoding,
                                compressed,
                                headers,
                            });
                            calls.fetch_add(1, Ordering::SeqCst);
                            tokio::time::sleep(delay).await;
                            let mut trailers = http::HeaderMap::new();
                            trailers.insert("grpc-status", http::HeaderValue::from_static(status));
                            let frames = vec![
                                Ok::<_, Infallible>(Frame::data(Bytes::from_static(&[0; 5]))),
                                Ok(Frame::trailers(trailers)),
                            ];
                            let body = StreamBody::new(tokio_stream::iter(frames));
                            Ok::<_, Infallible>(
                                hyper::Response::builder()
                                    .header("content-type", "application/grpc")
                                    .body(body)
                                    .unwrap(),
                            )
                        }
                    });
                    let _ = hyper::server::conn::http2::Builder::new(TokioExecutor::new())
                        .serve_connection(TokioIo::new(stream), service)
                        .await;
                });
            }
        });
        (addr, calls, received)
    }

    /// A TCP proxy that can lose its connections the way a load balancer or a
    /// NAT loses an idle one, and that keeps what each client sent.
    ///
    /// After [`Proxy::forget`], a connection it accepted earlier is reset (RST)
    /// as soon as the client sends anything on it, and the client learns only
    /// then that it is gone. After [`Proxy::freeze`], a connection it accepted
    /// earlier stays open, and once the proxy has read the next chunk the
    /// client sends on it, it neither reads it nor answers on it any more. The
    /// client is never told: once the proxy's receive buffer is full, the
    /// client's system can send nothing more on it. After [`Proxy::stall`], it
    /// keeps reading what the client sends on a connection it accepted earlier,
    /// and neither passes it on nor answers. Connections accepted afterwards
    /// are forwarded as usual.
    struct Proxy {
        addr: SocketAddr,
        state: Arc<ProxyState>,
    }

    #[derive(Default)]
    struct ProxyState {
        accepted: AtomicUsize,
        forget_before: AtomicUsize,
        freeze_before: AtomicUsize,
        stall_before: AtomicUsize,
        /// What the client sent on each connection, in the order the
        /// connections were accepted.
        sent: Mutex<Vec<Vec<u8>>>,
    }

    impl Proxy {
        async fn start(upstream: SocketAddr) -> Self {
            Self::start_with_recv_buffer(upstream, None).await
        }

        /// Like [`Proxy::start`], with `SO_RCVBUF` of the connections it
        /// accepts set to `size`.
        async fn start_with_recv_buffer(upstream: SocketAddr, size: Option<u32>) -> Self {
            let socket = tokio::net::TcpSocket::new_v4().unwrap();
            if let Some(size) = size {
                // Set on the listener, before any connection, so the window
                // the accepted ones advertise is sized after it.
                socket.set_recv_buffer_size(size).unwrap();
            }
            socket.bind("127.0.0.1:0".parse().unwrap()).unwrap();
            let listener = socket.listen(64).unwrap();
            let addr = listener.local_addr().unwrap();
            let state = Arc::new(ProxyState::default());
            let shared = state.clone();
            tokio::spawn(async move {
                while let Ok((client, _)) = listener.accept().await {
                    let index = shared.accepted.fetch_add(1, Ordering::SeqCst);
                    shared.sent.lock().unwrap().push(Vec::new());
                    tokio::spawn(Self::forward(client, upstream, index, shared.clone()));
                }
            });
            Self { addr, state }
        }

        async fn forward(
            mut client: TcpStream,
            upstream: SocketAddr,
            index: usize,
            state: Arc<ProxyState>,
        ) {
            let Ok(mut server) = TcpStream::connect(upstream).await else {
                return;
            };
            let (mut client_rx, mut client_tx) = client.split();
            let (mut server_rx, mut server_tx) = server.split();
            let mut up = [0u8; 16 * 1024];
            let mut down = [0u8; 16 * 1024];
            loop {
                tokio::select! {
                    read = client_rx.read(&mut up) => {
                        let n = match read {
                            Ok(0) | Err(_) => return,
                            Ok(n) => n,
                        };
                        state.sent.lock().unwrap()[index].extend_from_slice(&up[..n]);
                        if index < state.forget_before.load(Ordering::SeqCst) {
                            // Closing with a zero linger sends RST instead of FIN.
                            let _ = client_rx.as_ref().set_zero_linger();
                            return;
                        }
                        if index < state.freeze_before.load(Ordering::SeqCst) {
                            // Keeps both sockets open, unread, for good.
                            std::future::pending::<()>().await;
                        }
                        if index < state.stall_before.load(Ordering::SeqCst) {
                            continue;
                        }
                        if server_tx.write_all(&up[..n]).await.is_err() {
                            return;
                        }
                    }
                    read = server_rx.read(&mut down) => {
                        let n = match read {
                            Ok(0) | Err(_) => return,
                            Ok(n) => n,
                        };
                        if client_tx.write_all(&down[..n]).await.is_err() {
                            return;
                        }
                    }
                }
            }
        }

        fn forget(&self) {
            let accepted = self.accepted();
            self.state.forget_before.store(accepted, Ordering::SeqCst);
        }

        #[cfg(target_os = "linux")]
        fn freeze(&self) {
            let accepted = self.accepted();
            self.state.freeze_before.store(accepted, Ordering::SeqCst);
        }

        fn stall(&self) {
            let accepted = self.accepted();
            self.state.stall_before.store(accepted, Ordering::SeqCst);
        }

        fn accepted(&self) -> usize {
            self.state.accepted.load(Ordering::SeqCst)
        }

        /// HTTP/2 PING frames the client sent on connection `index`, leaving
        /// out its acknowledgements of the server's own.
        fn pings(&self, index: usize) -> usize {
            // The client connection preface, then frames, each behind a
            // nine-byte header: length (3), type (1), flags (1), stream (4).
            const PREFACE: usize = 24;
            const PING: u8 = 0x6;
            const ACK: u8 = 0x1;
            let sent = self.state.sent.lock().unwrap();
            let bytes = &sent[index];
            let (mut at, mut pings) = (PREFACE, 0);
            while at + 9 <= bytes.len() {
                let len = u32::from_be_bytes([0, bytes[at], bytes[at + 1], bytes[at + 2]]);
                if bytes[at + 3] == PING && bytes[at + 4] & ACK == 0 {
                    pings += 1;
                }
                at += 9 + len as usize;
            }
            pings
        }
    }

    /// A runtime to host the collector, the proxy and the gRPC channel's own
    /// tasks while the batch processor exports from its own thread.
    fn runtime() -> tokio::runtime::Runtime {
        tokio::runtime::Builder::new_multi_thread()
            .worker_threads(2)
            .enable_all()
            .build()
            .unwrap()
    }

    /// Build the plugin's span pipeline exactly as `on_ready` does, exporting
    /// over `protocol` to `endpoint`.
    fn pipeline_for(plugin: &OtelPlugin, protocol: Protocol, endpoint: SocketAddr) -> SpanPipeline {
        pipeline_with(plugin, protocol, &format!("http://{endpoint}"), None)
    }

    /// Like [`pipeline_for`], for any endpoint URL and export timeout.
    fn pipeline_with(
        plugin: &OtelPlugin,
        protocol: Protocol,
        endpoint: &str,
        timeout_ms: Option<&str>,
    ) -> SpanPipeline {
        pipeline_env(
            plugin,
            protocol,
            endpoint,
            &[("OTEL_EXPORTER_OTLP_TIMEOUT", timeout_ms)],
        )
        .expect("pipeline")
    }

    /// Build the pipeline with the exporter variables a test does not name
    /// unset, and `extra` set on top.
    fn pipeline_env(
        plugin: &OtelPlugin,
        protocol: Protocol,
        endpoint: &str,
        extra: &[(&str, Option<&str>)],
    ) -> Result<SpanPipeline, PluginError> {
        let mut vars = vec![
            ("OTEL_EXPORTER_OTLP_PROTOCOL", Some(protocol.name())),
            ("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", None),
            ("OTEL_EXPORTER_OTLP_ENDPOINT", Some(endpoint)),
            ("OTEL_EXPORTER_OTLP_TRACES_ENDPOINT", None),
            ("OTEL_EXPORTER_OTLP_TIMEOUT", None),
            ("OTEL_EXPORTER_OTLP_TRACES_TIMEOUT", None),
            ("OTEL_EXPORTER_OTLP_HEADERS", None),
            ("OTEL_EXPORTER_OTLP_TRACES_HEADERS", None),
            ("OTEL_EXPORTER_OTLP_COMPRESSION", None),
            ("OTEL_EXPORTER_OTLP_TRACES_COMPRESSION", None),
            ("OTEL_EXPORTER_OTLP_INSECURE", None),
            ("OTEL_EXPORTER_OTLP_TRACES_INSECURE", None),
            ("OTEL_TRACES_SAMPLER", Some("always_on")),
        ];
        vars.extend_from_slice(extra);
        with_env(&vars, || {
            plugin.init_pipeline(&PipelineSettings::from_env())
        })
    }

    fn end_span(pipeline: &SpanPipeline, name: &'static str) {
        end_span_with(pipeline, name, Vec::new());
    }

    fn end_span_with(pipeline: &SpanPipeline, name: &'static str, attributes: Vec<KeyValue>) {
        let now = std::time::SystemTime::now();
        pipeline.end(
            &InstrumentationScope::builder("test").build(),
            EndedSpan {
                name: name.into(),
                trace_id: TraceId::from(1),
                span_id: SpanId::from(1),
                parent: None,
                trace_state: Default::default(),
                kind: SpanKind::Internal,
                start_time: now,
                end_time: now,
                attributes,
                events: Vec::new(),
                status: Status::Unset,
            },
        );
    }

    #[test]
    fn an_export_over_http_reaches_the_collector() {
        let rt = runtime();
        let (collector, calls, received) = rt.block_on(http_server(200));
        let _guard = rt.enter();
        let plugin = OtelPlugin::new();
        let pipeline = pipeline_for(&plugin, Protocol::Http, collector);

        // Two exports in a row: the second goes out only if the batch
        // processor's thread survived the first.
        for (n, name) in [(1, "first"), (2, "second")] {
            end_span(&pipeline, name);
            let flushed = pipeline.force_flush();
            assert_eq!(
                calls.load(Ordering::SeqCst),
                n,
                "export {n} never reached the collector (flush: {flushed:?})"
            );
            assert!(flushed.is_ok(), "export {n}: {flushed:?}");
        }
        for (request, name) in received.lock().unwrap().iter().zip(["first", "second"]) {
            assert_eq!(request.method, "POST");
            assert_eq!(
                request.path, "/v1/traces",
                "OTEL_EXPORTER_OTLP_ENDPOINT is a base URL, traces go to v1/traces under it"
            );
            assert_eq!(request.content_type, "application/x-protobuf");
            assert!(
                request
                    .body
                    .windows(name.len())
                    .any(|w| w == name.as_bytes()),
                "span {name} is not in the body of its export"
            );
        }
        assert_eq!(counters(&plugin.export_stats), (0, 0, 0));
        // Shutting down ends the batch processor's thread, which drops the
        // exporter there, and the HTTP client in it joins its own runtime
        // thread as it goes; `shutdown` returns once the processor's thread
        // has ended.
        let shut_down = pipeline.shutdown();
        assert!(shut_down.is_ok(), "{shut_down:?}");
    }

    /// The log pipeline of the plugin, built from the variables as `on_ready`
    /// builds it, exporting to `endpoint` over `protocol`.
    fn log_pipeline_for(
        plugin: &OtelPlugin,
        protocol: Protocol,
        endpoint: SocketAddr,
    ) -> super::super::logs::LogPipeline {
        let endpoint = format!("http://{endpoint}");
        let vars = [
            ("OTEL_LOGS_EXPORTER", Some("otlp")),
            ("OTEL_EXPORTER_OTLP_PROTOCOL", Some(protocol.name())),
            ("OTEL_EXPORTER_OTLP_LOGS_PROTOCOL", None),
            ("OTEL_EXPORTER_OTLP_ENDPOINT", Some(endpoint.as_str())),
            ("OTEL_EXPORTER_OTLP_LOGS_ENDPOINT", None),
            ("OTEL_EXPORTER_OTLP_TIMEOUT", None),
            ("OTEL_EXPORTER_OTLP_LOGS_TIMEOUT", None),
            ("OTEL_EXPORTER_OTLP_HEADERS", None),
            ("OTEL_EXPORTER_OTLP_LOGS_HEADERS", None),
            ("OTEL_EXPORTER_OTLP_COMPRESSION", None),
            ("OTEL_EXPORTER_OTLP_LOGS_COMPRESSION", None),
        ];
        with_env(&vars, || {
            let settings = PipelineSettings::from_env();
            let logs = settings.logs.as_ref().expect("logs on");
            plugin.init_logs(logs, &settings.resource, settings.log_limits)
        })
        .expect("log pipeline built")
    }

    fn php_warning(message: &str) -> crate::plugin::PhpLogEntry<'_> {
        crate::plugin::PhpLogEntry {
            source: crate::plugin::PhpLogSource::EngineError { error_type: 2 },
            message,
            file: Some("/app/a.php"),
            line: Some(1),
            exception_type: None,
            stacktrace: None,
            time: std::time::SystemTime::now(),
            trace: None,
        }
    }

    #[test]
    fn php_logs_reach_the_collector_over_both_transports() {
        for protocol in Protocol::BOTH {
            let rt = runtime();
            let (collector, calls) = rt.block_on(protocol.ok_server());
            let _guard = rt.enter();
            let plugin = OtelPlugin::new();
            let pipeline = log_pipeline_for(&plugin, protocol, collector);

            pipeline.emit(&php_warning("over the wire"));
            let shut_down = pipeline.shutdown();
            assert!(shut_down.is_ok(), "{}: {shut_down:?}", protocol.name());
            assert_eq!(calls.load(Ordering::SeqCst), 1, "{}", protocol.name());
        }
    }

    #[test]
    fn php_logs_over_http_go_to_v1_logs() {
        let rt = runtime();
        let (collector, _, received) = rt.block_on(http_server(200));
        let _guard = rt.enter();
        let plugin = OtelPlugin::new();
        let pipeline = log_pipeline_for(&plugin, Protocol::Http, collector);

        pipeline.emit(&php_warning("on its own path"));
        pipeline.shutdown().expect("shutdown");
        let received = received.lock().unwrap();
        assert_eq!(received.len(), 1);
        assert_eq!(received[0].path, "/v1/logs");
        assert_eq!(received[0].content_type, "application/x-protobuf");
        assert!(
            received[0]
                .body
                .windows(b"on its own path".len())
                .any(|w| w == b"on its own path"),
            "the record is not in the body of its export"
        );
    }

    /// What the collector saw of one export: the encoding it was named with,
    /// and whether its payload was compressed.
    fn received_encoding(
        protocol: Protocol,
        http: &Mutex<Vec<Received>>,
        grpc: &Mutex<Vec<GrpcReceived>>,
        name: &str,
    ) -> (Option<String>, bool) {
        match protocol {
            Protocol::Http => {
                let received = http.lock().unwrap();
                let request = received.last().expect("an HTTP export");
                let body = match request.content_encoding.as_deref() {
                    Some("gzip") => {
                        let mut out = Vec::new();
                        std::io::Read::read_to_end(
                            &mut flate2::read::GzDecoder::new(&request.body[..]),
                            &mut out,
                        )
                        .expect("a gzip body");
                        out
                    }
                    Some("zstd") => zstd::decode_all(&request.body[..]).expect("a zstd body"),
                    _ => request.body.to_vec(),
                };
                assert!(
                    body.windows(name.len()).any(|w| w == name.as_bytes()),
                    "span {name} is not in the decoded body"
                );
                let compressed = request.content_encoding.is_some();
                (request.content_encoding.clone(), compressed)
            }
            Protocol::Grpc => {
                let received = grpc.lock().unwrap();
                let call = received.last().expect("a gRPC export");
                (call.encoding.clone(), call.compressed)
            }
        }
    }

    #[test]
    fn the_compression_variables_pick_the_encoding_and_never_stop_the_export() {
        // (OTEL_EXPORTER_OTLP_TRACES_COMPRESSION, OTEL_EXPORTER_OTLP_COMPRESSION,
        // the encoding the export is sent with)
        let cases: [(Option<&str>, Option<&str>, Option<&str>); 7] = [
            (None, Some("gzip"), Some("gzip")),
            (None, Some("GZIP"), Some("gzip")),
            (None, Some("zstd"), Some("zstd")),
            (None, Some("none"), None),
            (None, Some("brotli"), None),
            (None, Some(""), None),
            (Some("zstd"), Some("gzip"), Some("zstd")),
        ];
        for protocol in Protocol::BOTH {
            for (signal, generic, expected) in cases {
                let what = format!("{protocol:?}, traces {signal:?}, generic {generic:?}");
                let rt = runtime();
                let (collector, calls, http, grpc) = rt.block_on(async {
                    match protocol {
                        Protocol::Http => {
                            let (addr, calls, received) = http_server(200).await;
                            (addr, calls, received, Arc::default())
                        }
                        Protocol::Grpc => {
                            let (addr, calls, received) =
                                grpc_recording_server("0", Duration::ZERO).await;
                            (addr, calls, Arc::default(), received)
                        }
                    }
                });
                let _guard = rt.enter();
                let plugin = OtelPlugin::new();
                let pipeline = pipeline_env(
                    &plugin,
                    protocol,
                    &format!("http://{collector}"),
                    &[
                        ("OTEL_EXPORTER_OTLP_TRACES_COMPRESSION", signal),
                        ("OTEL_EXPORTER_OTLP_COMPRESSION", generic),
                    ],
                )
                .unwrap_or_else(|e| panic!("{what}: the exporter was not built: {e}"));

                end_span(&pipeline, "compressed-span");
                let flushed = pipeline.force_flush();
                assert!(flushed.is_ok(), "{what}: {flushed:?}");
                assert_eq!(calls.load(Ordering::SeqCst), 1, "{what}: no export arrived");
                let (encoding, compressed) =
                    received_encoding(protocol, &http, &grpc, "compressed-span");
                assert_eq!(encoding.as_deref(), expected, "{what}");
                assert_eq!(compressed, expected.is_some(), "{what}");
                let _ = pipeline.shutdown();
            }
        }
    }

    #[test]
    fn a_reset_on_a_stale_connection_is_retried_and_delivered() {
        for protocol in Protocol::BOTH {
            let rt = runtime();
            let (collector, calls) = rt.block_on(protocol.ok_server());
            let proxy = rt.block_on(Proxy::start(collector));
            let _guard = rt.enter();
            let plugin = OtelPlugin::new();
            let pipeline = pipeline_for(&plugin, protocol, proxy.addr);

            end_span(&pipeline, "before");
            let flushed = pipeline.force_flush();
            assert!(flushed.is_ok(), "{protocol:?}: first export: {flushed:?}");
            assert_eq!(
                calls.load(Ordering::SeqCst),
                1,
                "{protocol:?}: first export reached the collector"
            );
            assert_eq!(proxy.accepted(), 1, "{protocol:?}");

            // The connection the exporter holds is now dead on the far side,
            // and the exporter does not know it yet.
            proxy.forget();
            end_span(&pipeline, "after");
            let flushed = pipeline.force_flush();

            let stats = &plugin.export_stats;
            assert_eq!(
                calls.load(Ordering::SeqCst),
                2,
                "{protocol:?}: the batch exported over the forgotten connection never reached \
                 the collector (flush: {flushed:?})"
            );
            assert_eq!(
                stats.retries.load(Ordering::SeqCst),
                1,
                "{protocol:?}: the export over the forgotten connection did not fail — the \
                 scenario did not happen"
            );
            assert_eq!(
                proxy.accepted(),
                2,
                "{protocol:?}: the retry went out on a new connection"
            );
            assert_eq!(stats.failures.load(Ordering::SeqCst), 0, "{protocol:?}");
            assert!(flushed.is_ok(), "{protocol:?}: {flushed:?}");
            let _ = pipeline.shutdown();
        }
    }

    /// A connection whose peer takes an export in and never answers it — the
    /// proxy stands in for a TCP load balancer that keeps the connection on a
    /// collector that hung, and sends new ones elsewhere — costs that one
    /// export: the next goes out on a new connection.
    #[test]
    fn a_connection_whose_peer_never_answers_costs_one_export_and_is_replaced() {
        for protocol in Protocol::BOTH {
            let rt = runtime();
            let (collector, calls) = rt.block_on(protocol.ok_server());
            let proxy = rt.block_on(Proxy::start(collector));
            let _guard = rt.enter();
            let plugin = OtelPlugin::new();
            let endpoint = format!("http://{}", proxy.addr);
            let pipeline = pipeline_with(&plugin, protocol, &endpoint, Some("1000"));

            end_span(&pipeline, "before");
            let flushed = pipeline.force_flush();
            assert!(flushed.is_ok(), "{protocol:?}: first export: {flushed:?}");
            assert_eq!(proxy.accepted(), 1, "{protocol:?}");

            proxy.stall();
            end_span(&pipeline, "lost");
            let flushed = pipeline.force_flush();
            assert!(
                flushed.is_err(),
                "{protocol:?}: an export nobody answered succeeded: {flushed:?}"
            );

            end_span(&pipeline, "after");
            let flushed = pipeline.force_flush();
            assert!(
                flushed.is_ok(),
                "{protocol:?}: the export after the unanswered one did not get through: {flushed:?}"
            );
            assert_eq!(
                proxy.accepted(),
                2,
                "{protocol:?}: the export after the unanswered one went out on a new connection"
            );
            assert_eq!(calls.load(Ordering::SeqCst), 2, "{protocol:?}");
            assert_eq!(
                counters(&plugin.export_stats),
                (1, 1, 0),
                "{protocol:?}: (failures, failed_spans, retries)"
            );
            let _ = pipeline.shutdown();
        }
    }

    /// A collector that answers within the timeout keeps its connection,
    /// however late the answer and whatever it says.
    #[test]
    fn a_collector_that_answers_late_keeps_its_connection() {
        let rt = runtime();
        // Past the retry window, inside the timeout.
        let (collector, calls) = rt.block_on(grpc_server_with("14", Duration::from_millis(600)));
        let proxy = rt.block_on(Proxy::start(collector));
        let _guard = rt.enter();
        let plugin = OtelPlugin::new();
        let endpoint = format!("http://{}", proxy.addr);
        let pipeline = pipeline_with(&plugin, Protocol::Grpc, &endpoint, Some("1000"));

        for name in ["first", "second"] {
            end_span(&pipeline, name);
            let flushed = pipeline.force_flush();
            assert!(flushed.is_err(), "{name}: UNAVAILABLE was taken as success");
        }
        assert_eq!(calls.load(Ordering::SeqCst), 2);
        assert_eq!(
            proxy.accepted(),
            1,
            "an answer that came within the timeout replaced the connection"
        );
        assert_eq!(
            counters(&plugin.export_stats),
            (2, 2, 0),
            "(failures, failed_spans, retries)"
        );
        let _ = pipeline.shutdown();
    }

    /// Collects what a subscriber writes.
    #[derive(Clone, Default)]
    struct Logged(Arc<Mutex<Vec<u8>>>);

    impl std::io::Write for Logged {
        fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
            self.0.lock().unwrap().extend_from_slice(buf);
            Ok(buf.len())
        }

        fn flush(&mut self) -> std::io::Result<()> {
            Ok(())
        }
    }

    impl<'a> tracing_subscriber::fmt::MakeWriter<'a> for Logged {
        type Writer = Logged;

        fn make_writer(&'a self) -> Self::Writer {
            self.clone()
        }
    }

    /// Run `future` on this thread, outside any runtime, as the batch
    /// processor runs an export: the HTTP client blocks the thread it runs on.
    fn block_on<F: std::future::Future>(future: F) -> F::Output {
        let mut future = std::pin::pin!(future);
        let mut cx = std::task::Context::from_waker(std::task::Waker::noop());
        loop {
            if let std::task::Poll::Ready(out) = future.as_mut().poll(&mut cx) {
                return out;
            }
            std::thread::yield_now();
        }
    }

    #[test]
    fn an_http_request_that_gets_no_response_logs_why() {
        // Nothing listens on the port once the listener is gone.
        let refused = std::net::TcpListener::bind("127.0.0.1:0")
            .unwrap()
            .local_addr()
            .unwrap();
        let exporter = OtelPlugin::http_exporter(
            &format!("http://{refused}/v1/traces"),
            Duration::from_secs(2),
            &[],
        )
        .expect("exporter");
        let logged = Logged::default();
        let subscriber = tracing_subscriber::fmt()
            .with_writer(logged.clone())
            .with_ansi(false)
            .finish();

        let result = tracing::subscriber::with_default(subscriber, || {
            block_on(exporter.export(vec![span("refused")]))
        });

        let Err(OTelSdkError::InternalFailure(message)) = result else {
            panic!("an export to a refused port did not fail as expected: {result:?}");
        };
        assert_eq!(
            message, "HTTP export failed: network error",
            "the exporter's own error names a cause after all"
        );
        assert!(collector_did_not_answer(&message));
        let out = String::from_utf8(logged.0.lock().unwrap().clone()).unwrap();
        assert!(
            out.contains("OTLP HTTP request got no response") && out.contains("Connection refused"),
            "the log does not say why: {out}"
        );
    }

    /// An OTLP/HTTP endpoint that answers one request with `answer`, written
    /// as is, and closes the connection.
    fn raw_http_server(answer: Vec<u8>) -> SocketAddr {
        use std::io::{Read, Write};
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        std::thread::spawn(move || {
            let (mut socket, _) = listener.accept().unwrap();
            let _ = socket.read(&mut [0; 64 * 1024]);
            let _ = socket.write_all(&answer);
        });
        addr
    }

    /// What exporting one span to `collector` over OTLP/HTTP returns, and
    /// what it logs.
    fn export_once_over_http(collector: SocketAddr) -> (OTelSdkResult, String) {
        let exporter = OtelPlugin::http_exporter(
            &format!("http://{collector}/v1/traces"),
            Duration::from_secs(5),
            &[],
        )
        .expect("exporter");
        let logged = Logged::default();
        let subscriber = tracing_subscriber::fmt()
            .with_writer(logged.clone())
            .with_ansi(false)
            .finish();
        let result = tracing::subscriber::with_default(subscriber, || {
            block_on(exporter.export(vec![span("one")]))
        });
        let out = String::from_utf8(logged.0.lock().unwrap().clone()).unwrap();
        (result, out)
    }

    #[test]
    fn an_oversized_answer_is_not_logged_as_no_response() {
        // opentelemetry-http's clients stop reading an answer at 4 MiB.
        const BODY: usize = 4 * 1024 * 1024 + 1;
        let mut answer =
            format!("HTTP/1.1 200 OK\r\nContent-Length: {BODY}\r\nConnection: close\r\n\r\n")
                .into_bytes();
        answer.resize(answer.len() + BODY, b'a');

        let (result, out) = export_once_over_http(raw_http_server(answer));

        assert!(
            matches!(&result, Err(OTelSdkError::InternalFailure(m)) if m.contains("4 MiB")),
            "{result:?}"
        );
        assert!(!out.contains("got no response"), "{out}");
    }

    /// The collector answered with its status line, so the export ends as
    /// that status says, and is not retried as one that got no answer.
    #[test]
    fn a_response_that_breaks_off_after_its_status_line_is_the_answer() {
        for (status, exported) in [("200 OK", true), ("503 Service Unavailable", false)] {
            let answer =
                format!("HTTP/1.1 {status}\r\nContent-Length: 100\r\nConnection: close\r\n\r\nabc");

            let (result, out) = export_once_over_http(raw_http_server(answer.into_bytes()));

            assert_eq!(result.is_ok(), exported, "{status}: {result:?}");
            if let Err(OTelSdkError::InternalFailure(message)) = &result {
                assert!(!collector_did_not_answer(message), "{status}: {message}");
            }
            assert!(
                out.contains("OTLP HTTP response broke off after its status line")
                    && !out.contains("got no response"),
                "{status}: {out}"
            );
        }
    }

    /// A collector for `protocol` that records what it was sent: the HTTP
    /// requests, or the gRPC calls.
    #[allow(clippy::type_complexity)]
    fn recording_collector(
        rt: &tokio::runtime::Runtime,
        protocol: Protocol,
    ) -> (
        SocketAddr,
        Arc<AtomicUsize>,
        Arc<Mutex<Vec<Received>>>,
        Arc<Mutex<Vec<GrpcReceived>>>,
    ) {
        rt.block_on(async {
            match protocol {
                Protocol::Http => {
                    let (addr, calls, received) = http_server(200).await;
                    (addr, calls, received, Arc::default())
                }
                Protocol::Grpc => {
                    let (addr, calls, received) = grpc_recording_server("0", Duration::ZERO).await;
                    (addr, calls, Arc::default(), received)
                }
            }
        })
    }

    /// Export one span through a pipeline built with `vars` on top of the
    /// variables [`pipeline_env`] sets, and return how the flush ended.
    fn export_one(
        protocol: Protocol,
        endpoint: &str,
        vars: &[(&str, Option<&str>)],
    ) -> Result<OTelSdkResult, PluginError> {
        let plugin = OtelPlugin::new();
        let pipeline = pipeline_env(&plugin, protocol, endpoint, vars)?;
        end_span(&pipeline, "one");
        let flushed = pipeline.force_flush();
        let _ = pipeline.shutdown();
        Ok(flushed)
    }

    /// Dropping the client does not wait for a name lookup that an export which
    /// timed out left running: the batch processor's thread drops it on exit,
    /// and the shutdown that joins the thread would wait out the resolver.
    /// Needs a resolver that never answers.
    #[cfg(target_os = "linux")]
    #[test]
    #[ignore = "needs a resolver that never answers, such as nameserver 192.0.2.1"]
    fn dropping_the_client_does_not_wait_for_a_name_lookup() {
        let client = LoggingHttpClient::new(Duration::from_millis(500), false).expect("client");
        let request = Request::post("http://otel-collector.invalid:4318/v1/traces")
            .body(Bytes::new())
            .unwrap();
        let sent = client.send(request);

        let error = sent.expect_err("the name resolved");
        assert!(
            error_chain(error.as_ref()).contains("timed out"),
            "the lookup ended before the timeout: {}",
            error_chain(error.as_ref())
        );
        let started = Instant::now();
        drop(client);
        assert!(
            started.elapsed() < Duration::from_millis(500),
            "dropping the client took {:?}",
            started.elapsed()
        );
    }

    /// Ends one span through an OTel plugin exporting over gRPC to `collector`,
    /// then shuts the plugins down as the server does, on `rt`. Returns how
    /// long the shutdown took.
    fn shut_down_after_one_span(rt: &tokio::runtime::Runtime, collector: SocketAddr) -> Duration {
        let endpoint = format!("http://{collector}");
        let vars = [
            ("OTEL_ENABLED", Some("true")),
            ("OTEL_EXPORTER_OTLP_PROTOCOL", Some("grpc")),
            ("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", None),
            ("OTEL_EXPORTER_OTLP_ENDPOINT", Some(endpoint.as_str())),
            ("OTEL_EXPORTER_OTLP_TRACES_ENDPOINT", None),
            ("OTEL_EXPORTER_OTLP_TIMEOUT", None),
            ("OTEL_EXPORTER_OTLP_TRACES_TIMEOUT", None),
            ("OTEL_TRACES_SAMPLER", Some("always_on")),
        ];
        with_env(&vars, || {
            rt.block_on(async {
                let plugin = OtelPlugin::new();
                let spans = Arc::clone(&plugin.spans);
                let mut manager = crate::plugin::PluginManager::new();
                manager.add(Box::new(plugin));
                manager
                    .init_all(&mut crate::events::EventDispatcher::new())
                    .expect("init");
                manager.on_ready_all();
                end_span(spans.get().expect("pipeline built"), "last");

                let started = Instant::now();
                Arc::new(manager).shutdown_all_async().await;
                started.elapsed()
            })
        })
    }

    fn single_threaded_runtime() -> tokio::runtime::Runtime {
        tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap()
    }

    /// On a single-threaded runtime the final export at shutdown goes out over
    /// a gRPC channel whose tasks run on that same thread.
    #[test]
    fn shutdown_flushes_over_grpc_on_a_single_threaded_runtime() {
        let rt = single_threaded_runtime();
        let (collector, calls, _) = rt.block_on(grpc_recording_server("0", Duration::ZERO));

        let took = shut_down_after_one_span(&rt, collector);

        assert_eq!(
            calls.load(Ordering::SeqCst),
            1,
            "the last span was not exported"
        );
        assert!(took < Duration::from_secs(3), "shutdown took {took:?}");
    }

    /// A collector that takes the last export and never answers holds the
    /// shutdown for the batch processor's own limit, 5 seconds, and only once.
    #[test]
    fn a_collector_that_never_answers_holds_shutdown_once() {
        let rt = single_threaded_runtime();
        let (collector, calls, _) =
            rt.block_on(grpc_recording_server("0", Duration::from_secs(60)));

        let took = shut_down_after_one_span(&rt, collector);

        assert_eq!(
            calls.load(Ordering::SeqCst),
            1,
            "the last span was not sent"
        );
        assert!(took < Duration::from_secs(7), "shutdown took {took:?}");
    }

    /// A gRPC endpoint without a scheme is reached without TLS when
    /// `OTEL_EXPORTER_OTLP_INSECURE` says `true`.
    #[test]
    fn a_grpc_endpoint_without_a_scheme_is_reached_as_insecure_says() {
        let rt = runtime();
        let (collector, calls, _, _) = recording_collector(&rt, Protocol::Grpc);
        let _guard = rt.enter();

        let flushed = export_one(
            Protocol::Grpc,
            &collector.to_string(),
            &[("OTEL_EXPORTER_OTLP_INSECURE", Some("true"))],
        )
        .expect("pipeline");

        assert!(flushed.is_ok(), "{flushed:?}");
        assert_eq!(calls.load(Ordering::SeqCst), 1);
    }

    /// The variables for traces choose the transport and the URL over the
    /// general ones, and a blank general endpoint stands for no value.
    #[test]
    fn the_variables_for_traces_pick_the_transport_and_the_url() {
        let dead = std::net::TcpListener::bind("127.0.0.1:0")
            .unwrap()
            .local_addr()
            .unwrap();
        for protocol in Protocol::BOTH {
            let other = match protocol {
                Protocol::Grpc => Protocol::Http,
                Protocol::Http => Protocol::Grpc,
            };
            for general in [format!("http://{dead}"), "  ".to_string()] {
                let what = format!("{protocol:?}, general endpoint {general:?}");
                let rt = runtime();
                let (collector, calls, http, _) = recording_collector(&rt, protocol);
                let _guard = rt.enter();
                let url = match protocol {
                    Protocol::Grpc => format!("http://{collector}"),
                    Protocol::Http => format!("http://{collector}/custom/traces"),
                };

                let flushed = export_one(
                    other,
                    &general,
                    &[
                        ("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", Some(protocol.name())),
                        ("OTEL_EXPORTER_OTLP_TRACES_ENDPOINT", Some(&url)),
                    ],
                )
                .unwrap_or_else(|e| panic!("{what}: {e}"));

                assert!(flushed.is_ok(), "{what}: {flushed:?}");
                assert_eq!(calls.load(Ordering::SeqCst), 1, "{what}");
                if let Protocol::Http = protocol {
                    assert_eq!(
                        http.lock().unwrap()[0].path,
                        "/custom/traces",
                        "{what}: the URL for traces is used as is"
                    );
                }
            }
        }
    }

    /// `http/json` is exported as `http/protobuf`, to the same endpoint. The
    /// exporter would otherwise read the protocol variables again, skip
    /// `http/json`, which it does not support, and refuse to build on the
    /// `grpc` of the general variable.
    #[test]
    fn http_json_is_exported_as_protobuf() {
        let rt = runtime();
        let (collector, calls, http, _) = recording_collector(&rt, Protocol::Http);
        let _guard = rt.enter();

        let flushed = export_one(
            Protocol::Grpc,
            &format!("http://{collector}"),
            &[("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", Some("http/json"))],
        )
        .unwrap_or_else(|e| panic!("{e}"));

        assert!(flushed.is_ok(), "{flushed:?}");
        assert_eq!(calls.load(Ordering::SeqCst), 1);
        let received = http.lock().unwrap();
        assert_eq!(received[0].path, "/v1/traces");
        assert_eq!(received[0].content_type, "application/x-protobuf");
    }

    /// The headers of `OTEL_EXPORTER_OTLP_TRACES_HEADERS` replace those of
    /// `OTEL_EXPORTER_OTLP_HEADERS` unless it is blank, and values are
    /// percent-decoded.
    #[test]
    fn the_headers_come_from_one_variable_percent_decoded() {
        struct Case {
            traces: Option<&'static str>,
            general: &'static str,
            expected: &'static [(&'static str, &'static str)],
            absent: &'static [&'static str],
        }
        let cases = [
            Case {
                traces: None,
                general: "api-key=k%3Dv,x-both=general",
                expected: &[("api-key", "k=v"), ("x-both", "general")],
                absent: &[],
            },
            Case {
                traces: Some("x-both=traces,x-traces=a%20b"),
                general: "x-general=g,x-both=general",
                expected: &[("x-both", "traces"), ("x-traces", "a b")],
                absent: &["x-general"],
            },
            // A variable for traces left blank, as a template leaves it, is
            // unset: the exporter alone would read it as no headers at all.
            Case {
                traces: Some(""),
                general: "x-api-key=k",
                expected: &[("x-api-key", "k")],
                absent: &[],
            },
            Case {
                traces: Some("  "),
                general: "x-api-key=k",
                expected: &[("x-api-key", "k")],
                absent: &[],
            },
            // The exporter reads `%+f` as the byte 0x0f, which no header value
            // may hold, and drops the header.
            Case {
                traces: None,
                general: "x-sign=a%+fb,x-api-key=k",
                expected: &[("x-api-key", "k")],
                absent: &["x-sign"],
            },
        ];
        for protocol in Protocol::BOTH {
            for Case {
                traces,
                general,
                expected,
                absent,
            } in &cases
            {
                let (traces, general) = (*traces, *general);
                let what = format!("{protocol:?}, traces {traces:?}, general {general:?}");
                let headers = sent_headers(protocol, traces, general);
                for (name, value) in expected.iter() {
                    let got: Vec<_> = headers.get_all(*name).iter().collect();
                    assert_eq!(got, [*value], "{what}: {name}");
                }
                for name in absent.iter() {
                    assert!(!headers.contains_key(*name), "{what}: {name} was sent");
                }
            }
        }
    }

    /// `0` is no limit, not a limit no export can meet.
    #[test]
    fn a_zero_timeout_lets_the_export_through() {
        for protocol in Protocol::BOTH {
            let rt = runtime();
            let (collector, calls, _, _) = recording_collector(&rt, protocol);
            let _guard = rt.enter();

            let flushed = export_one(
                protocol,
                &format!("http://{collector}"),
                &[("OTEL_EXPORTER_OTLP_TIMEOUT", Some("0"))],
            )
            .unwrap_or_else(|e| panic!("{protocol:?}: {e}"));

            assert!(flushed.is_ok(), "{protocol:?}: {flushed:?}");
            assert_eq!(calls.load(Ordering::SeqCst), 1, "{protocol:?}");
        }
    }

    /// A blank variable for traces sends what an unset one does, where the
    /// exporter itself reads the general variable: repeated names, names that
    /// differ only in case, values it cannot decode and `-bin` names included.
    #[test]
    fn a_blank_traces_variable_sends_the_general_headers_as_an_unset_one() {
        // Eight names that differ only in case: which of each pair wins is
        // left to hash order unless the last one is made to.
        let cased = ["a", "b", "c", "d", "e", "f", "g", "h"];
        let general = cased
            .iter()
            .map(|n| format!("{n}=1,{}=2,", n.to_ascii_uppercase()))
            .collect::<String>()
            + "x-r=1,x-r=2,p=a%2541b,q=%zz,k = v%20w ,s=%E2%82%AC,t=,=u,v=w=x,x-bin=AQ==";
        let names = cased
            .iter()
            .chain(&["x-r", "p", "q", "k", "s", "t", "v", "x-bin"]);
        for protocol in Protocol::BOTH {
            let unset = sent_headers(protocol, None, &general);
            let values = |headers: &http::HeaderMap, name: &str| -> Vec<String> {
                headers
                    .get_all(name)
                    .iter()
                    .map(|v| String::from_utf8_lossy(v.as_bytes()).into_owned())
                    .collect()
            };
            assert_eq!(values(&unset, "p"), ["a%41b"], "{protocol:?}");
            assert_eq!(values(&unset, "k"), ["v w"], "{protocol:?}");
            assert!(!values(&unset, "x-r").is_empty(), "{protocol:?}");
            for blank in ["", "  "] {
                let sent = sent_headers(protocol, Some(blank), &general);
                for name in names.clone() {
                    assert_eq!(
                        values(&sent, name),
                        values(&unset, name),
                        "{protocol:?}, traces {blank:?}: {name}"
                    );
                }
            }
        }
    }

    /// The headers a collector receives with one export, with the header
    /// variables set to `traces` and `general`.
    fn sent_headers(protocol: Protocol, traces: Option<&str>, general: &str) -> http::HeaderMap {
        let what = format!("{protocol:?}, traces {traces:?}, general {general:?}");
        let rt = runtime();
        let (collector, calls, http, grpc) = recording_collector(&rt, protocol);
        let _guard = rt.enter();

        let flushed = export_one(
            protocol,
            &format!("http://{collector}"),
            &[
                ("OTEL_EXPORTER_OTLP_TRACES_HEADERS", traces),
                ("OTEL_EXPORTER_OTLP_HEADERS", Some(general)),
            ],
        )
        .unwrap_or_else(|e| panic!("{what}: {e}"));

        assert!(flushed.is_ok(), "{what}: {flushed:?}");
        assert_eq!(calls.load(Ordering::SeqCst), 1, "{what}");
        match protocol {
            Protocol::Http => http.lock().unwrap()[0].headers.clone(),
            Protocol::Grpc => grpc.lock().unwrap()[0].headers.clone(),
        }
    }

    /// reqwest names the URL in its error, and a collector's credentials can
    /// travel in it.
    #[test]
    fn the_no_response_line_hides_the_credentials_in_the_url() {
        let refused = std::net::TcpListener::bind("127.0.0.1:0")
            .unwrap()
            .local_addr()
            .unwrap();
        for (url, shown) in [
            (
                format!("http://user:secret1@{refused}/v1/traces?token=secret2"),
                format!("http://***@{refused}/v1/traces?***"),
            ),
            // A password with an unencoded `/` in it: the URL names the host
            // and port before it.
            (
                format!("http://{refused}/secret1@collector/v1/traces"),
                "http://***@collector/v1/traces".to_string(),
            ),
            // Shown, it would have no host.
            (
                format!("http://{refused}/secret1@:1/v1/traces"),
                "http://***/".to_string(),
            ),
        ] {
            let exporter =
                OtelPlugin::http_exporter(&url, Duration::from_secs(2), &[]).expect("exporter");
            let logged = Logged::default();
            let subscriber = tracing_subscriber::fmt()
                .with_writer(logged.clone())
                .with_ansi(false)
                .finish();

            let result = tracing::subscriber::with_default(subscriber, || {
                block_on(exporter.export(vec![span("refused")]))
            });

            assert!(result.is_err(), "{url}: {result:?}");
            let out = String::from_utf8(logged.0.lock().unwrap().clone()).unwrap();
            assert!(out.contains("OTLP HTTP request got no response"), "{out}");
            assert!(out.contains(&shown), "{url}: {out}");
            assert!(!out.contains("secret"), "{url}: {out}");
        }
    }

    /// The server builds its exporter from inside its async main, where
    /// building reqwest's blocking client panics.
    #[test]
    fn the_http_exporter_builds_inside_the_async_runtime() {
        let built = runtime().block_on(async {
            OtelPlugin::http_exporter(
                "http://127.0.0.1:4318/v1/traces",
                Duration::from_secs(1),
                &[],
            )
            .map(drop)
        });
        assert!(built.is_ok(), "{built:?}");
    }

    /// Set in the copy of the test binary that runs with no CA certificates.
    #[cfg(target_os = "linux")]
    const NO_CA_CERTIFICATES_CHILD: &str = "OXPHP_TEST_OTLP_HTTP_NO_CA_CERTIFICATES_CHILD";

    /// With no CA certificates on the host, spans still reach an `http://`
    /// collector, and an `https://` endpoint fails naming the cause. When
    /// `SSL_CERT_FILE` or `SSL_CERT_DIR` is set, rustls-native-certs 0.8.3
    /// loads certificates from there alone, so a copy of the test binary runs
    /// with both pointing nowhere: the tests next to this one keep theirs.
    #[cfg(target_os = "linux")]
    #[test]
    fn otlp_http_exports_without_ca_certificates_to_an_http_endpoint() {
        if std::env::var_os(NO_CA_CERTIFICATES_CHILD).is_none() {
            let out = std::process::Command::new(std::env::current_exe().unwrap())
                .args([
                    "--exact",
                    "plugins::ox_otel::export::tests::otlp_http_exports_without_ca_certificates_to_an_http_endpoint",
                    "--nocapture",
                ])
                .env(NO_CA_CERTIFICATES_CHILD, "1")
                .env("SSL_CERT_FILE", "/nonexistent")
                .env("SSL_CERT_DIR", "/nonexistent")
                .output()
                .unwrap();
            let stdout = String::from_utf8_lossy(&out.stdout);
            let stderr = String::from_utf8_lossy(&out.stderr);
            assert!(out.status.success(), "{stdout}\n{stderr}");
            // A name that matches no test passes as well.
            assert!(stdout.contains("1 passed"), "{stdout}");
            return;
        }

        let rt = runtime();
        let (collector, calls, _, _) = recording_collector(&rt, Protocol::Http);
        let _guard = rt.enter();
        let flushed =
            export_one(Protocol::Http, &format!("http://{collector}"), &[]).expect("pipeline");
        assert!(flushed.is_ok(), "{flushed:?}");
        assert_eq!(calls.load(Ordering::SeqCst), 1, "the span was not exported");

        let built = OtelPlugin::http_exporter(
            "https://127.0.0.1:4318/v1/traces",
            Duration::from_secs(1),
            &[],
        )
        .map(drop);
        let Err(PluginError::Config(message)) = built else {
            panic!("an https:// exporter built with no CA certificates: {built:?}");
        };
        assert!(
            message.contains("No CA certificates were loaded from the system"),
            "{message}"
        );
    }

    #[test]
    fn only_an_error_without_a_response_counts_as_no_answer() {
        let grpc = "TonicTracesClient export failed with gRPC code: ";
        // The first five as opentelemetry-otlp 0.33 and tonic 0.14 word them.
        for (error, no_answer) in [
            (
                "Unknown: transport error: connection error: connection reset",
                true,
            ),
            (
                "Unavailable: transport error: tcp connect error: Connection refused",
                true,
            ),
            ("Unknown: transport error: deadline has elapsed", true),
            ("Unauthenticated", false),
            ("Unavailable", false),
            // A response that broke off after its headers.
            (
                "Internal: error reading a body from connection: stream error",
                false,
            ),
        ] {
            assert_eq!(
                collector_did_not_answer(&format!("{grpc}{error}")),
                no_answer,
                "{error}"
            );
        }
        for (error, no_answer) in [
            ("HTTP export failed: network error", true),
            ("HTTP export failed with status code: 503", false),
            ("response body exceeded maximum allowed 4 MiB limit", false),
        ] {
            assert_eq!(collector_did_not_answer(error), no_answer, "{error}");
        }
    }

    /// Span limits come from the same `OTEL_SPAN_*_COUNT_LIMIT` variables
    /// the SDK's own tracer reads.
    #[test]
    fn the_span_attribute_count_limit_is_read_from_the_environment() {
        let rt = runtime();
        let (collector, _, received) = rt.block_on(http_server(200));
        let _guard = rt.enter();
        let plugin = OtelPlugin::new();
        let pipeline = pipeline_env(
            &plugin,
            Protocol::Http,
            &format!("http://{collector}"),
            &[("OTEL_SPAN_ATTRIBUTE_COUNT_LIMIT", Some("1"))],
        )
        .expect("pipeline");

        end_span_with(
            &pipeline,
            "limited",
            vec![
                KeyValue::new("limit.kept", "a"),
                KeyValue::new("limit.dropped", "b"),
            ],
        );
        let flushed = pipeline.force_flush();

        assert!(flushed.is_ok(), "{flushed:?}");
        let received = received.lock().unwrap();
        let body = &received.last().expect("an export").body;
        let has = |key: &[u8]| body.windows(key.len()).any(|w| w == key);
        assert!(has(b"limit.kept") && !has(b"limit.dropped"));
    }

    #[test]
    fn an_error_status_from_the_collector_is_not_retried() {
        // UNAUTHENTICATED, as for a wrong API key, which the OTLP specification
        // forbids retrying, and UNAVAILABLE, which it allows, after the delay
        // the collector asks for when it names one — a delay the exporter's
        // error does not carry.
        for status in ["16", "14"] {
            let rt = runtime();
            let (collector, calls) = rt.block_on(grpc_server(status));
            let _guard = rt.enter();
            let plugin = OtelPlugin::new();
            let pipeline = pipeline_for(&plugin, Protocol::Grpc, collector);

            end_span(&pipeline, "rejected");
            let flushed = pipeline.force_flush();

            assert!(flushed.is_err(), "grpc-status {status}: {flushed:?}");
            assert_eq!(
                calls.load(Ordering::SeqCst),
                1,
                "the collector answered grpc-status {status} and was sent the batch again"
            );
            assert_eq!(
                counters(&plugin.export_stats),
                (1, 1, 0),
                "grpc-status {status}: (failures, failed_spans, retries)"
            );
            let _ = pipeline.shutdown();
        }
    }

    /// A gRPC endpoint that answers every call with its headers and part of
    /// a message, then breaks off: it resets the call or, with `close`, drops
    /// the connection. Counts the calls.
    async fn grpc_server_cut_after_headers(close: bool) -> (SocketAddr, Arc<AtomicUsize>) {
        // How long after the first part of the answer it breaks off: long
        // enough for the headers to be on the wire. A reset sent while they
        // are still queued drops them unsent (h2 0.4.17 `send_reset`), and the
        // call then got no answer at all.
        const SENT: Duration = Duration::from_millis(100);
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let calls = Arc::new(AtomicUsize::new(0));
        let counted = calls.clone();
        tokio::spawn(async move {
            while let Ok((stream, _)) = listener.accept().await {
                let calls = counted.clone();
                let cut = Arc::new(tokio::sync::Notify::new());
                let cutting = cut.clone();
                tokio::spawn(async move {
                    let service = service_fn(move |req: hyper::Request<Incoming>| {
                        let (calls, cut) = (calls.clone(), cutting.clone());
                        async move {
                            let _ = req.into_body().collect().await;
                            calls.fetch_add(1, Ordering::SeqCst);
                            // The five-byte prefix of a nine-byte message,
                            // and one byte of it.
                            let part = futures_util::stream::iter([Ok::<_, std::io::Error>(
                                Frame::data(Bytes::from_static(&[0, 0, 0, 0, 9, 1])),
                            )]);
                            let rest = futures_util::stream::once(async move {
                                tokio::time::sleep(SENT).await;
                                if close {
                                    cut.notify_one();
                                    std::future::pending::<()>().await;
                                }
                                Err(std::io::Error::other("cut"))
                            });
                            let body = StreamBody::new(futures_util::StreamExt::chain(part, rest));
                            Ok::<_, Infallible>(
                                hyper::Response::builder()
                                    .header("content-type", "application/grpc")
                                    .body(body)
                                    .unwrap(),
                            )
                        }
                    });
                    let connection = hyper::server::conn::http2::Builder::new(TokioExecutor::new())
                        .serve_connection(TokioIo::new(stream), service);
                    tokio::select! {
                        _ = connection => {}
                        _ = cut.notified() => {}
                    }
                });
            }
        });
        (addr, calls)
    }

    /// An answer that broke off after its headers is one the collector may
    /// have acted on, so it is not sent again.
    #[test]
    fn a_grpc_answer_that_breaks_off_after_its_headers_is_not_retried() {
        for close in [false, true] {
            let rt = runtime();
            let (collector, calls) = rt.block_on(grpc_server_cut_after_headers(close));
            let _guard = rt.enter();
            let plugin = OtelPlugin::new();
            let pipeline = pipeline_for(&plugin, Protocol::Grpc, collector);

            end_span(&pipeline, "cut");
            let started = Instant::now();
            let flushed = pipeline.force_flush();

            // The default export timeout of 10 s leaves a window of a second.
            assert!(
                started.elapsed() < RETRY_WITHIN_MAX,
                "close {close}: the export failed outside the retry window, so the test \
                 proves nothing: {flushed:?}"
            );
            let Err(OTelSdkError::InternalFailure(message)) = &flushed else {
                panic!("close {close}: {flushed:?}");
            };
            assert!(
                message.contains("error reading a body from connection"),
                "close {close}: the answer did not break off after its headers: {message}"
            );
            assert_eq!(
                calls.load(Ordering::SeqCst),
                1,
                "close {close}: the collector's answer broke off and it was sent the batch \
                 again: {message}"
            );
            assert_eq!(
                counters(&plugin.export_stats),
                (1, 1, 0),
                "close {close}: (failures, failed_spans, retries): {message}"
            );
            let _ = pipeline.shutdown();
        }
    }

    #[test]
    fn an_error_status_over_http_is_not_retried() {
        // 401, as for a wrong API key, which the OTLP specification forbids
        // retrying, and 429 and 503, which it allows, after the delay a
        // `Retry-After` header asks for — a header the exporter's error does
        // not carry.
        for status in [401, 429, 503] {
            let rt = runtime();
            let (collector, calls, _) = rt.block_on(http_server(status));
            let _guard = rt.enter();
            let plugin = OtelPlugin::new();
            let pipeline = pipeline_for(&plugin, Protocol::Http, collector);

            end_span(&pipeline, "rejected");
            let flushed = pipeline.force_flush();

            assert!(flushed.is_err(), "HTTP {status}: {flushed:?}");
            assert_eq!(
                calls.load(Ordering::SeqCst),
                1,
                "the collector answered HTTP {status} and was sent the batch again"
            );
            assert_eq!(
                counters(&plugin.export_stats),
                (1, 1, 0),
                "HTTP {status}: (failures, failed_spans, retries)"
            );
            let _ = pipeline.shutdown();
        }
    }

    #[test]
    fn an_export_that_fails_twice_is_counted_with_its_spans() {
        for protocol in Protocol::BOTH {
            let rt = runtime();
            // A collector that resets every connection it accepts. It keeps the
            // port, so no other test can take it while this one runs.
            let collector = rt.block_on(async {
                let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
                let addr = listener.local_addr().unwrap();
                tokio::spawn(async move {
                    while let Ok((stream, _)) = listener.accept().await {
                        let _ = stream.set_zero_linger();
                    }
                });
                addr
            });
            let _guard = rt.enter();
            let plugin = OtelPlugin::new();
            let pipeline = pipeline_for(&plugin, protocol, collector);

            end_span(&pipeline, "one");
            end_span(&pipeline, "two");
            let flushed = pipeline.force_flush();

            assert!(
                flushed.is_err(),
                "{protocol:?}: the SDK still sees the lost batch as an error"
            );
            assert_eq!(
                counters(&plugin.export_stats),
                (1, 2, 1),
                "{protocol:?}: (failures, failed_spans, retries)"
            );
            let _ = pipeline.shutdown();
        }
    }

    // ─── The channel: connecting, and noticing a connection is gone ──────

    /// Whether `error` comes, at any depth, from an I/O operation that timed out.
    fn timed_out(error: &(dyn std::error::Error + 'static)) -> bool {
        let mut cause = Some(error);
        while let Some(error) = cause {
            if error
                .downcast_ref::<std::io::Error>()
                .is_some_and(|e| e.kind() == std::io::ErrorKind::TimedOut)
            {
                return true;
            }
            cause = error.source();
        }
        false
    }

    #[test]
    fn a_connect_that_never_completes_fails_at_the_export_timeout() {
        let rt = runtime();
        // The kernel accepts the connection and nothing ever answers on it, so
        // the TLS handshake waits for a reply that does not come: a collector
        // whose process hangs, or whose accept queue is full, looks like this.
        let silent = rt.block_on(async {
            let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
            let addr = listener.local_addr().unwrap();
            tokio::spawn(async move {
                let mut held = Vec::new();
                while let Ok((stream, _)) = listener.accept().await {
                    held.push(stream);
                }
            });
            addr
        });
        let timeout = Duration::from_secs(1);
        let mut channel = {
            let _guard = rt.enter();
            // No trust roots: the handshake never gets as far as a certificate.
            grpc_channel(
                format!("https://{silent}"),
                timeout,
                Some(ClientTlsConfig::new()),
            )
            .unwrap()
        };

        let started = Instant::now();
        let answer = rt.block_on(async {
            use tonic::codegen::Service as _;
            let request = http::Request::builder()
                .uri(format!(
                    "https://{silent}/opentelemetry.proto.collector.trace.v1.TraceService/Export"
                ))
                .body(tonic::body::Body::empty())
                .unwrap();
            tokio::time::timeout(timeout * 3, async {
                std::future::poll_fn(|cx| channel.poll_ready(cx)).await?;
                channel.call(request).await
            })
            .await
        });
        let took = started.elapsed();

        let error = answer
            .unwrap_or_else(|_| {
                panic!(
                    "the connect was still waiting after {:?}, three times the export timeout",
                    timeout * 3
                )
            })
            .expect_err("a collector that never answers answered");
        assert!(
            took >= timeout.mul_f64(0.9) && took <= timeout + Duration::from_millis(500),
            "the connect gave up after {took:?}, not at the export timeout of {timeout:?}: {error:?}"
        );
        assert!(
            timed_out(&error),
            "the connect failed for another reason than its timeout: {error:?}"
        );
    }

    /// The runtime, dropped at exit, does not wait for a name lookup the gRPC
    /// channel started and no resolver answers.
    #[test]
    #[ignore = "needs a resolver that never answers, such as nameserver 192.0.2.1"]
    fn dropping_the_runtime_does_not_wait_for_a_name_lookup_of_the_channel() {
        let rt = runtime();
        let timeout = Duration::from_millis(500);
        let endpoint = "http://otel-collector.invalid:4317";
        let mut channel = {
            let _guard = rt.enter();
            grpc_channel(endpoint.into(), timeout, None).unwrap()
        };

        let answer = rt.block_on(async {
            use tonic::codegen::Service as _;
            let request = http::Request::builder()
                .uri(format!(
                    "{endpoint}/opentelemetry.proto.collector.trace.v1.TraceService/Export"
                ))
                .body(tonic::body::Body::empty())
                .unwrap();
            tokio::time::timeout(timeout * 3, async {
                std::future::poll_fn(|cx| channel.poll_ready(cx)).await?;
                channel.call(request).await
            })
            .await
        });
        let error = answer
            .expect("the connect outlived three times its timeout")
            .expect_err("the name resolved");
        assert!(
            timed_out(&error),
            "the lookup ended before the timeout: {error:?}"
        );

        let started = Instant::now();
        drop(channel);
        drop(rt);
        assert!(
            started.elapsed() < Duration::from_millis(500),
            "dropping the runtime took {:?}",
            started.elapsed()
        );
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn a_connection_that_stops_taking_data_costs_one_export_and_is_replaced() {
        let rt = runtime();
        let (collector, calls) = rt.block_on(grpc_ok_server());
        // Small enough for one large export to fill it.
        let proxy = rt.block_on(Proxy::start_with_recv_buffer(collector, Some(4096)));
        let _guard = rt.enter();
        let plugin = OtelPlugin::new();
        let timeout = Duration::from_secs(2);
        let pipeline = pipeline_with(
            &plugin,
            Protocol::Grpc,
            &format!("http://{}", proxy.addr),
            Some("2000"),
        );

        end_span(&pipeline, "before");
        pipeline.force_flush().expect("first export");
        assert_eq!(proxy.accepted(), 1);

        // From here on the far side of the exporter's connection takes nothing
        // in and answers nothing, and nothing tells the exporter so: most of
        // the next export stays in its socket, unsent.
        proxy.freeze();
        end_span_with(
            &pipeline,
            "lost",
            vec![KeyValue::new("padding", "x".repeat(512 * 1024))],
        );
        let flushed = pipeline.force_flush();
        assert!(
            flushed.is_err(),
            "an export over a connection that takes nothing succeeded: {flushed:?}"
        );

        // By now the export's bytes have waited longer than the export timeout
        // to go out.
        std::thread::sleep(timeout);
        end_span(&pipeline, "after");
        let flushed = pipeline.force_flush();
        assert!(
            flushed.is_ok(),
            "the export after the lost one did not get through: {flushed:?}"
        );
        assert_eq!(
            proxy.accepted(),
            2,
            "the export after the lost one went out on a new connection"
        );
        assert_eq!(calls.load(Ordering::SeqCst), 2);
        assert_eq!(
            counters(&plugin.export_stats),
            (1, 1, 0),
            "(failures, failed_spans, retries)"
        );
        let _ = pipeline.shutdown();
    }

    #[test]
    fn the_channel_never_pings_the_collector() {
        let rt = runtime();
        // Answers inside the export timeout, after more than half of it.
        let (collector, calls) = rt.block_on(grpc_server_with("0", Duration::from_millis(1500)));
        let proxy = rt.block_on(Proxy::start(collector));
        let _guard = rt.enter();
        let plugin = OtelPlugin::new();
        let pipeline = pipeline_with(
            &plugin,
            Protocol::Grpc,
            &format!("http://{}", proxy.addr),
            Some("2000"),
        );

        end_span(&pipeline, "first");
        pipeline
            .force_flush()
            .expect("a collector that answers inside the export timeout");
        // Quiet for more than half the export timeout before the next export.
        std::thread::sleep(Duration::from_millis(1500));
        end_span(&pipeline, "second");
        let flushed = pipeline.force_flush();

        assert!(flushed.is_ok(), "{flushed:?}");
        // grpc-go, the gRPC server of the OpenTelemetry Collector, counts the
        // pings of a connection across its calls; see `grpc_channel`.
        assert_eq!(proxy.pings(0), 0, "the exporter pinged the collector");
        assert_eq!(proxy.accepted(), 1);
        assert_eq!(calls.load(Ordering::SeqCst), 2);
        assert_eq!(
            counters(&plugin.export_stats),
            (0, 0, 0),
            "(failures, failed_spans, retries)"
        );
        let _ = pipeline.shutdown();
    }

    /// One integer socket option of `fd`.
    #[cfg(any(target_os = "linux", target_os = "macos"))]
    fn sockopt(fd: std::os::fd::RawFd, level: libc::c_int, name: libc::c_int) -> libc::c_int {
        let mut value: libc::c_int = 0;
        let mut len = std::mem::size_of::<libc::c_int>() as libc::socklen_t;
        // SAFETY: `fd` is a socket the caller keeps open for the duration of
        // the call, and `value` and `len` describe a buffer of `len` bytes.
        let rc = unsafe {
            libc::getsockopt(
                fd,
                level,
                name,
                (&mut value as *mut libc::c_int).cast(),
                &mut len,
            )
        };
        assert_eq!(
            rc,
            0,
            "getsockopt({level}, {name}): {}",
            std::io::Error::last_os_error()
        );
        value
    }

    #[cfg(any(target_os = "linux", target_os = "macos"))]
    #[test]
    fn the_channel_socket_carries_its_options() {
        use std::os::fd::AsRawFd;
        use tonic::codegen::Service as _;

        runtime().block_on(async {
            let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
            let addr = listener.local_addr().unwrap();
            let mut connector = grpc_connector(Duration::from_secs(10));
            std::future::poll_fn(|cx| connector.poll_ready(cx))
                .await
                .unwrap();
            let io = connector
                .call(format!("http://{addr}").parse().unwrap())
                .await
                .unwrap();
            let stream = io.inner();
            let fd = stream.as_raw_fd();

            assert!(stream.nodelay().unwrap(), "TCP_NODELAY");
            assert_ne!(
                sockopt(fd, libc::SOL_SOCKET, libc::SO_KEEPALIVE),
                0,
                "SO_KEEPALIVE"
            );
            #[cfg(target_os = "linux")]
            let idle = libc::TCP_KEEPIDLE;
            #[cfg(target_os = "macos")]
            let idle = libc::TCP_KEEPALIVE;
            assert_eq!(sockopt(fd, libc::IPPROTO_TCP, idle), 30, "keepalive idle");
            assert_eq!(
                sockopt(fd, libc::IPPROTO_TCP, libc::TCP_KEEPINTVL),
                10,
                "keepalive interval"
            );
            assert_eq!(
                sockopt(fd, libc::IPPROTO_TCP, libc::TCP_KEEPCNT),
                3,
                "keepalive probes"
            );
            #[cfg(target_os = "linux")]
            assert_eq!(
                sockopt(fd, libc::IPPROTO_TCP, libc::TCP_USER_TIMEOUT),
                10_000,
                "TCP_USER_TIMEOUT, in milliseconds"
            );
        });
    }

    /// With a timeout of `0` the socket keeps the system's `TCP_USER_TIMEOUT`,
    /// so keepalive still closes a connection whose peer is gone.
    #[cfg(target_os = "linux")]
    #[test]
    fn no_timeout_leaves_the_socket_to_the_system() {
        use std::os::fd::AsRawFd;
        use tonic::codegen::Service as _;

        let vars = [
            ("OTEL_EXPORTER_OTLP_TIMEOUT", Some("0")),
            ("OTEL_EXPORTER_OTLP_TRACES_TIMEOUT", None),
        ];
        let timeout = with_env(&vars, || {
            super::super::settings::ExportSettings::from_env(super::super::settings::Signal::Traces)
                .timeout
        });
        runtime().block_on(async {
            let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
            let addr = listener.local_addr().unwrap();
            let mut connector = grpc_connector(timeout);
            std::future::poll_fn(|cx| connector.poll_ready(cx))
                .await
                .unwrap();
            let io = connector
                .call(format!("http://{addr}").parse().unwrap())
                .await
                .unwrap();

            assert_eq!(
                sockopt(
                    io.inner().as_raw_fd(),
                    libc::IPPROTO_TCP,
                    libc::TCP_USER_TIMEOUT
                ),
                0,
            );
        });
    }

    #[test]
    fn a_unix_socket_endpoint_is_refused_at_startup() {
        let rt = runtime();
        let _guard = rt.enter();
        let vars = [
            ("OTEL_EXPORTER_OTLP_PROTOCOL", Some("grpc")),
            (
                "OTEL_EXPORTER_OTLP_ENDPOINT",
                Some("unix:/run/collector.sock"),
            ),
            ("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", None),
            ("OTEL_EXPORTER_OTLP_TRACES_ENDPOINT", None),
        ];
        let built = with_env(&vars, || {
            OtelPlugin::new().init_pipeline(&PipelineSettings::from_env())
        });

        let Err(PluginError::Config(message)) = built else {
            panic!("a unix: endpoint built an exporter, which sends to no socket");
        };
        assert!(
            message.contains("unix:/run/collector.sock"),
            "the error does not name the endpoint: {message}"
        );
    }

    #[test]
    fn an_endpoint_refused_at_startup_is_named_without_its_credentials() {
        for (protocol, shown) in [
            (Protocol::Grpc, "http://***@collector :4317/?***"),
            (Protocol::Http, "http://***@collector :4317/v1/traces?***"),
        ] {
            let rt = runtime();
            let _guard = rt.enter();

            let built = pipeline_env(
                &OtelPlugin::new(),
                protocol,
                "http://user:secret1@collector :4317/?token=secret2",
                &[],
            );

            let Err(PluginError::Config(message)) = built else {
                panic!("{protocol:?}: an endpoint with a space in its host built an exporter");
            };
            assert!(message.contains(shown), "{protocol:?}: {message}");
            assert!(!message.contains("secret"), "{protocol:?}: {message}");
        }
    }
}
