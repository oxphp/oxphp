//! The path from a span that has already ended to the batch span processor.
//!
//! OxPHP builds every span it exports after the fact: its trace and span IDs
//! were handed to PHP and to downstream services while the request ran, and its
//! start and end are known by then. The SDK's tracer since 0.32 always draws
//! its own IDs and takes the end time when a span ends, so these spans do not
//! go through it. The sampler is asked once per request, by [`sampled`], when
//! the request's trace context is created; [`SpanPipeline::end`] applies the
//! span limits to a span of a request it kept and hands it to the processor
//! the way the tracer of `opentelemetry_sdk` 0.33 does for its own spans, once
//! [`ExportQueue`] has room for it.

use std::borrow::Cow;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::Arc;
use std::time::{Duration, SystemTime};

use opentelemetry::trace::{
    Event, SpanContext, SpanId, SpanKind, Status, TraceContextExt, TraceFlags, TraceId, TraceState,
};
use opentelemetry::{Array, Context, InstrumentationScope, KeyValue, StringValue, Value};
use opentelemetry_sdk::error::{OTelSdkError, OTelSdkResult};
use opentelemetry_sdk::trace::{
    BatchConfigBuilder, BatchSpanProcessor, SamplingDecision, ShouldSample, SpanData, SpanEvents,
    SpanExporter, SpanLinks, SpanProcessor,
};
use opentelemetry_sdk::Resource;

use super::export::ExportStats;

/// A span that has ended, of a request the sampler kept.
pub(crate) struct EndedSpan {
    pub name: Cow<'static, str>,
    pub trace_id: TraceId,
    pub span_id: SpanId,
    pub parent: Option<SpanParent>,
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

/// The parent of a span, and where it was made.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum SpanParent {
    /// A span of another process, which the request named in `traceparent`.
    Remote(SpanId),
    /// A span of this process.
    Local(SpanId),
}

/// The limits an exported span is cut to, as the OTel SDK environment
/// variables set them: a limit for spans or span events comes from its own
/// variable, else from the general `OTEL_ATTRIBUTE_*` one where there is one
/// (none for the number of events), else its default.
/// No span is exported with links, so the link variables are not read.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct Limits {
    /// Attributes per span.
    pub attribute_count: u32,
    /// Characters per string attribute value, of a span or of its events;
    /// `None` is no limit.
    pub attribute_value_length: Option<usize>,
    /// Events per span.
    pub event_count: u32,
    /// Attributes per span event.
    pub event_attribute_count: u32,
}

/// The default of every count limit.
const DEFAULT_COUNT_LIMIT: u32 = 128;

impl Default for Limits {
    fn default() -> Self {
        Self {
            attribute_count: DEFAULT_COUNT_LIMIT,
            attribute_value_length: None,
            event_count: DEFAULT_COUNT_LIMIT,
            event_attribute_count: DEFAULT_COUNT_LIMIT,
        }
    }
}

impl Limits {
    pub(crate) fn from_env() -> Self {
        Self::resolve(super::settings::env_var)
    }

    /// The limits `env` sets. A value that is empty or only spaces counts as
    /// unset; one that is not a whole number is logged and counts as unset.
    fn resolve(env: impl Fn(&str) -> Option<String>) -> Self {
        let limit = |name: &str| -> Option<u32> {
            let value = env(name)?;
            let value = value.trim();
            if value.is_empty() {
                return None;
            }
            let parsed = value.parse().ok();
            if parsed.is_none() {
                tracing::warn!(
                    plugin = "otel",
                    env = name,
                    value = %value,
                    "invalid OTel limit, expected a whole number from 0 to 4294967295; ignored"
                );
            }
            parsed
        };
        let general_count = limit("OTEL_ATTRIBUTE_COUNT_LIMIT");
        let general_length = limit("OTEL_ATTRIBUTE_VALUE_LENGTH_LIMIT");
        Self {
            attribute_count: limit("OTEL_SPAN_ATTRIBUTE_COUNT_LIMIT")
                .or(general_count)
                .unwrap_or(DEFAULT_COUNT_LIMIT),
            attribute_value_length: limit("OTEL_SPAN_ATTRIBUTE_VALUE_LENGTH_LIMIT")
                .or(general_length)
                .map(|n| n as usize),
            event_count: limit("OTEL_SPAN_EVENT_COUNT_LIMIT").unwrap_or(DEFAULT_COUNT_LIMIT),
            event_attribute_count: limit("OTEL_EVENT_ATTRIBUTE_COUNT_LIMIT")
                .or(general_count)
                .unwrap_or(DEFAULT_COUNT_LIMIT),
        }
    }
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

/// The spans handed to the batch processor and not yet to its exporter.
///
/// The processor drops a span that finds its queue full and keeps the count to
/// itself: opentelemetry_sdk 0.33.1 logs the first drop, and the total only at
/// shutdown. A span is admitted here first, against the same size. The
/// processor's queue never holds more spans than this count, so it never fills,
/// and a span that does not fit is dropped here, where it is counted.
#[derive(Debug)]
struct ExportQueue {
    capacity: usize,
    queued: AtomicUsize,
    stats: Arc<ExportStats>,
    warned: AtomicBool,
}

impl ExportQueue {
    fn new(capacity: usize, stats: Arc<ExportStats>) -> Self {
        Self {
            capacity,
            queued: AtomicUsize::new(0),
            stats,
            warned: AtomicBool::new(false),
        }
    }

