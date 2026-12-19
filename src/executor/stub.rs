use bytes::Bytes;
use http::{HeaderMap, HeaderName, HeaderValue};

use crate::executor::{ExecuteResult, ScriptExecutor};
use crate::types::{ScriptRequest, ScriptResponse};

pub struct StubExecutor;

impl Default for StubExecutor {
    fn default() -> Self {
        Self::new()
    }
}

impl StubExecutor {
    pub fn new() -> Self {
        tracing::info!("StubExecutor initialized (benchmark mode)");
        Self
    }
}

impl ScriptExecutor for StubExecutor {
    fn execute(&self, request: ScriptRequest) -> ExecuteResult {
        // No queue: the request is in hand the moment it arrives.
        request.cancel_state.mark_taken();
        ExecuteResult::Immediate(ScriptResponse {
            status: 200,
            headers: HeaderMap::from_iter([(
                HeaderName::from_static("content-type"),
                HeaderValue::from_static("text/plain"),
            )]),
            body: Bytes::from_static(b"OK"),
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
        })
    }

    fn shutdown(&self) {
        // No-op
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::path::{Path, PathBuf};
    use std::sync::Arc;

    use bytes::Bytes;
    use http::{HeaderMap, Method, Uri};

    fn make_request() -> ScriptRequest {
        ScriptRequest {
            request_id: "test-1".into(),
            script_path: Path::new("/var/www/html/test.php").into(),
            method: Method::GET,
            uri: Uri::from_static("/test.php"),
            headers: HeaderMap::new(),
            body: Bytes::new(),
            remote_addr: "127.0.0.1:0".parse().unwrap(),
            document_root: Arc::new(PathBuf::from("/var/www/html")),
            path_policy: crate::path_guard::test_policy("/var/www/html"),
            cancel_state: std::sync::Arc::new(crate::bridge::cancel::CancellationState::new()),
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
        }
    }

    #[test]
    fn test_stub_executor_returns_200() {
        let executor = StubExecutor::new();
        let result = executor.execute(make_request());
        let response = match result {
            ExecuteResult::Immediate(resp) => resp,
            _ => panic!("StubExecutor should return Immediate"),
        };
        assert_eq!(response.status, 200);
        assert_eq!(response.body, &b"OK"[..]);
        assert_eq!(response.headers.len(), 1);
        assert_eq!(response.headers["content-type"], "text/plain");
    }

    /// The dispatch side records a queue wait only for a request some executor
    /// says it took, so a stub that never said so would leave the histogram
    /// empty in benchmark mode.
    #[test]
    fn test_stub_executor_marks_the_request_taken() {
        let executor = StubExecutor::new();
        let request = make_request();
        let cancel_state = Arc::clone(&request.cancel_state);
        let _ = executor.execute(request);
        assert!(cancel_state.taken_at().is_some());
    }

    #[test]
    fn test_stub_executor_shutdown() {
        let executor = StubExecutor::new();
        executor.shutdown(); // should not panic
    }

    #[test]
    fn test_create_executor_stub() {
        let config = crate::config::Config::test_minimal();
        assert_eq!(config.executor_type, "stub");
        let metrics = Arc::new(crate::metrics::Metrics::new());
        let executor = crate::executor::create_executor(&config, metrics);
        let result = executor.execute(make_request());
        let response = match result {
            ExecuteResult::Immediate(resp) => resp,
            ExecuteResult::Deferred(queued) => queued.rx.blocking_recv().unwrap(),
            // The stub has no queue, so it never waits and never refuses.
            ExecuteResult::Admitting(_) => panic!("StubExecutor should not gate on admission"),
            ExecuteResult::Rejected(_) => panic!("StubExecutor should not reject"),
        };
        assert_eq!(response.status, 200);
    }
}
