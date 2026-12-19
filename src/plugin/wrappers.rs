use std::panic::AssertUnwindSafe;

use crate::events::{
    EventHandler, Priority, Propagation, RequestComplete, RequestReceived, ResponseBuilding,
};

use super::cookies::{extract_plugin_cookies, format_set_cookie_header};
use super::handler::{
    PluginCompleteHandler, PluginCompleteView, PluginRequestActions, PluginRequestHandler,
    PluginRequestView, PluginResponseActions, PluginResponseHandler, PluginResponseView,
    RequestTarget,
};

// ─── PluginRequestWrapper ────────────────────────────────────

/// Wraps a `PluginRequestHandler` into `EventHandler<RequestReceived>`.
pub(crate) struct PluginRequestWrapper<H: PluginRequestHandler> {
    pub handler: H,
    pub plugin_name: String,
    pub cookie_prefix: String,
}

impl<H: PluginRequestHandler + 'static> EventHandler<RequestReceived> for PluginRequestWrapper<H> {
    fn handle(&self, event: &mut RequestReceived) -> Propagation {
        let result = std::panic::catch_unwind(AssertUnwindSafe(|| {
            let cookies = extract_plugin_cookies(&event.parts.headers, &self.cookie_prefix);
            let view = PluginRequestView::new(
                &event.parts.method,
                &event.parts.uri,
                event.remote_addr,
                &event.request_id,
                &event.parts.headers,
                cookies,
                &event.metadata,
            );

            let mut actions = PluginRequestActions::new();
            self.handler.handle(&view, &mut actions);
            actions
        }));

        match result {
            Ok(actions) => {
                if let Some(resp) = actions.early_response {
                    event.early_response = Some(resp);
                }
                if let Some(id) = actions.request_id_override {
                    event.request_id = id.into();
                }
                event.metadata.extend(actions.metadata);
                if let Some(mode) = actions.profiling_mode {
                    event.profiling_mode = Some(mode);
                }
            }
            Err(_) => {
                tracing::error!(plugin = %self.plugin_name, "Plugin request handler panicked");
            }
        }

        Propagation::Continue
    }

    fn priority(&self) -> Priority {
        self.handler.priority()
    }
}

// ─── PluginResponseWrapper ───────────────────────────────────

/// Wraps a `PluginResponseHandler` into `EventHandler<ResponseBuilding>`.
pub(crate) struct PluginResponseWrapper<H: PluginResponseHandler> {
    pub handler: H,
    pub plugin_name: String,
    pub cookie_prefix: String,
}

impl<H: PluginResponseHandler + 'static> EventHandler<ResponseBuilding>
    for PluginResponseWrapper<H>
{
    fn handle(&self, event: &mut ResponseBuilding) -> Propagation {
        let result = std::panic::catch_unwind(AssertUnwindSafe(|| {
            let view = PluginResponseView::new(
                event.response.status(),
                &event.request_id,
                event.response.headers(),
                &event.metadata,
            );

            let mut actions = PluginResponseActions::new(&self.plugin_name);
            self.handler.handle(&view, &mut actions);
            actions
        }));

        match result {
            Ok(actions) => {
                // Apply added headers
                for (name, value) in actions.add_headers {
                    event.response.headers_mut().append(name, value);
                }
                // Apply Set-Cookie headers with prefix
                for cookie in &actions.set_cookies {
                    let header_value = format_set_cookie_header(&self.cookie_prefix, cookie);
                    if let Ok(hv) = http::HeaderValue::from_str(&header_value) {
                        event
                            .response
                            .headers_mut()
                            .append(http::header::SET_COOKIE, hv);
                    }
                }
            }
            Err(_) => {
                tracing::error!(plugin = %self.plugin_name, "Plugin response handler panicked");
            }
        }

        Propagation::Continue
    }

    fn priority(&self) -> Priority {
        self.handler.priority()
    }
}

// ─── PluginCompleteWrapper ───────────────────────────────────

/// Wraps a `PluginCompleteHandler` into `EventHandler<RequestComplete>`.
pub(crate) struct PluginCompleteWrapper<H: PluginCompleteHandler> {
    pub handler: H,
    pub plugin_name: String,
}

