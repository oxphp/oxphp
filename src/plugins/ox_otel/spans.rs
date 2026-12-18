//! The path from a span that has already ended to the batch span processor.
//!
//! OxPHP builds every span it exports after the fact: its trace and span IDs
//! were handed to PHP and to downstream services while the request ran, and its
//! start and end are known by then. The SDK's tracer since 0.32 always draws
//! its own IDs and takes the end time when a span ends, so these spans do not
//! go through it. The sampler is asked once per request, by [`sampled`], when
//! the request's trace context is created; [`SpanPipeline::end`] applies the
//! span limits to a span of a request it kept and hands it to the processor
//! the way the tracer of `opentelemetry_sdk` 0.33 does for its own spans.

use std::borrow::Cow;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::SystemTime;

use opentelemetry::trace::{
    Event, SpanContext, SpanId, SpanKind, Status, TraceContextExt, TraceFlags, TraceId, TraceState,
};
use opentelemetry::{Context, InstrumentationScope, KeyValue};
use opentelemetry_sdk::error::{OTelSdkError, OTelSdkResult};
use opentelemetry_sdk::trace::{
    SamplingDecision, ShouldSample, SpanData, SpanEvents, SpanLimits, SpanLinks, SpanProcessor,
};
use opentelemetry_sdk::Resource;

/// A span that has ended, of a request the sampler kept.
pub(crate) struct EndedSpan {
    pub name: Cow<'static, str>,
    pub trace_id: TraceId,
    pub span_id: SpanId,
    /// Recorded as a remote parent, even when it was built in this process.
    pub parent_span_id: Option<SpanId>,
    /// The request's incoming `tracestate`: what the SDK's samplers return
    /// as a span's trace state, the parent's.
    pub trace_state: TraceState,
    pub kind: SpanKind,
    pub start_time: SystemTime,
    pub end_time: SystemTime,
    pub attributes: Vec<KeyValue>,
    pub events: Vec<Event>,
    pub status: Status,
}

/// Whether `sampler` keeps a server span of trace `trace_id`, asked as the
/// SDK's tracer asks about a span when it starts, with `parent`, if any, as a
/// remote span context. The span's name, attributes and links are not
/// passed: the samplers the SDK offers read none of them, answer only
/// `RecordAndSample` or `Drop`, and add no attributes. Building the name
/// would cost every request two allocations.
pub(crate) fn sampled(
    sampler: &impl ShouldSample,
    trace_id: TraceId,
    parent: Option<SpanContext>,
) -> bool {
    let cx = match parent {
        Some(parent) => Context::new().with_remote_span_context(parent),
        None => Context::new(),
    };
    sampler
        .should_sample(Some(&cx), trace_id, "", &SpanKind::Server, &[], &[])
        .decision
        == SamplingDecision::RecordAndSample
}

/// A `tracestate` value as a [`TraceState`]; empty when there is none or
/// it does not parse, as the SDK's W3C propagator reads one.
pub(crate) fn trace_state(tracestate: Option<&str>) -> TraceState {
    tracestate
        .and_then(|value| value.parse().ok())
        .unwrap_or_default()
}

/// The span limits and the processor that every exported span passes
/// through, with the processor's resource already set.
#[derive(Debug)]
pub(crate) struct SpanPipeline {
    processor: Box<dyn SpanProcessor>,
    limits: SpanLimits,
    shut_down: AtomicBool,
}

impl SpanPipeline {
    pub(crate) fn new(
        mut processor: impl SpanProcessor + 'static,
        resource: &Resource,
        limits: SpanLimits,
    ) -> Self {
        processor.set_resource(resource);
        Self {
            processor: Box::new(processor),
            limits,
            shut_down: AtomicBool::new(false),
        }
    }

