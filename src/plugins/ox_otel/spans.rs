//! The path from a span that has already ended to the batch span processor.
//!
//! OxPHP builds every span it exports after the fact: its trace and span IDs
//! were handed to PHP and to downstream services while the request ran, and its
//! start and end are known by then. The SDK's tracer since 0.32 always draws
//! its own IDs and takes the end time when a span ends, so these spans do not
//! go through it. [`SpanPipeline::end`] samples them, applies the span limits
//! and hands them to the processor the way the tracer of
//! `opentelemetry_sdk` 0.33 does for its own spans.

use std::borrow::Cow;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::SystemTime;

use opentelemetry::trace::{
    Event, SpanContext, SpanId, SpanKind, Status, TraceContextExt, TraceFlags, TraceId, TraceState,
};
use opentelemetry::{Context, InstrumentationScope, KeyValue};
use opentelemetry_sdk::error::{OTelSdkError, OTelSdkResult};
use opentelemetry_sdk::trace::{
    Sampler, SamplingDecision, ShouldSample, SpanData, SpanEvents, SpanLimits, SpanLinks,
    SpanProcessor,
};
use opentelemetry_sdk::Resource;

/// A span that has ended.
pub(crate) struct EndedSpan {
    pub name: Cow<'static, str>,
    pub trace_id: TraceId,
    pub span_id: SpanId,
    pub kind: SpanKind,
    pub start_time: SystemTime,
    pub end_time: SystemTime,
    pub attributes: Vec<KeyValue>,
    pub events: Vec<Event>,
    pub status: Status,
    pub sampling: Sampling,
}

/// Who decides whether a [`EndedSpan`] is sampled.
pub(crate) enum Sampling {
    /// The sampler, for a span with a parent, given as that parent's ID and
    /// trace flags. The sampler sees the parent as remote, and the span
    /// records it as remote too, even when it was built in this process.
    Remote {
        parent_span_id: SpanId,
        flags: TraceFlags,
    },
    /// The sampler, for a span with no parent.
    Root,
    /// Nobody: a span with no parent that is sampled without asking.
    Sampled,
}

/// The sampler, the span limits and the processor that every exported span
/// passes through, with the processor's resource already set.
#[derive(Debug)]
pub(crate) struct SpanPipeline {
    processor: Box<dyn SpanProcessor>,
    sampler: Sampler,
    limits: SpanLimits,
    shut_down: AtomicBool,
}

impl SpanPipeline {
    pub(crate) fn new(
        mut processor: impl SpanProcessor + 'static,
        sampler: Sampler,
        resource: &Resource,
        limits: SpanLimits,
    ) -> Self {
        processor.set_resource(resource);
        Self {
            processor: Box::new(processor),
            sampler,
            limits,
            shut_down: AtomicBool::new(false),
        }
    }

