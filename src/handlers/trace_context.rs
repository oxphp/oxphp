use std::sync::Arc;

use http::HeaderName;

use crate::events::{
    EventHandler, MetadataEntry, Priority, Propagation, RequestReceived, ResponseBuilding,
};
use crate::trace_context::{metadata as keys, HeadSampler, TraceContext};

/// Look up a key in the metadata vector.
fn metadata_get<'a>(metadata: &'a [MetadataEntry], key: &str) -> Option<&'a str> {
    metadata.iter().find(|(k, _)| k == key).map(|(_, v)| &**v)
}

/// Parses or generates a W3C Trace Context from incoming request headers
/// and stores trace IDs in the event metadata for downstream handlers.
pub struct TraceContextRequestHandler {
    enabled: bool,
    sampler: Option<Arc<dyn HeadSampler>>,
}

impl TraceContextRequestHandler {
    /// With a `sampler`, the sampled flag of every context is its decision;
    /// without one, it is the incoming parent's, and unset for a new trace.
    pub fn new(enabled: bool, sampler: Option<Arc<dyn HeadSampler>>) -> Self {
        Self { enabled, sampler }
    }
}

impl EventHandler<RequestReceived> for TraceContextRequestHandler {
    #[inline]
    fn handle(&self, event: &mut RequestReceived) -> Propagation {
        if !self.enabled {
            return Propagation::Continue;
        }

        let mut ctx = TraceContext::from_headers(&event.parts.headers);
        if let Some(sampler) = &self.sampler {
            let sampled = sampler.sampled(&ctx);
            ctx.set_sampled(sampled);
        }

        // Store the pre-built traceparent header value to avoid format!() in the
        // response handler. The traceparent_cache is a [u8; 55] fixed array that
        // already contains "00-{trace_id}-{span_id}-{flags}".
        event.metadata.reserve(6);
        event
            .metadata
            .push((keys::TRACEPARENT.into(), ctx.traceparent().into()));
        event
            .metadata
            .push((keys::TRACE_ID.into(), ctx.trace_id().into()));
        event
            .metadata
            .push((keys::SPAN_ID.into(), ctx.span_id().into()));
        event.metadata.push((
            keys::PARENT_SPAN_ID.into(),
            ctx.parent_span_id().map_or_else(Arc::default, Arc::from),
        ));
        event
            .metadata
            .push((keys::TRACE_FLAGS.into(), ctx.trace_flags_hex().into()));

        if let Some(ts) = ctx.tracestate() {
            event.metadata.push((keys::TRACESTATE.into(), ts.into()));
        }

        Propagation::Continue
    }

    fn priority(&self) -> Priority {
        -95
    }
}

/// Injects `traceparent` (and optionally `tracestate`) response headers
/// from the metadata populated by `TraceContextRequestHandler`.
pub struct TraceContextResponseHandler {
    enabled: bool,
}

impl TraceContextResponseHandler {
    pub fn new(enabled: bool) -> Self {
        Self { enabled }
    }
}

impl EventHandler<ResponseBuilding> for TraceContextResponseHandler {
    #[inline]
    fn handle(&self, event: &mut ResponseBuilding) -> Propagation {
        if !self.enabled {
            return Propagation::Continue;
        }

        // Use the pre-built traceparent from metadata (avoids format!() allocation).
        let traceparent = match metadata_get(&event.metadata, keys::TRACEPARENT) {
            Some(v) => v,
            None => return Propagation::Continue,
        };

        if let Ok(hv) = http::HeaderValue::from_str(traceparent) {
            event
                .response
                .headers_mut()
                .insert(HeaderName::from_static("traceparent"), hv);
        }

        if let Some(ts) = metadata_get(&event.metadata, keys::TRACESTATE) {
            if let Ok(hv) = http::HeaderValue::from_str(ts) {
                event
                    .response
                    .headers_mut()
                    .insert(HeaderName::from_static("tracestate"), hv);
            }
        }

        Propagation::Continue
    }