    /// Hand `span` to the processor, sampled. A call that starts once
    /// [`Self::shutdown`] has returned hands it nothing.
    pub(crate) fn end(&self, scope: &InstrumentationScope, span: EndedSpan) {
        if self.shut_down.load(Ordering::Relaxed) {
            return;
        }

        let mut attributes = span.attributes;
        let dropped_attributes_count =
            truncate(&mut attributes, self.limits.max_attributes_per_span);

        let mut events = span.events;
        let mut span_events = SpanEvents::default();
        span_events.dropped_count = truncate(&mut events, self.limits.max_events_per_span);
        for event in &mut events {
            event.dropped_attributes_count =
                truncate(&mut event.attributes, self.limits.max_attributes_per_event);
        }
        span_events.events = events;

        self.processor.on_end(SpanData {
            span_context: SpanContext::new(
                span.trace_id,
                span.span_id,
                TraceFlags::SAMPLED,
                false,
                span.trace_state,
            ),
            parent_span_id: span.parent_span_id.unwrap_or(SpanId::INVALID),
            parent_span_is_remote: span.parent_span_id.is_some(),
            span_kind: span.kind,
            name: span.name,
            start_time: span.start_time,
            end_time: span.end_time,
            attributes,
            dropped_attributes_count,
            events: span_events,
            links: SpanLinks::default(),
            status: span.status,
            instrumentation_scope: scope.clone(),
        });
    }

    #[cfg(test)]
    pub(crate) fn force_flush(&self) -> OTelSdkResult {
        self.processor.force_flush()
    }

    /// Export what the processor holds and stop it. Only the first call does
    /// anything; later ones answer [`OTelSdkError::AlreadyShutdown`].
    pub(crate) fn shutdown(&self) -> OTelSdkResult {
        if self.shut_down.swap(true, Ordering::SeqCst) {
            return Err(OTelSdkError::AlreadyShutdown);
        }
        self.processor.shutdown()
    }
}

/// A batch processor that is dropped stops its worker thread without exporting
/// the spans it still holds, so a pipeline dropped without
/// [`SpanPipeline::shutdown`] shuts down here, as the SDK's provider does.
impl Drop for SpanPipeline {
    fn drop(&mut self) {
        if !self.shut_down.load(Ordering::Relaxed) {
            let _ = self.shutdown();
        }
    }
}

/// Keep the first `limit` items and say how many were dropped.
fn truncate<T>(items: &mut Vec<T>, limit: u32) -> u32 {
    let limit = limit as usize;
    let dropped = items.len().saturating_sub(limit);
    items.truncate(limit);
    dropped as u32
}

/// A processor for tests: it keeps the spans it is handed, so a test can
/// read what a handler put on them.
#[cfg(test)]
pub(crate) mod testing {
    use super::*;
    use std::sync::atomic::AtomicUsize;
    use std::sync::{Arc, Mutex};

    /// Keeps the spans it is handed and counts its shutdowns.
    #[derive(Debug, Clone, Default)]
    pub(crate) struct Captured {
        pub(crate) spans: Arc<Mutex<Vec<SpanData>>>,
        pub(crate) shutdowns: Arc<AtomicUsize>,
    }

    impl Captured {
        /// A pipeline that hands every span to this processor, with the
        /// SDK's default span limits.
        pub(crate) fn pipeline(&self) -> SpanPipeline {
            SpanPipeline::new(
                self.clone(),
                &Resource::builder_empty().build(),
                SpanLimits::default(),
            )
        }
    }

    impl SpanProcessor for Captured {
        fn on_start(&self, _: &mut opentelemetry_sdk::trace::Span, _: &Context) {}

        fn on_end(&self, span: SpanData) {
            self.spans.lock().unwrap().push(span);
        }

        fn force_flush(&self) -> OTelSdkResult {
            Ok(())
        }

        fn shutdown_with_timeout(&self, _: std::time::Duration) -> OTelSdkResult {
            self.shutdowns.fetch_add(1, Ordering::SeqCst);
            Ok(())
        }
    }
}