impl<H: PluginCompleteHandler + 'static> EventHandler<RequestComplete>
    for PluginCompleteWrapper<H>
{
    fn handle(&self, event: &mut RequestComplete) -> Propagation {
        let result = std::panic::catch_unwind(AssertUnwindSafe(|| {
            let view = PluginCompleteView::new(
                &event.request_id,
                event.method.as_str(),
                event.uri.path(),
                event.status,
                event.duration,
                event.remote_addr,
                event.request_body_size,
                event.response_size,
                &event.metadata,
                &event.php_errors,
                event.profile_tree.as_ref(),
                event.queue_wait_us,
                event.php_exec_us,
                event.shed_reason,
                event.user_agent.as_ref(),
            )
            .with_late_profile_tree(event.late_profile_tree.as_ref())
            .with_route(event.route.as_deref())
            .with_target(RequestTarget {
                uri: &event.uri,
                version: event.version,
                host: event.host.as_ref(),
                is_tls: event.is_tls,
            });
            self.handler.handle(&view);
        }));

        if result.is_err() {
            tracing::error!(plugin = %self.plugin_name, "Plugin complete handler panicked");
        }

        Propagation::Continue
    }

    fn priority(&self) -> Priority {
        self.handler.priority()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::events::EventHandler;
    use bytes::Bytes;
    use std::net::{Ipv4Addr, SocketAddr};
    use std::sync::atomic::{AtomicBool, Ordering};
    use std::sync::Arc;

    fn make_request_event() -> RequestReceived {
        let (parts, _) = http::Request::builder()
            .method(http::Method::GET)
            .uri("/test")
            .body(())
            .unwrap()
            .into_parts();

        RequestReceived {
            parts,
            remote_addr: SocketAddr::new(Ipv4Addr::new(127, 0, 0, 1).into(), 8080),
            request_id: "test123".into(),
            early_response: None,
            metadata: Vec::new(),
            profiling_mode: None,
        }
    }

    // ── Panic isolation tests ──

    struct PanicRequestHandler;
    impl PluginRequestHandler for PanicRequestHandler {
        fn handle(&self, _: &PluginRequestView, _: &mut PluginRequestActions) {
            panic!("request handler bug");
        }
    }

    #[test]
    fn test_request_wrapper_panic_isolation() {
        let wrapper = PluginRequestWrapper {
            handler: PanicRequestHandler,
            plugin_name: "buggy".into(),
            cookie_prefix: "__oxp_buggy_".into(),
        };

        let mut event = make_request_event();
        let result = EventHandler::<RequestReceived>::handle(&wrapper, &mut event);
        assert_eq!(result, Propagation::Continue);
        assert!(event.early_response.is_none());
    }

    struct PanicResponseHandler;
    impl PluginResponseHandler for PanicResponseHandler {
        fn handle(&self, _: &PluginResponseView, _: &mut PluginResponseActions<'_>) {
            panic!("response handler bug");
        }
    }

    #[test]
    fn test_response_wrapper_panic_isolation() {
        let wrapper = PluginResponseWrapper {
            handler: PanicResponseHandler,
            plugin_name: "buggy".into(),
            cookie_prefix: "__oxp_buggy_".into(),
        };

        let response = http::Response::builder()
            .status(200)
            .body(crate::types::full_body(Bytes::from_static(b"ok")))
            .unwrap();
        let mut event = ResponseBuilding {
            request_id: "test123".into(),
            response,
            metadata: Vec::new(),
        };
        let result = EventHandler::<ResponseBuilding>::handle(&wrapper, &mut event);
        assert_eq!(result, Propagation::Continue);
    }

    struct PanicCompleteHandler;
    impl PluginCompleteHandler for PanicCompleteHandler {
        fn handle(&self, _: &PluginCompleteView) {
            panic!("complete handler bug");
        }
    }

    #[test]
    fn test_complete_wrapper_panic_isolation() {
        let wrapper = PluginCompleteWrapper {
            handler: PanicCompleteHandler,
            plugin_name: "buggy".into(),
        };

        let mut event = RequestComplete {
            request_id: "test123".into(),
            method: http::Method::GET,
            uri: http::Uri::from_static("/test"),
            status: 200,
            duration: std::time::Duration::from_millis(10),
            remote_addr: SocketAddr::new(Ipv4Addr::new(127, 0, 0, 1).into(), 8080),
            request_body_size: 0,
            response_size: 0,
            metadata: Vec::new(),
            php_errors: Vec::new(),
            profile_tree: None,
            late_profile_tree: None,
            queue_wait_us: None,
            php_exec_us: None,
            shed_reason: None,
            route: None,
            user_agent: None,
            host: None,
            version: http::Version::HTTP_11,
            is_tls: false,
        };
        let result = EventHandler::<RequestComplete>::handle(&wrapper, &mut event);
        assert_eq!(result, Propagation::Continue);
    }

    // ── Action application tests ──

    struct MetadataHandler;
    impl PluginRequestHandler for MetadataHandler {
        fn handle(&self, _: &PluginRequestView, actions: &mut PluginRequestActions) {
            actions.set_metadata("user_id", "42");
        }
    }

    #[test]
    fn test_request_wrapper_applies_metadata() {
        let wrapper = PluginRequestWrapper {
            handler: MetadataHandler,
            plugin_name: "test".into(),
            cookie_prefix: "__oxp_test_".into(),
        };

        let mut event = make_request_event();
        EventHandler::<RequestReceived>::handle(&wrapper, &mut event);
        assert!(event
            .metadata
            .iter()
            .any(|(k, v)| k == "user_id" && &**v == "42"));
    }

    struct HeaderHandler;
    impl PluginResponseHandler for HeaderHandler {
        fn handle(&self, _: &PluginResponseView, actions: &mut PluginResponseActions<'_>) {
            actions.add_header("x-plugin", "value".parse().unwrap());
            actions.set_cookie(
                "token",
                "abc",
                super::super::cookies::CookieOptions::default(),
            );
        }
    }

    #[test]
    fn test_response_wrapper_applies_headers_and_cookies() {
        let wrapper = PluginResponseWrapper {
            handler: HeaderHandler,
            plugin_name: "test".into(),
            cookie_prefix: "__oxp_test_".into(),
        };

        let response = http::Response::builder()
            .status(200)
            .body(crate::types::full_body(bytes::Bytes::from_static(b"ok")))
            .unwrap();
        let mut event = ResponseBuilding {
            request_id: "req1".into(),
            response,
            metadata: Vec::new(),
        };
        EventHandler::<ResponseBuilding>::handle(&wrapper, &mut event);

        assert_eq!(event.response.headers().get("x-plugin").unwrap(), "value");
        let set_cookie = event
            .response
            .headers()
            .get(http::header::SET_COOKIE)
            .unwrap()
            .to_str()
            .unwrap();
        assert!(set_cookie.starts_with("__oxp_test_token=abc"));
    }

    struct CalledHandler {
        called: Arc<AtomicBool>,
    }
    impl PluginCompleteHandler for CalledHandler {
        fn handle(&self, view: &PluginCompleteView) {
            assert_eq!(view.status, 200);
            self.called.store(true, Ordering::SeqCst);
        }
    }

    #[test]
    fn test_complete_wrapper_calls_handler() {
        let called = Arc::new(AtomicBool::new(false));
        let wrapper = PluginCompleteWrapper {
            handler: CalledHandler {
                called: Arc::clone(&called),
            },
            plugin_name: "test".into(),
        };

        let mut event = RequestComplete {
            request_id: "req1".into(),
            method: http::Method::GET,
            uri: http::Uri::from_static("/test"),
            status: 200,
            duration: std::time::Duration::from_millis(5),
            remote_addr: SocketAddr::new(Ipv4Addr::new(127, 0, 0, 1).into(), 8080),
            request_body_size: 0,
            response_size: 0,
            metadata: Vec::new(),
            php_errors: Vec::new(),
            profile_tree: None,
            late_profile_tree: None,
            queue_wait_us: None,
            php_exec_us: None,
            shed_reason: None,
            route: None,
            user_agent: None,
            host: None,
            version: http::Version::HTTP_11,
            is_tls: false,
        };
        EventHandler::<RequestComplete>::handle(&wrapper, &mut event);
        assert!(called.load(Ordering::SeqCst));
    }

    struct ShedReasonHandler {
        seen: Arc<std::sync::Mutex<Option<crate::executor::admission::ShedReason>>>,
    }
    impl PluginCompleteHandler for ShedReasonHandler {
        fn handle(&self, view: &PluginCompleteView) {
            *self.seen.lock().unwrap() = view.shed_reason;
        }
    }

    #[test]
    fn test_complete_wrapper_passes_the_shed_reason() {
        use crate::executor::admission::ShedReason;

        let seen = Arc::new(std::sync::Mutex::new(None));
        let wrapper = PluginCompleteWrapper {
            handler: ShedReasonHandler {
                seen: Arc::clone(&seen),
            },
            plugin_name: "test".into(),
        };

        let mut event = RequestComplete {
            request_id: "req1".into(),
            method: http::Method::GET,
            uri: http::Uri::from_static("/test"),
            status: 529,
            duration: std::time::Duration::from_millis(5),
            remote_addr: SocketAddr::new(Ipv4Addr::new(127, 0, 0, 1).into(), 8080),
            request_body_size: 0,
            response_size: 0,
            metadata: Vec::new(),
            php_errors: Vec::new(),
            profile_tree: None,
            late_profile_tree: None,
            queue_wait_us: None,
            php_exec_us: None,
            shed_reason: Some(ShedReason::WaitingBytes),
            route: None,
            user_agent: None,
            host: None,
            version: http::Version::HTTP_11,
            is_tls: false,
        };
        EventHandler::<RequestComplete>::handle(&wrapper, &mut event);
        assert_eq!(*seen.lock().unwrap(), Some(ShedReason::WaitingBytes));
    }

    struct UserAgentHandler {
        seen: Arc<std::sync::Mutex<Option<String>>>,
    }
    impl PluginCompleteHandler for UserAgentHandler {
        fn handle(&self, view: &PluginCompleteView) {
            *self.seen.lock().unwrap() = view.user_agent().map(|ua| ua.into_owned());
        }
    }

    /// What a complete handler reads as the request's `User-Agent`.
    fn user_agent_seen_by_plugin(user_agent: Option<http::HeaderValue>) -> Option<String> {
        let seen = Arc::new(std::sync::Mutex::new(None));
        let wrapper = PluginCompleteWrapper {
            handler: UserAgentHandler {
                seen: Arc::clone(&seen),
            },
            plugin_name: "test".into(),
        };
        let mut event = RequestComplete {
            request_id: "req1".into(),
            method: http::Method::GET,
            uri: http::Uri::from_static("/test"),
            status: 200,
            duration: std::time::Duration::from_millis(5),
            remote_addr: SocketAddr::new(Ipv4Addr::new(127, 0, 0, 1).into(), 8080),
            request_body_size: 0,
            response_size: 0,
            metadata: Vec::new(),
            php_errors: Vec::new(),
            profile_tree: None,
            late_profile_tree: None,
            queue_wait_us: None,
            php_exec_us: None,
            shed_reason: None,
            route: None,
            user_agent,
            host: None,
            version: http::Version::HTTP_11,
            is_tls: false,
        };
        EventHandler::<RequestComplete>::handle(&wrapper, &mut event);
        let seen = seen.lock().unwrap().clone();
        seen
    }

    #[test]
    fn test_complete_wrapper_passes_the_user_agent() {
        assert_eq!(
            user_agent_seen_by_plugin(Some(http::HeaderValue::from_static("test-bot/1.0"))),
            Some("test-bot/1.0".to_string())
        );
        assert_eq!(user_agent_seen_by_plugin(None), None);
    }

    /// A field value may carry bytes outside ASCII, which `to_str` refuses
    /// outright. The plugin still gets the value, with what is not UTF-8
    /// replaced.
    #[test]
    fn test_complete_wrapper_user_agent_keeps_a_value_that_is_not_ascii() {
        let value = http::HeaderValue::from_bytes(b"test-bot/1.0 \xff").unwrap();
        assert!(value.to_str().is_err(), "the premise: to_str refuses it");
        assert_eq!(
            user_agent_seen_by_plugin(Some(value)),
            Some("test-bot/1.0 \u{FFFD}".to_string())
        );
    }
}