    /// Take a place for one span: false, and counted, when there is none.
    fn admit(&self) -> bool {
        let admitted = self
            .queued
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |queued| {
                (queued < self.capacity).then_some(queued + 1)
            })
            .is_ok();
        if !admitted {
            self.stats.queue_full();
            if !self.warned.swap(true, Ordering::Relaxed) {
                tracing::warn!(
                    plugin = "otel",
                    queue_size = self.capacity,
                    "OTel export queue is full, spans are dropped; \
                     oxphp_otel_export_queue_dropped_spans_total counts them, \
                     and this is logged once"
                );
            }
        }
        admitted
    }

    /// `count` admitted spans have left the processor's queue for its exporter.
    fn taken(&self, count: usize) {
        let _ = self
            .queued
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |queued| {
                debug_assert!(queued >= count, "{count} spans taken, {queued} queued");
                // Saturating: a count gone below zero would wrap and fill
                // the queue for good.
                Some(queued.saturating_sub(count))
            });
    }
}

/// The exporter the batch processor hands its batches to: tells the queue a
/// batch has left it, then hands the batch on.
#[derive(Debug)]
struct Dequeued<E> {
    inner: E,
    queue: Arc<ExportQueue>,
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

/// The span limits and the processor that every exported span passes
/// through, with the processor's resource already set.
#[derive(Debug)]
pub(crate) struct SpanPipeline {
    processor: Box<dyn SpanProcessor>,
    queue: Arc<ExportQueue>,
    limits: Limits,
    shut_down: AtomicBool,
}

impl SpanPipeline {
    /// A pipeline over `processor`, which takes every span it is handed.
    #[cfg(test)]
    pub(crate) fn new(
        processor: impl SpanProcessor + 'static,
        resource: &Resource,
        limits: Limits,
    ) -> Self {
        let queue = ExportQueue::new(usize::MAX, Arc::default());
        Self::with_queue(processor, Arc::new(queue), resource, limits)
    }

    /// A pipeline over a batch processor exporting through `exporter`, whose
    /// queue holds `queue_size` spans and whose exports carry up to
    /// `batch_size`, cut to `queue_size`. The processor's other settings come
    /// from the `OTEL_BSP_*` variables, as the SDK reads them. A span that
    /// finds the queue full is counted in `stats`.
    pub(super) fn batched(
        exporter: impl SpanExporter + 'static,
        queue_size: usize,
        batch_size: usize,
        stats: Arc<ExportStats>,
        resource: &Resource,
        limits: Limits,
    ) -> Self {
        let queue = Arc::new(ExportQueue::new(queue_size, stats));
        let exporter = Dequeued {
            inner: exporter,
            queue: Arc::clone(&queue),
        };
        let config = BatchConfigBuilder::default()
            .with_max_queue_size(queue_size)
            .with_max_export_batch_size(batch_size)
            .build();
        let processor = BatchSpanProcessor::builder(exporter)
            .with_batch_config(config)
            .build();
        Self::with_queue(processor, queue, resource, limits)
    }

    fn with_queue(
        mut processor: impl SpanProcessor + 'static,
        queue: Arc<ExportQueue>,
        resource: &Resource,
        limits: Limits,
    ) -> Self {
        processor.set_resource(resource);
        Self {
            processor: Box::new(processor),
            queue,
            limits,
            shut_down: AtomicBool::new(false),
        }
    }