#[cfg(test)]
mod tests {
    use super::testing::Captured;
    use super::*;
    use std::time::{Duration, UNIX_EPOCH};

    use opentelemetry::trace::{Span as _, SpanBuilder, Tracer as _, TracerProvider as _};
    use opentelemetry_sdk::trace::{Sampler, SdkTracerProvider};

    const TRACE: TraceId = TraceId::from_bytes([7; 16]);
    const PARENT: SpanId = SpanId::from_bytes([3; 8]);
    const SPAN: SpanId = SpanId::from_bytes([5; 8]);

    fn limits() -> SpanLimits {
        SpanLimits {
            max_attributes_per_span: 2,
            max_events_per_span: 1,
            max_attributes_per_event: 1,
            ..SpanLimits::default()
        }
    }

    fn state() -> TraceState {
        TraceState::from_key_value([("vendor", "value")]).unwrap()
    }

    /// The span the tests end, with `parent` as its remote parent and that
    /// parent's trace state, or with neither.
    fn input(parent: Option<SpanId>) -> EndedSpan {
        let start = UNIX_EPOCH + Duration::from_secs(10);
        EndedSpan {
            name: "GET /orders".into(),
            trace_id: TRACE,
            span_id: SPAN,
            parent_span_id: parent,
            trace_state: parent.map_or_else(TraceState::default, |_| state()),
            kind: SpanKind::Server,
            start_time: start,
            end_time: start + Duration::from_millis(15),
            attributes: vec![
                KeyValue::new("a", 1),
                KeyValue::new("b", 2),
                KeyValue::new("c", 3),
            ],
            events: vec![
                Event::new(
                    "exception",
                    start,
                    vec![KeyValue::new("x", 1), KeyValue::new("y", 2)],
                    0,
                ),
                Event::new("dropped", start, Vec::new(), 0),
            ],
            status: Status::error("HTTP 500"),
        }
    }

    /// The remote parent the tests give a span, sampled as `flags` say.
    fn parent_context(flags: TraceFlags) -> SpanContext {
        SpanContext::new(TRACE, PARENT, flags, true, state())
    }

    /// What reaches the processor when `sampler` is asked about the span as
    /// a request is, and the pipeline ends it if the sampler keeps it.
    fn through_pipeline(sampler: Sampler, parent: Option<TraceFlags>) -> Vec<SpanData> {
        let captured = Captured::default();
        let pipeline = SpanPipeline::new(
            captured.clone(),
            &Resource::builder_empty().build(),
            limits(),
        );
        let span = input(parent.map(|_| PARENT));
        if sampled(&sampler, TRACE, parent.map(parent_context)) {
            pipeline.end(&InstrumentationScope::builder("oxphp").build(), span);
        }
        let spans = captured.spans.lock().unwrap().clone();
        spans
    }

    /// The same span, built by the SDK's own tracer: it draws its own span ID,
    /// and its own trace ID for a span without a parent.
    fn through_sdk_tracer(sampler: Sampler, parent: Option<TraceFlags>) -> Vec<SpanData> {
        let captured = Captured::default();
        let provider = SdkTracerProvider::builder()
            .with_span_processor(captured.clone())
            .with_sampler(sampler)
            .with_span_limits(limits())
            .build();
        let tracer = provider.tracer("oxphp");
        let input = input(None);
        let cx = match parent {
            Some(flags) => Context::new().with_remote_span_context(parent_context(flags)),
            None => Context::new(),
        };
        let mut span = tracer.build_with_context(
            SpanBuilder::from_name(input.name)
                .with_kind(input.kind)
                .with_start_time(input.start_time)
                .with_attributes(input.attributes)
                .with_events(input.events),
            &cx,
        );
        span.set_status(input.status);
        span.end_with_timestamp(input.end_time);
        let spans = captured.spans.lock().unwrap().clone();
        spans
    }

