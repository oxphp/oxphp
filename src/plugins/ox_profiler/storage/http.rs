//! HTTP push for captured profiles. Single PROFILER_EXPORT_URL +
//! PROFILER_EXPORT_FORMAT. Shared reqwest::Client (rustls-tls).
//! Bearer auth via PROFILER_EXPORT_AUTH_TOKEN. Up to 3 attempts, 100 ms
//! and then 200 ms apart (±20% jitter), 5-second wallclock cap, for a
//! network error or a status that may pass on its own.

use std::fmt::Write as _;
use std::sync::Arc;
use std::time::{Duration, Instant};

use bytes::Bytes;
use rand::RngExt;

use crate::profiling::SpanTree;

use super::disk::OutputFormat;
use super::RunMeta;

const RETRY_BACKOFFS: [Duration; 3] = [
    Duration::from_millis(100),
    Duration::from_millis(200),
    Duration::from_millis(400),
];
const TOTAL_TIMEOUT: Duration = Duration::from_secs(5);

pub struct HttpPusher {
    pub url: String,
    pub format: OutputFormat,
    pub auth_token: Option<String>,
    client: reqwest::Client,
    metrics: Arc<super::StorageMetrics>,
}

impl HttpPusher {
    /// Build a pusher with a long-lived shared `reqwest::Client`. The error
    /// is the build error with every cause under it.
    ///
    /// For a URL that is not `https://`, a host with no CA certificates gets a
    /// client that trusts none: on Linux reqwest 0.13.3 builds no client there
    /// at all (rustls-platform-verifier 0.7.0). Only then: a receiver behind an
    /// `https://` proxy or redirect still needs the system's certificates.
    pub fn new(
        url: String,
        format: OutputFormat,
        auth_token: Option<String>,
        metrics: Arc<super::StorageMetrics>,
    ) -> Result<Self, String> {
        let builder = || reqwest::Client::builder().timeout(TOTAL_TIMEOUT);
        let client = builder()
            .build()
            .or_else(|error| {
                if reqwest::Url::parse(&url).is_ok_and(|url| url.scheme() == "https") {
                    return Err(error);
                }
                builder().tls_certs_only([]).build().map_err(|_| error)
            })
            .map_err(|error| error_chain(&error))?;
        Ok(Self {
            url,
            format,
            auth_token,
            client,
            metrics,
        })
    }

    /// Render + push the chosen format. A network error, a 5xx, `408` or
    /// `429` is retried, up to 3 attempts with exponential backoff
    /// capped at 5 s total wallclock; any other status is the
    /// collector's answer and is not. Failures are logged and the
    /// profile is dropped (does not block).
    pub async fn push(self: &Arc<Self>, meta: &RunMeta, tree: &Arc<SpanTree>) {
        let bytes = self.format.render(tree);
        // Wrap the rendered payload in `Bytes` once so retries are
        // cheap refcount bumps rather than per-attempt clones of an
        // MB-scale profile. `reqwest::Body::from(Bytes)` is zero-copy.
        let body = Bytes::from(bytes);
        let content_type = content_type_for(self.format);
        let started = Instant::now();
        let mut attempt: u32 = 0;

        loop {
            attempt += 1;
            let mut req = self
                .client
                .post(&self.url)
                .header("Content-Type", content_type)
                .body(body.clone());
            if let Some(ref token) = self.auth_token {
                req = req.bearer_auth(token);
            }
            let result = req.send().await;
            match result {
                Ok(resp) if resp.status().is_success() => {
                    tracing::debug!(
                        plugin = "profiler",
                        run_id = %meta.run_id,
                        attempt,
                        status = resp.status().as_u16(),
                        "http push ok"
                    );
                    return;
                }
                Ok(resp) if !is_transient(resp.status()) => {
                    tracing::error!(
                        plugin = "profiler",
                        run_id = %meta.run_id,
                        attempt,
                        status = resp.status().as_u16(),
                        "http push refused by the collector; dropping"
                    );
                    self.metrics.inc_http_push_failure();
                    return;
                }
                Ok(resp) => {
                    tracing::warn!(
                        plugin = "profiler",
                        run_id = %meta.run_id,
                        attempt,
                        status = resp.status().as_u16(),
                        "http push non-success status"
                    );
                }
                Err(e) => {
                    tracing::warn!(
                        plugin = "profiler",
                        run_id = %meta.run_id,
                        attempt,
                        error = %e,
                        "http push attempt failed"
                    );
                }
            }
            if attempt as usize >= RETRY_BACKOFFS.len() || started.elapsed() >= TOTAL_TIMEOUT {
                tracing::error!(
                    plugin = "profiler",
                    run_id = %meta.run_id,
                    attempts = attempt,
                    "http push failed after retries; dropping"
                );
                self.metrics.inc_http_push_failure();
                return;
            }
            // ±20% jitter on the backoff constant so a backend flap
            // doesn't resync all pushers into a thundering herd.
            let base = RETRY_BACKOFFS[attempt as usize - 1];
            let factor: f64 = rand::rng().random_range(0.8..1.2);
            let delay = base.mul_f64(factor);
            tokio::time::sleep(delay).await;
        }
    }
}

/// `error` and every error under it, joined with `: `.
fn error_chain(error: &(dyn std::error::Error + 'static)) -> String {
    let mut out = error.to_string();
    let mut source = error.source();
    while let Some(cause) = source {
        let _ = write!(out, ": {cause}");
        source = cause.source();
    }
    out
}

/// A status another attempt may not get: the collector failed or asked to
/// be retried. A request it refused is refused again.
fn is_transient(status: reqwest::StatusCode) -> bool {
    status.is_server_error()
        || status == reqwest::StatusCode::REQUEST_TIMEOUT
        || status == reqwest::StatusCode::TOO_MANY_REQUESTS
}

fn content_type_for(fmt: OutputFormat) -> &'static str {
    match fmt {
        OutputFormat::Xhprof => "application/json",
        OutputFormat::Collapsed => "text/plain",
    }
}
