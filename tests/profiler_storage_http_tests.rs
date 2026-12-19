//! Integration tests for HttpPusher.

#![cfg(feature = "plugin-profiler")]

use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Arc;

use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::TcpListener;

use oxphp::plugins::ox_profiler::storage::{HttpPusher, OutputFormat, RunMeta, StorageMetrics};
use oxphp::plugins::ox_profiler::trigger::ActivationSource;
use oxphp::profiling::{FinishedSpan, ProfilingMode, SpanTree};

/// Spin a minimal mock HTTP server returning 200 OK. Returns
/// (port, hits_counter, captured_first_request).
async fn spawn_mock_server() -> (u16, Arc<AtomicUsize>, Arc<tokio::sync::Mutex<String>>) {
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let port = listener.local_addr().unwrap().port();
    let hits = Arc::new(AtomicUsize::new(0));
    let captured = Arc::new(tokio::sync::Mutex::new(String::new()));
    let h_clone = Arc::clone(&hits);
    let c_clone = Arc::clone(&captured);
    tokio::spawn(async move {
        loop {
            let Ok((mut sock, _)) = listener.accept().await else {
                return;
            };
            let h = Arc::clone(&h_clone);
            let c = Arc::clone(&c_clone);
            tokio::spawn(async move {
                let mut buf = vec![0u8; 16384];
                let n = sock.read(&mut buf).await.unwrap_or(0);
                let req = String::from_utf8_lossy(&buf[..n]).to_string();
                if h.fetch_add(1, Ordering::SeqCst) == 0 {
                    *c.lock().await = req;
                }
                let resp = b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
                let _ = sock.write_all(resp).await;
                let _ = sock.shutdown().await;
            });
        }
    });
    (port, hits, captured)
}

/// Spin a mock HTTP server that answers every request with `status`.
/// Returns (port, hits_counter).
async fn spawn_status_server(status: &'static str) -> (u16, Arc<AtomicUsize>) {
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let port = listener.local_addr().unwrap().port();
    let hits = Arc::new(AtomicUsize::new(0));
    let h_clone = Arc::clone(&hits);
    tokio::spawn(async move {
        loop {
            let Ok((mut sock, _)) = listener.accept().await else {
                return;
            };
            let h = Arc::clone(&h_clone);
            tokio::spawn(async move {
                let mut buf = vec![0u8; 16384];
                let _ = sock.read(&mut buf).await;
                h.fetch_add(1, Ordering::SeqCst);
                let resp = format!("HTTP/1.1 {status}\r\nContent-Length: 0\r\n\r\n");
                let _ = sock.write_all(resp.as_bytes()).await;
                let _ = sock.shutdown().await;
            });
        }
    });
    (port, hits)
}

fn empty_tree() -> Arc<SpanTree> {
    Arc::new(SpanTree {
        finished: vec![],
        trace_id: "t".into(),
        root_span_id: "r".into(),
        mode: ProfilingMode::ProfileAll,
        truncated: false,
        depth_dropped: 0,
    })
}

/// One profiled call, so an xhprof body has a pair to find at its top level.
fn one_span_tree() -> Arc<SpanTree> {
    Arc::new(SpanTree {
        finished: vec![FinishedSpan {
            local_id: 1,
            trace_id: "t".into(),
            span_id: "s1".into(),
            parent_span_id: "r".into(),
            name: "op".into(),
            start_ns: 0,
            end_ns: 1_000,
            attributes: vec![],
            events: vec![],
            status_code: 0,
            status_message: None,
            leaked: false,
            cpu_ns: 0,
            mem_enter: 0,
            mem_exit: 0,
            mem_peak: 0,
        }],
        trace_id: "t".into(),
        root_span_id: "r".into(),
        mode: ProfilingMode::ProfileAll,
        truncated: false,
        depth_dropped: 0,
    })
}

fn empty_meta() -> RunMeta {
    RunMeta {
        run_id: "run-x".into(),
        request_id: "req-x".into(),
        trace_id: None,
        timestamp_ms: 0,
        duration_ms: 0,
        method: "GET".into(),
        url: "/x".into(),
        status: 200,
        user_agent: None,
        client_ip: None,
        source: ActivationSource::Header,
        span_count: 0,
        event_count: 0,
        error_count: 0,
        leaked_count: 0,
        truncated: false,
        depth_dropped: 0,
        oxphp_version: "0.2.0".into(),
        formats: vec![],
    }
}

#[tokio::test]
async fn http_push_happy_path() {
    let (port, hits, captured) = spawn_mock_server().await;
    let pusher = Arc::new(
        HttpPusher::new(
            format!("http://127.0.0.1:{port}/"),
            OutputFormat::Collapsed,
            None,
            StorageMetrics::new(),
        )
        .unwrap(),
    );
    pusher.push(&empty_meta(), &empty_tree()).await;
    assert_eq!(hits.load(Ordering::SeqCst), 1);
    let req = captured.lock().await;
    assert!(
        req.to_lowercase().contains("content-type: text/plain"),
        "wrong content type in: {req}"
    );
}