    fn priority(&self) -> Priority {
        -95
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::events::EventHandler;
    use crate::types::full_body;
    use bytes::Bytes;
    use http::{HeaderValue, Response};
    use std::net::{Ipv4Addr, SocketAddr};

    const VALID_TRACEPARENT: &str = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";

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
            request_id: Default::default(),
            early_response: None,
            metadata: Vec::new(),
            profiling_mode: None,
        }
    }

    fn make_response_event(metadata: Vec<MetadataEntry>) -> ResponseBuilding {
        ResponseBuilding {
            request_id: "test-id".into(),
            response: Response::builder()
                .status(200)
                .body(full_body(Bytes::from_static(b"OK")))
                .unwrap(),
            metadata,
        }
    }

    /// Answers `decision`, and records what it was asked: the incoming
    /// parent's span id and sampled flag, and the name.
    struct Recording {
        decision: bool,
        asked: std::sync::Mutex<Vec<(Option<String>, bool)>>,
    }

    impl HeadSampler for Recording {
        fn sampled(&self, ctx: &TraceContext) -> bool {
            self.asked
                .lock()
                .unwrap()
                .push((ctx.parent_span_id().map(str::to_owned), ctx.sampled()));
            self.decision
        }
    }

    /// The sampler is asked once, with the incoming parent, and its decision
    /// is the flag every reader of the metadata sees.
    #[test]
    fn the_samplers_decision_is_the_flag_handed_on() {
        let unsampled = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-00";
        // (incoming traceparent, decision)
        for (incoming, decision) in [
            (Some(VALID_TRACEPARENT), false),
            (Some(unsampled), true),
            (None, true),
            (None, false),
        ] {
            let what = format!("{incoming:?} -> {decision}");
            let sampler = Arc::new(Recording {
                decision,
                asked: Default::default(),
            });
            let handler = TraceContextRequestHandler::new(true, Some(sampler.clone()));
            let mut event = make_request_event();
            if let Some(tp) = incoming {
                event
                    .parts
                    .headers
                    .insert("traceparent", HeaderValue::from_static(tp));
            }
            handler.handle(&mut event);

            let asked = sampler.asked.lock().unwrap().clone();
            let parent = incoming.map(|_| "00f067aa0ba902b7".to_owned());
            let parent_sampled = incoming == Some(VALID_TRACEPARENT);
            assert_eq!(asked, [(parent, parent_sampled)], "{what}");
            let flags = if decision { "01" } else { "00" };
            assert_eq!(
                metadata_get(&event.metadata, keys::TRACE_FLAGS),
                Some(flags),
                "{what}"
            );
            let traceparent = metadata_get(&event.metadata, keys::TRACEPARENT).unwrap();
            assert!(traceparent.ends_with(&format!("-{flags}")), "{what}");
            assert!(
                traceparent.contains(metadata_get(&event.metadata, keys::SPAN_ID).unwrap()),
                "{what}"
            );
        }
    }

    #[test]
    fn test_disabled_does_nothing() {
        let handler = TraceContextRequestHandler::new(false, None);
        let mut event = make_request_event();
        let result = handler.handle(&mut event);
        assert_eq!(result, Propagation::Continue);
        assert!(event.metadata.is_empty());
    }

    #[test]
    fn test_enabled_generates_trace_context() {
        let handler = TraceContextRequestHandler::new(true, None);
        let mut event = make_request_event();
        handler.handle(&mut event);

        // Should have traceparent, trace_id, span_id, parent_span_id, trace_flags
        assert!(metadata_get(&event.metadata, "traceparent").is_some());
        assert!(metadata_get(&event.metadata, "trace_id").is_some());
        assert!(metadata_get(&event.metadata, "span_id").is_some());
        assert!(metadata_get(&event.metadata, "parent_span_id").is_some());
        assert!(metadata_get(&event.metadata, "trace_flags").is_some());

        let trace_id = metadata_get(&event.metadata, "trace_id").unwrap();
        assert_eq!(trace_id.len(), 32);
        assert!(trace_id
            .chars()
            .all(|c| c.is_ascii_hexdigit() && !c.is_ascii_uppercase()));

        let span_id = metadata_get(&event.metadata, "span_id").unwrap();
        assert_eq!(span_id.len(), 16);

        // No parent since no incoming traceparent
        let parent = metadata_get(&event.metadata, "parent_span_id").unwrap();
        assert_eq!(parent, "");

        // Default flags: not sampled
        let flags = metadata_get(&event.metadata, "trace_flags").unwrap();
        assert_eq!(flags, "00");
    }

    #[test]
    fn test_enabled_parses_incoming_traceparent() {
        let handler = TraceContextRequestHandler::new(true, None);
        let mut event = make_request_event();
        event
            .parts
            .headers
            .insert("traceparent", HeaderValue::from_static(VALID_TRACEPARENT));

        handler.handle(&mut event);

        let trace_id = metadata_get(&event.metadata, "trace_id").unwrap();
        assert_eq!(trace_id, "4bf92f3577b34da6a3ce929d0e0e4736");

        let parent = metadata_get(&event.metadata, "parent_span_id").unwrap();
        assert_eq!(parent, "00f067aa0ba902b7");

        let flags = metadata_get(&event.metadata, "trace_flags").unwrap();
        assert_eq!(flags, "01");

        // span_id should be newly generated, not the incoming one
        let span_id = metadata_get(&event.metadata, "span_id").unwrap();
        assert_ne!(span_id, "00f067aa0ba902b7");
        assert_eq!(span_id.len(), 16);
    }

    #[test]
    fn test_priority_is_minus_95() {
        assert_eq!(TraceContextRequestHandler::new(true, None).priority(), -95);
        assert_eq!(TraceContextResponseHandler::new(true).priority(), -95);
    }

    #[test]
    fn test_response_handler_injects_traceparent() {
        let handler = TraceContextResponseHandler::new(true);
        let metadata = vec![
            (
                "traceparent".into(),
                "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01".into(),
            ),
            ("trace_id".into(), "4bf92f3577b34da6a3ce929d0e0e4736".into()),
            ("span_id".into(), "00f067aa0ba902b7".into()),
            ("trace_flags".into(), "01".into()),
        ];
        let mut event = make_response_event(metadata);

        handler.handle(&mut event);

        let tp = event
            .response
            .headers()
            .get("traceparent")
            .unwrap()
            .to_str()
            .unwrap();
        assert_eq!(
            tp,
            "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"
        );
    }

    #[test]
    fn test_response_handler_disabled_skips() {
        let handler = TraceContextResponseHandler::new(false);
        let metadata = vec![
            (
                "traceparent".into(),
                "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01".into(),
            ),
            ("trace_id".into(), "4bf92f3577b34da6a3ce929d0e0e4736".into()),
            ("span_id".into(), "00f067aa0ba902b7".into()),
            ("trace_flags".into(), "01".into()),
        ];
        let mut event = make_response_event(metadata);

        handler.handle(&mut event);

        assert!(event.response.headers().get("traceparent").is_none());
    }

    #[test]
    fn test_response_handler_injects_tracestate() {
        let handler = TraceContextResponseHandler::new(true);
        let metadata = vec![
            (
                "traceparent".into(),
                "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01".into(),
            ),
            ("trace_id".into(), "4bf92f3577b34da6a3ce929d0e0e4736".into()),
            ("span_id".into(), "00f067aa0ba902b7".into()),
            ("trace_flags".into(), "01".into()),
            ("tracestate".into(), "vendor1=value1,vendor2=value2".into()),
        ];
        let mut event = make_response_event(metadata);

        handler.handle(&mut event);

        let ts = event
            .response
            .headers()
            .get("tracestate")
            .unwrap()
            .to_str()
            .unwrap();
        assert_eq!(ts, "vendor1=value1,vendor2=value2");
    }

    #[test]
    fn test_request_handler_writes_tracestate_to_metadata() {
        let handler = TraceContextRequestHandler::new(true, None);
        let mut event = make_request_event();
        event
            .parts
            .headers
            .insert("traceparent", HeaderValue::from_static(VALID_TRACEPARENT));
        event.parts.headers.insert(
            "tracestate",
            HeaderValue::from_static("vendor1=value1,vendor2=value2"),
        );

        handler.handle(&mut event);

        let ts = metadata_get(&event.metadata, "tracestate").unwrap();
        assert_eq!(ts, "vendor1=value1,vendor2=value2");
    }
}