    /// Hand `span` to the processor unless the sampler drops it. A span the
    /// sampler records without sampling reaches the processor marked
    /// unsampled, as from the SDK's tracer. A call that starts once
    /// [`Self::shutdown`] has returned hands it nothing.
    pub(crate) fn end(&self, scope: &InstrumentationScope, span: EndedSpan) {
        if self.shut_down.load(Ordering::Relaxed) {
            return;
        }
        let (parent, parent_span_id, flags) = match span.sampling {
            Sampling::Remote {
                parent_span_id,
                flags,
            } => {
                let parent = SpanContext::new(
                    span.trace_id,
                    parent_span_id,
                    flags,
                    true,
                    TraceState::default(),
                );
                (Some(parent), parent_span_id, flags)
            }
            Sampling::Root | Sampling::Sampled => (None, SpanId::INVALID, TraceFlags::default()),
        };

        let (decision, extra_attributes, trace_state) = if let Sampling::Sampled = span.sampling {
            (
                SamplingDecision::RecordAndSample,
                Vec::new(),
                TraceState::default(),
            )
        } else {
            let cx = match &parent {
                Some(parent) => Context::new().with_remote_span_context(parent.clone()),
                None => Context::new(),
            };
            let result = self.sampler.should_sample(
                Some(&cx),
                span.trace_id,
                &span.name,
                &span.kind,
                &span.attributes,
                &[],
            );
            (result.decision, result.attributes, result.trace_state)
        };
        let flags = match decision {
            SamplingDecision::RecordAndSample => flags.with_sampled(true),
            SamplingDecision::RecordOnly => flags.with_sampled(false),
            SamplingDecision::Drop => return,
        };

        let mut attributes = span.attributes;
        attributes.extend(extra_attributes);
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
            span_context: SpanContext::new(span.trace_id, span.span_id, flags, false, trace_state),
            parent_span_id,
            parent_span_is_remote: parent.is_some(),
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
        /// A pipeline that hands every span `sampler` keeps to this
        /// processor, with the SDK's default span limits.
        pub(crate) fn pipeline(&self, sampler: Sampler) -> SpanPipeline {
            SpanPipeline::new(
                self.clone(),
                sampler,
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
    use opentelemetry_sdk::trace::SdkTracerProvider;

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

    fn input(sampling: Sampling) -> EndedSpan {
        let start = UNIX_EPOCH + Duration::from_secs(10);
        EndedSpan {
            name: "GET /orders".into(),
            trace_id: TRACE,
            span_id: SPAN,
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
            sampling,
        }
    }

    fn through_pipeline(sampler: Sampler, sampling: Sampling) -> Vec<SpanData> {
        let captured = Captured::default();
        let pipeline = SpanPipeline::new(
            captured.clone(),
            sampler,
            &Resource::builder_empty().build(),
            limits(),
        );
        pipeline.end(
            &InstrumentationScope::builder("oxphp").build(),
            input(sampling),
        );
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
        let input = input(Sampling::Root);
        let cx = match parent {
            Some(flags) => Context::new().with_remote_span_context(SpanContext::new(
                TRACE,
                PARENT,
                flags,
                true,
                TraceState::default(),
            )),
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

    /// Records without sampling: the span reaches a processor, unsampled.
    #[derive(Debug, Clone)]
    struct RecordOnly;

    impl ShouldSample for RecordOnly {
        fn should_sample(
            &self,
            _: Option<&Context>,
            _: TraceId,
            _: &str,
            _: &SpanKind,
            _: &[KeyValue],
            _: &[opentelemetry::trace::Link],
        ) -> opentelemetry_sdk::trace::SamplingResult {
            opentelemetry_sdk::trace::SamplingResult {
                decision: SamplingDecision::RecordOnly,
                attributes: Vec::new(),
                trace_state: TraceState::default(),
            }
        }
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
            (
                Sampler::TraceIdRatioBased(0.0),
                Some(TraceFlags::SAMPLED),
                0,
            ),
            (Sampler::ParentBased(Box::new(RecordOnly)), None, 1),
        ] {
            let what = format!("{sampler:?}, parent {parent:?}");
            let sampling = match parent {
                Some(flags) => Sampling::Remote {
                    parent_span_id: PARENT,
                    flags,
                },
                None => Sampling::Root,
            };
            let ours = through_pipeline(sampler.clone(), sampling);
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
    fn a_sampled_span_skips_the_sampler() {
        let spans = through_pipeline(Sampler::AlwaysOff, Sampling::Sampled);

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
            Sampler::AlwaysOn,
            &Resource::builder_empty().build(),
            limits(),
        );
        let scope = InstrumentationScope::builder("oxphp").build();

        pipeline.shutdown().unwrap();
        pipeline.end(&scope, input(Sampling::Sampled));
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
            Sampler::AlwaysOn,
            &Resource::builder_empty().build(),
            limits(),
        ));

        assert_eq!(captured.shutdowns.load(Ordering::SeqCst), 1);
    }
}