#[tokio::test]
async fn http_push_bearer_auth() {
    let (port, _hits, captured) = spawn_mock_server().await;
    let pusher = Arc::new(
        HttpPusher::new(
            format!("http://127.0.0.1:{port}/"),
            OutputFormat::Collapsed,
            Some("supersecret".into()),
            StorageMetrics::new(),
        )
        .unwrap(),
    );
    pusher.push(&empty_meta(), &empty_tree()).await;
    let req = captured.lock().await;
    assert!(
        req.to_lowercase()
            .contains("authorization: bearer supersecret"),
        "missing bearer auth header in: {req}"
    );
}

/// A push is the bare pair map whatever the URL looks like: the path a
/// profile UI's importer listens on does not change the body.
#[tokio::test]
async fn http_push_xhprof_is_a_bare_pair_map() {
    let (port, _hits, captured) = spawn_mock_server().await;
    let pusher = Arc::new(
        HttpPusher::new(
            format!("http://127.0.0.1:{port}/run/import"),
            OutputFormat::Xhprof,
            None,
            StorageMetrics::new(),
        )
        .unwrap(),
    );
    pusher.push(&empty_meta(), &one_span_tree()).await;

    let req = captured.lock().await;
    let (_, body) = req.split_once("\r\n\r\n").expect("request has a body");
    let v: serde_json::Value = serde_json::from_str(body).expect("body is JSON");
    let map = v.as_object().expect("top level is an object");
    assert!(
        map.contains_key("main()==>op"),
        "pair map at the top level: {body}"
    );
    assert!(!map.contains_key("profile"), "no wrapper: {body}");
    assert!(!map.contains_key("meta"), "no wrapper: {body}");
}

#[tokio::test]
async fn http_push_content_type_follows_format() {
    for (format, expected) in [
        (OutputFormat::Xhprof, "content-type: application/json"),
        (OutputFormat::Collapsed, "content-type: text/plain"),
    ] {
        let (port, _hits, captured) = spawn_mock_server().await;
        let pusher = Arc::new(
            HttpPusher::new(
                format!("http://127.0.0.1:{port}/"),
                format,
                None,
                StorageMetrics::new(),
            )
            .unwrap(),
        );
        pusher.push(&empty_meta(), &empty_tree()).await;
        let req = captured.lock().await.to_lowercase();
        assert!(req.contains(expected), "{format:?}: {req}");
    }
}

/// A 4xx other than 408 / 429 says the request itself is wrong — a bad token,
/// a payload the collector refuses — and sending it again cannot change the
/// answer.
#[tokio::test]
async fn http_push_does_not_retry_a_client_error() {
    for status in [
        "400 Bad Request",
        "401 Unauthorized",
        "413 Payload Too Large",
    ] {
        let (port, hits) = spawn_status_server(status).await;
        let pusher = Arc::new(
            HttpPusher::new(
                format!("http://127.0.0.1:{port}/"),
                OutputFormat::Collapsed,
                None,
                StorageMetrics::new(),
            )
            .unwrap(),
        );
        pusher.push(&empty_meta(), &empty_tree()).await;
        assert_eq!(hits.load(Ordering::SeqCst), 1, "{status} was retried");
    }
}

/// A server error, a timeout answer and a rate limit are transient: retried.
#[tokio::test]
async fn http_push_retries_a_transient_status() {
    for status in [
        "503 Service Unavailable",
        "429 Too Many Requests",
        "408 Request Timeout",
    ] {
        let (port, hits) = spawn_status_server(status).await;
        let pusher = Arc::new(
            HttpPusher::new(
                format!("http://127.0.0.1:{port}/"),
                OutputFormat::Collapsed,
                None,
                StorageMetrics::new(),
            )
            .unwrap(),
        );
        pusher.push(&empty_meta(), &empty_tree()).await;
        assert!(hits.load(Ordering::SeqCst) > 1, "{status} was not retried");
    }
}

/// Set in the copy of the test binary that runs with no CA certificates.
#[cfg(target_os = "linux")]
const NO_CA_CERTIFICATES_CHILD: &str = "OXPHP_TEST_PROFILER_PUSH_NO_CA_CERTIFICATES_CHILD";

/// Collects what the log formatter writes.
#[derive(Clone, Default)]
struct Logged(Arc<std::sync::Mutex<Vec<u8>>>);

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

/// A push that fails before any answer logs why: reqwest's own message only
/// says the request could not be sent, and the cause is under it.
#[tokio::test]
async fn http_push_failure_logs_its_cause() {
    let port = {
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        listener.local_addr().unwrap().port()
    };
    let pusher = Arc::new(
        HttpPusher::new(
            format!("http://127.0.0.1:{port}/"),
            OutputFormat::Collapsed,
            None,
            StorageMetrics::new(),
        )
        .unwrap(),
    );
    let logged = Logged::default();
    let subscriber = tracing_subscriber::fmt()
        .with_writer(logged.clone())
        .with_ansi(false)
        .finish();
    let _guard = tracing::subscriber::set_default(subscriber);
    pusher.push(&empty_meta(), &empty_tree()).await;
    let log = String::from_utf8(logged.0.lock().unwrap().clone()).unwrap();
    let attempt = log
        .lines()
        .find(|line| line.contains("http push attempt failed"))
        .unwrap_or_else(|| panic!("no failed attempt in: {log}"));
    assert!(attempt.contains("Connection refused"), "{attempt}");
}