    /// Hand `span` to the processor, sampled. A call that starts once
    /// [`Self::shutdown`] has returned hands it nothing.
    pub(crate) fn end(&self, scope: &InstrumentationScope, span: EndedSpan) {
        if self.shut_down.load(Ordering::Relaxed) || !self.queue.admit() {
            return;
        }

        let mut attributes = span.attributes;
        let dropped_attributes_count = truncate(&mut attributes, self.limits.attribute_count);

        let mut events = span.events;
        let mut span_events = SpanEvents::default();
        span_events.dropped_count = truncate(&mut events, self.limits.event_count);
        for event in &mut events {
            event.dropped_attributes_count =
                truncate(&mut event.attributes, self.limits.event_attribute_count);
        }
        if let Some(max) = self.limits.attribute_value_length {
            shorten_values(&mut attributes, max);
            for event in &mut events {
                shorten_values(&mut event.attributes, max);
            }
        }
        span_events.events = events;

        let (parent_span_id, parent_span_is_remote) = match span.parent {
            Some(SpanParent::Remote(id)) => (id, true),
            Some(SpanParent::Local(id)) => (id, false),
            None => (SpanId::INVALID, false),
        };

        self.processor.on_end(SpanData {
            span_context: SpanContext::new(
                span.trace_id,
                span.span_id,
                TraceFlags::SAMPLED,
                false,
                span.trace_state,
            ),
            parent_span_id,
            parent_span_is_remote,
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

/// Cut every string value of `attributes`, and every string of a string
/// array, to its first `max` characters (OTel SDK "Attribute Limits": a
/// character counts as 1). No other value is cut.
fn shorten_values(attributes: &mut [KeyValue], max: usize) {
    for attribute in attributes {
        match &mut attribute.value {
            Value::String(value) => shorten(value, max),
            Value::Array(Array::String(values)) => {
                values.iter_mut().for_each(|value| shorten(value, max));
            }
            _ => {}
        }
    }
}

fn shorten(value: &mut StringValue, max: usize) {
    let text = value.as_str();
    // A string has no more characters than bytes.
    if text.len() <= max {
        return;
    }
    if let Some((end, _)) = text.char_indices().nth(max) {
        *value = text[..end].to_owned().into();
    }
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
                Limits::default(),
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
    use opentelemetry_sdk::trace::{Sampler, SdkTracerProvider, SpanLimits};

    const TRACE: TraceId = TraceId::from_bytes([7; 16]);
    const PARENT: SpanId = SpanId::from_bytes([3; 8]);
    const SPAN: SpanId = SpanId::from_bytes([5; 8]);

    fn limits() -> Limits {
        Limits {
            attribute_count: 2,
            event_count: 1,
            event_attribute_count: 1,
            ..Limits::default()
        }
    }

    /// The same limits, for the SDK's tracer.
    fn sdk_limits() -> SpanLimits {
        let limits = limits();
        SpanLimits {
            max_attributes_per_span: limits.attribute_count,
            max_events_per_span: limits.event_count,
            max_attributes_per_event: limits.event_attribute_count,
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
            parent: parent.map(SpanParent::Remote),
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
            .with_span_limits(sdk_limits())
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

    /// The SDK's tracer records a parent made in this process as local
    /// (`opentelemetry_sdk` 0.33, `trace/tracer.rs`), and so does the
    /// pipeline for a span whose parent is one of OxPHP's own.
    #[test]
    fn a_span_whose_parent_was_made_here_has_a_local_parent_as_with_the_sdk_tracer() {
        let captured = Captured::default();
        let provider = SdkTracerProvider::builder()
            .with_span_processor(captured.clone())
            .build();
        let tracer = provider.tracer("oxphp");
        let parent = tracer.start("parent");
        let cx = Context::new().with_span(parent);
        tracer.start_with_context("child", &cx).end();
        let sdk_child = captured.spans.lock().unwrap()[0].clone();

        let ours = Captured::default();
        let mut span = input(None);
        span.parent = Some(SpanParent::Local(PARENT));
        ours.pipeline()
            .end(&InstrumentationScope::builder("oxphp").build(), span);
        let ours = ours.spans.lock().unwrap()[0].clone();

        assert!(sdk_child.parent_span_id != SpanId::INVALID);
        assert!(!sdk_child.parent_span_is_remote);
        assert_eq!(ours.parent_span_id, PARENT);
        assert_eq!(ours.parent_span_is_remote, sdk_child.parent_span_is_remote);
    }

    /// OTel SDK "Attribute Limits": a string longer than the limit, counted
    /// in characters, is cut to it, as is each string of a string array, on
    /// the span and on its events; no other value is.
    #[test]
    fn the_value_length_limit_cuts_strings_by_characters_on_spans_and_events() {
        let captured = Captured::default();
        let pipeline = SpanPipeline::new(
            captured.clone(),
            &Resource::builder_empty().build(),
            Limits {
                attribute_value_length: Some(3),
                ..Limits::default()
            },
        );
        let mut span = input(None);
        let strings = |values: &[&str]| {
            Value::Array(Array::String(
                values.iter().map(|v| v.to_string().into()).collect(),
            ))
        };
        span.attributes = vec![
            KeyValue::new("long", "éééé"),
            KeyValue::new("fits", "abc"),
            KeyValue::new("number", 123456),
            KeyValue::new("strings", strings(&["abcd", "ab"])),
        ];
        span.events = vec![Event::new(
            "exception",
            span.start_time,
            vec![KeyValue::new("exception.message", "message")],
            0,
        )];
        pipeline.end(&InstrumentationScope::builder("oxphp").build(), span);

        let span = captured.spans.lock().unwrap()[0].clone();
        assert_eq!(
            span.attributes,
            vec![
                KeyValue::new("long", "ééé"),
                KeyValue::new("fits", "abc"),
                KeyValue::new("number", 123456),
                KeyValue::new("strings", strings(&["abc", "ab"])),
            ]
        );
        assert_eq!(
            span.events[0].attributes,
            vec![KeyValue::new("exception.message", "mes")]
        );
        assert_eq!(span.dropped_attributes_count, 0);
    }

    /// OTel SDK "Attribute Limits": a model-specific limit is used when set,
    /// else the general one, else the default; links are never exported, so
    /// their limits are not read.
    #[test]
    fn a_limit_comes_from_its_own_variable_then_the_general_one_then_the_default() {
        let resolve = |vars: &[(&str, &str)]| {
            Limits::resolve(|name| {
                vars.iter()
                    .find(|(n, _)| *n == name)
                    .map(|(_, v)| v.to_string())
            })
        };
        assert_eq!(resolve(&[]), Limits::default());
        assert_eq!(
            resolve(&[
                ("OTEL_ATTRIBUTE_COUNT_LIMIT", "64"),
                ("OTEL_ATTRIBUTE_VALUE_LENGTH_LIMIT", "4095"),
            ]),
            Limits {
                attribute_count: 64,
                attribute_value_length: Some(4095),
                event_count: 128,
                event_attribute_count: 64,
            }
        );
        assert_eq!(
            resolve(&[
                ("OTEL_ATTRIBUTE_COUNT_LIMIT", "64"),
                ("OTEL_ATTRIBUTE_VALUE_LENGTH_LIMIT", "4095"),
                ("OTEL_SPAN_ATTRIBUTE_COUNT_LIMIT", "10"),
                ("OTEL_SPAN_ATTRIBUTE_VALUE_LENGTH_LIMIT", " 0 "),
                ("OTEL_SPAN_EVENT_COUNT_LIMIT", "5"),
                ("OTEL_EVENT_ATTRIBUTE_COUNT_LIMIT", "3"),
            ]),
            Limits {
                attribute_count: 10,
                attribute_value_length: Some(0),
                event_count: 5,
                event_attribute_count: 3,
            }
        );
        // An invalid or blank value counts as unset.
        assert_eq!(
            resolve(&[
                ("OTEL_ATTRIBUTE_COUNT_LIMIT", "64"),
                ("OTEL_SPAN_ATTRIBUTE_COUNT_LIMIT", "-1"),
                ("OTEL_EVENT_ATTRIBUTE_COUNT_LIMIT", " "),
                ("OTEL_SPAN_ATTRIBUTE_VALUE_LENGTH_LIMIT", "4k"),
            ]),
            Limits {
                attribute_count: 64,
                attribute_value_length: None,
                event_count: 128,
                event_attribute_count: 64,
            }
        );
    }

    struct Writer(std::sync::Arc<std::sync::Mutex<Vec<u8>>>);

    impl std::io::Write for Writer {
        fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
            self.0.lock().unwrap().extend_from_slice(buf);
            Ok(buf.len())
        }
        fn flush(&mut self) -> std::io::Result<()> {
            Ok(())
        }
    }

    /// A blank limit is as good as unset, as for every other `OTEL_*`
    /// variable, and says nothing; one that is not a number is logged with
    /// its variable's name.
    #[test]
    fn only_a_limit_that_is_not_a_number_is_logged() {
        let logged = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
        let writer = logged.clone();
        let subscriber = tracing_subscriber::fmt()
            .with_writer(move || Writer(writer.clone()))
            .with_ansi(false)
            .finish();
        tracing::subscriber::with_default(subscriber, || {
            Limits::resolve(|name| match name {
                "OTEL_ATTRIBUTE_COUNT_LIMIT" => Some("  ".into()),
                "OTEL_SPAN_EVENT_COUNT_LIMIT" => Some("ten".into()),
                _ => None,
            })
        });

        let out = String::from_utf8(logged.lock().unwrap().clone()).unwrap();
        assert!(out.contains("env=\"OTEL_SPAN_EVENT_COUNT_LIMIT\""), "{out}");
        assert!(!out.contains("OTEL_ATTRIBUTE_COUNT_LIMIT"), "{out}");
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