    /// `span` with the IDs the SDK's tracer draws for itself left out.
    fn without_drawn_ids(mut span: SpanData) -> SpanData {
        let cx = &span.span_context;
        span.span_context = SpanContext::new(
            TraceId::INVALID,
            SpanId::INVALID,
            cx.trace_flags(),
            cx.is_remote(),
            cx.trace_state().clone(),
        );
        span
    }

    #[test]
    fn a_span_comes_out_as_the_sdk_tracer_builds_it_from_the_same_input() {
        let parent_based = || Sampler::ParentBased(Box::new(Sampler::AlwaysOn));
        // (sampler, the parent's trace flags, how many spans come out)
        for (sampler, parent, exported) in [
            (parent_based(), Some(TraceFlags::SAMPLED), 1),
            (parent_based(), Some(TraceFlags::default()), 0),
            (parent_based(), None, 1),
            (Sampler::AlwaysOff, None, 0),
            (Sampler::AlwaysOn, Some(TraceFlags::default()), 1),
            (
                Sampler::TraceIdRatioBased(0.0),
                Some(TraceFlags::SAMPLED),
                0,
            ),
        ] {
            let what = format!("{sampler:?}, parent {parent:?}");
            let ours = through_pipeline(sampler.clone(), parent);
            let sdk = through_sdk_tracer(sampler, parent);

            assert_eq!(ours.len(), exported, "{what}");
            assert_eq!(
                ours.iter()
                    .cloned()
                    .map(without_drawn_ids)
                    .collect::<Vec<_>>(),
                sdk.into_iter().map(without_drawn_ids).collect::<Vec<_>>(),
                "{what}"
            );
            for span in &ours {
                assert_eq!(span.span_context.trace_id(), TRACE, "{what}");
                assert_eq!(span.span_context.span_id(), SPAN, "{what}");
            }
        }
    }

    #[test]
    fn a_tracestate_that_does_not_parse_is_an_empty_trace_state() {
        assert_eq!(trace_state(Some("a=1,b=2")).header(), "a=1,b=2");
        assert_eq!(trace_state(Some("no separator")), TraceState::default());
        assert_eq!(trace_state(None), TraceState::default());
    }

    #[test]
    fn the_span_limits_apply_to_a_span_without_a_parent() {
        let captured = Captured::default();
        SpanPipeline::new(
            captured.clone(),
            &Resource::builder_empty().build(),
            limits(),
        )
        .end(&InstrumentationScope::builder("oxphp").build(), input(None));

        let spans = captured.spans.lock().unwrap().clone();
        assert_eq!(spans.len(), 1);
        let span = &spans[0];
        assert!(span.span_context.is_sampled());
        assert_eq!(span.parent_span_id, SpanId::INVALID);
        assert!(!span.parent_span_is_remote);
        assert_eq!(span.dropped_attributes_count, 1);
        assert_eq!(span.events.dropped_count, 1);
        assert_eq!(span.events[0].dropped_attributes_count, 1);
    }

    #[test]
    fn nothing_reaches_the_processor_after_shutdown_and_it_shuts_down_once() {
        let captured = Captured::default();
        let pipeline = SpanPipeline::new(
            captured.clone(),
            &Resource::builder_empty().build(),
            limits(),
        );
        let scope = InstrumentationScope::builder("oxphp").build();

        pipeline.shutdown().unwrap();
        pipeline.end(&scope, input(None));
        assert!(matches!(
            pipeline.shutdown(),
            Err(OTelSdkError::AlreadyShutdown)
        ));
        drop(pipeline);

        assert!(captured.spans.lock().unwrap().is_empty());
        assert_eq!(captured.shutdowns.load(Ordering::SeqCst), 1);
    }

    #[test]
    fn a_pipeline_dropped_without_shutdown_shuts_its_processor_down() {
        let captured = Captured::default();
        drop(SpanPipeline::new(
            captured.clone(),
            &Resource::builder_empty().build(),
            limits(),
        ));

        assert_eq!(captured.shutdowns.load(Ordering::SeqCst), 1);
    }
}