/// The URL in a failed attempt's log line hides the credentials it may carry,
/// as `/config` hides those of an OTLP endpoint.
#[tokio::test]
async fn http_push_failure_log_hides_credentials_in_the_url() {
    let port = {
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        listener.local_addr().unwrap().port()
    };
    let pusher = Arc::new(
        HttpPusher::new(
            format!("http://user:hunter2@127.0.0.1:{port}/ingest?token=s3cret"),
            OutputFormat::Collapsed,
            None,
            StorageMetrics::new(),
        )
        .unwrap(),
    );
    let logged = Logged::default();
    let subscriber = tracing_subscriber::fmt()
        .with_writer(logged.clone())
        .with_ansi(false)
        .finish();
    let _guard = tracing::subscriber::set_default(subscriber);
    pusher.push(&empty_meta(), &empty_tree()).await;
    let log = String::from_utf8(logged.0.lock().unwrap().clone()).unwrap();
    let attempt = log
        .lines()
        .find(|line| line.contains("http push attempt failed"))
        .unwrap_or_else(|| panic!("no failed attempt in: {log}"));
    assert!(!attempt.contains("hunter2"), "{attempt}");
    assert!(!attempt.contains("s3cret"), "{attempt}");
    assert!(attempt.contains("/ingest?***"), "{attempt}");
}

/// A push to a receiver whose certificate the host does not trust logs the
/// failed TLS handshake as its cause.
#[tokio::test]
async fn http_push_tls_failure_logs_its_cause() {
    let dir = tempfile::tempdir().unwrap();
    let certified = rcgen::generate_simple_self_signed(vec!["localhost".to_string()]).unwrap();
    let (cert, key) = (dir.path().join("cert.pem"), dir.path().join("key.pem"));
    std::fs::write(&cert, certified.cert.pem()).unwrap();
    std::fs::write(&key, certified.key_pair.serialize_pem()).unwrap();
    let acceptor =
        oxphp::server::tls::load_tls_config(&cert, &key, oxphp::config::TlsMinVersion::V12)
            .unwrap();
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let port = listener.local_addr().unwrap().port();
    tokio::spawn(async move {
        while let Ok((stream, _)) = listener.accept().await {
            let _ = acceptor.accept(stream).await;
        }
    });
    let pusher = Arc::new(
        HttpPusher::new(
            format!("https://localhost:{port}/"),
            OutputFormat::Collapsed,
            None,
            StorageMetrics::new(),
        )
        .unwrap(),
    );
    let logged = Logged::default();
    let subscriber = tracing_subscriber::fmt()
        .with_writer(logged.clone())
        .with_ansi(false)
        .finish();
    let _guard = tracing::subscriber::set_default(subscriber);
    pusher.push(&empty_meta(), &empty_tree()).await;
    let log = String::from_utf8(logged.0.lock().unwrap().clone()).unwrap();
    let attempt = log
        .lines()
        .find(|line| line.contains("http push attempt failed"))
        .unwrap_or_else(|| panic!("no failed attempt in: {log}"));
    assert!(attempt.contains("invalid peer certificate"), "{attempt}");
}

/// With no CA certificates on the host, a run still reaches an `http://`
/// receiver, and an `https://` URL fails naming the cause. When
/// `SSL_CERT_FILE` or `SSL_CERT_DIR` is set, rustls-native-certs 0.8.3 loads
/// certificates from there alone, so a copy of the test binary runs with both
/// pointing nowhere: the tests next to this one keep theirs.
#[cfg(target_os = "linux")]
#[tokio::test]
async fn http_push_without_ca_certificates_reaches_an_http_url() {
    if std::env::var_os(NO_CA_CERTIFICATES_CHILD).is_none() {
        let out = std::process::Command::new(std::env::current_exe().unwrap())
            .args([
                "--exact",
                "http_push_without_ca_certificates_reaches_an_http_url",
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

    let (port, hits, _) = spawn_mock_server().await;
    let pusher = Arc::new(
        HttpPusher::new(
            format!("http://127.0.0.1:{port}/"),
            OutputFormat::Collapsed,
            None,
            StorageMetrics::new(),
        )
        .expect("an http:// pusher with no CA certificates"),
    );
    pusher.push(&empty_meta(), &empty_tree()).await;
    assert_eq!(hits.load(Ordering::SeqCst), 1, "the run was not pushed");

    // The scheme is matched whatever its case, as reqwest reads it.
    for url in ["https://127.0.0.1:1/", "HTTPS://127.0.0.1:1/"] {
        let built = HttpPusher::new(
            url.into(),
            OutputFormat::Collapsed,
            None,
            StorageMetrics::new(),
        );
        let Err(error) = built else {
            panic!("{url} built a pusher with no CA certificates");
        };
        let message = error.to_string();
        assert!(
            message.contains("No CA certificates were loaded from the system"),
            "{message}"
        );
    }
}
