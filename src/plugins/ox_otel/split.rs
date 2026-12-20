//! Exports kept under the request size a collector takes.
//!
//! A batch processor bounds an export by how many spans or records it carries,
//! not by their size, and a collector refuses a request over its size limit
//! whole: a burst of long ones, such as errors with their stack traces, would
//! lose every item of the batch. [`Split`] sends a batch whose estimated size
//! is over [`MAX_EXPORT_BYTES`] as several exports, each retried and counted
//! as any export is.

use std::ops::Range;
use std::time::Duration;

use opentelemetry::logs::AnyValue;
use opentelemetry::{Array, KeyValue, Value};
use opentelemetry_sdk::error::OTelSdkResult;
use opentelemetry_sdk::logs::{LogBatch, LogExporter, SdkLogRecord};
use opentelemetry_sdk::trace::{SpanData, SpanExporter};
use opentelemetry_sdk::Resource;

/// The most bytes the spans or log records of one export come to, as
/// [`span_size`] and [`log_record_size`] estimate their encoding. New Relic's
/// OTLP endpoint refuses a request over 10^6 bytes, without saying whether
/// before or after compression; a gRPC server, the OpenTelemetry Collector's
/// included, refuses one over 4 MiB unless configured otherwise. The rest of
/// New Relic's limit is left to the resource and scope a request carries once.
pub(super) const MAX_EXPORT_BYTES: usize = 900_000;

/// Bytes counted for a field besides its text: its tag and length, or a number
/// with its tag, rounded up so that an estimate never comes out below the
/// encoding.
const FIELD: usize = 16;

/// Hands its exporter batches whose estimated size is at most
/// [`MAX_EXPORT_BYTES`], cutting a larger one into runs in order. An item over
/// the limit goes out alone, for the collector to refuse. The runs are all
/// sent; the first error is returned.
#[derive(Debug)]
pub(super) struct Split<E>(E);

impl<E> Split<E> {
    pub(super) fn new(inner: E) -> Self {
        Self(inner)
    }
}

impl<E: SpanExporter> SpanExporter for Split<E> {
    async fn export(&self, batch: Vec<SpanData>) -> OTelSdkResult {
        if batch.iter().map(span_size).sum::<usize>() <= MAX_EXPORT_BYTES {
            return self.0.export(batch).await;
        }
        let runs = runs(batch.iter().map(span_size));
        let mut spans = batch.into_iter();
        let mut result = Ok(());
        for run in runs {
            let outcome = self
                .0
                .export(spans.by_ref().take(run.len()).collect())
                .await;
            result = result.and(outcome);
        }
        result
    }

    fn shutdown_with_timeout(&self, timeout: Duration) -> OTelSdkResult {
        self.0.shutdown_with_timeout(timeout)
    }

    fn shutdown(&self) -> OTelSdkResult {
        self.0.shutdown()
    }

    fn force_flush(&self) -> OTelSdkResult {
        self.0.force_flush()
    }

    fn set_resource(&mut self, resource: &Resource) {
        self.0.set_resource(resource);
    }
}

impl<E: LogExporter> LogExporter for Split<E> {
    async fn export(&self, batch: LogBatch<'_>) -> OTelSdkResult {
        let total: usize = batch
            .iter()
            .map(|(record, _)| log_record_size(record))
            .sum();
        if total <= MAX_EXPORT_BYTES {
            return self.0.export(batch).await;
        }
        let records: Vec<_> = batch.iter().collect();
        let mut result = Ok(());
        for run in runs(records.iter().map(|(record, _)| log_record_size(record))) {
            let outcome = self.0.export(LogBatch::new(&records[run])).await;
            result = result.and(outcome);
        }
        result
    }

    fn shutdown_with_timeout(&self, timeout: Duration) -> OTelSdkResult {
        self.0.shutdown_with_timeout(timeout)
    }

    fn shutdown(&self) -> OTelSdkResult {
        self.0.shutdown()
    }

    fn set_resource(&mut self, resource: &Resource) {
        self.0.set_resource(resource);
    }
}

/// The runs, in order, that items of `sizes` fall into: each adds up to at
/// most [`MAX_EXPORT_BYTES`], or holds a single item.
fn runs(sizes: impl IntoIterator<Item = usize>) -> Vec<Range<usize>> {
    let mut runs = Vec::new();
    let (mut start, mut end, mut total) = (0, 0, 0usize);
    for size in sizes {
        if end > start && total.saturating_add(size) > MAX_EXPORT_BYTES {
            runs.push(start..end);
            (start, total) = (end, 0);
        }
        total = total.saturating_add(size);
        end += 1;
    }
    if end > start {
        runs.push(start..end);
    }
    runs
}

/// At least the bytes `record` is encoded in, less its scope's.
fn log_record_size(record: &SdkLogRecord) -> usize {
    8 * FIELD
        + record.severity_text().map_or(0, str::len)
        + record.event_name().map_or(0, str::len)
        + record.body().map_or(0, any_value_size)
        + record
            .attributes_iter()
            .map(|(key, value)| FIELD + key.as_str().len() + any_value_size(value))
            .sum::<usize>()
}

fn any_value_size(value: &AnyValue) -> usize {
    FIELD
        + match value {
            AnyValue::String(text) => text.as_str().len(),
            AnyValue::Bytes(bytes) => bytes.len(),
            AnyValue::ListAny(values) => values.iter().map(any_value_size).sum(),
            AnyValue::Map(entries) => entries
                .iter()
                .map(|(key, value)| FIELD + key.as_str().len() + any_value_size(value))
                .sum(),
            _ => 0,
        }
}

/// At least the bytes `span` is encoded in, less its scope's.
fn span_size(span: &SpanData) -> usize {
    let status = match &span.status {
        opentelemetry::trace::Status::Error { description } => description.len(),
        _ => 0,
    };
    12 * FIELD
        + span.name.len()
        + span.span_context.trace_state().header().len()
        + status
        + attributes_size(&span.attributes)
        + span
            .events
            .iter()
            .map(|event| 3 * FIELD + event.name.len() + attributes_size(&event.attributes))
            .sum::<usize>()
        + span
            .links
            .iter()
            .map(|link| {
                6 * FIELD
                    + link.span_context.trace_state().header().len()
                    + attributes_size(&link.attributes)
            })
            .sum::<usize>()
}

fn attributes_size(attributes: &[KeyValue]) -> usize {
    attributes
        .iter()
        .map(|kv| FIELD + kv.key.as_str().len() + value_size(&kv.value))
        .sum()
}

fn value_size(value: &Value) -> usize {
    FIELD
        + match value {
            Value::String(text) => text.as_str().len(),
            Value::Array(Array::String(texts)) => {
                texts.iter().map(|text| FIELD + text.as_str().len()).sum()
            }
            Value::Array(Array::Bool(values)) => values.len() * FIELD,
            Value::Array(Array::I64(values)) => values.len() * FIELD,
            Value::Array(Array::F64(values)) => values.len() * FIELD,
            _ => 0,
        }
}

#[cfg(test)]
mod tests {
    use super::*;
    use proptest::prelude::*;

    #[test]
    fn a_batch_under_the_limit_is_one_run() {
        assert_eq!(runs([10, 20, 30]), vec![0..3]);
        assert_eq!(runs([MAX_EXPORT_BYTES]), vec![0..1]);
        assert_eq!(runs([]), Vec::<Range<usize>>::new());
    }

    #[test]
    fn a_run_ends_before_the_item_that_would_take_it_over() {
        let half = MAX_EXPORT_BYTES / 2;
        assert_eq!(runs([half, half, 1, half]), vec![0..2, 2..4]);
    }

    #[test]
    fn an_item_over_the_limit_goes_alone() {
        let over = MAX_EXPORT_BYTES + 1;
        assert_eq!(runs([1, over, 1]), vec![0..1, 1..2, 2..3]);
        assert_eq!(runs([usize::MAX, usize::MAX]), vec![0..1, 1..2]);
    }

    proptest! {
        /// The runs cover every item once, in order; each is under the limit
        /// or a single item; and no run could have taken the next one's first.
        #[test]
        fn runs_partition_the_batch_greedily(
            sizes in prop::collection::vec(
                prop_oneof![
                    0..=MAX_EXPORT_BYTES / 4,
                    Just(0),
                    Just(MAX_EXPORT_BYTES / 2),
                    MAX_EXPORT_BYTES - 2..=MAX_EXPORT_BYTES + 2,
                ],
                0..40,
            ),
        ) {
            let runs = runs(sizes.iter().copied());
            let mut next = 0;
            for (i, run) in runs.iter().enumerate() {
                prop_assert_eq!(run.start, next);
                prop_assert!(run.end > run.start);
                let total: usize = sizes[run.clone()].iter().sum();
                prop_assert!(total <= MAX_EXPORT_BYTES || run.len() == 1, "{:?}", run);
                if let Some(after) = runs.get(i + 1) {
                    prop_assert!(total + sizes[after.start] > MAX_EXPORT_BYTES);
                }
                next = run.end;
            }
            prop_assert_eq!(next, sizes.len());
        }
    }

    #[test]
    fn a_record_is_counted_with_its_body_and_attributes() {
        use opentelemetry::logs::{LogRecord as _, Logger as _, LoggerProvider as _};
        let provider = opentelemetry_sdk::logs::SdkLoggerProvider::builder().build();
        let mut record = provider.logger("t").create_log_record();
        record.set_body(AnyValue::String("b".repeat(1000).into()));
        record.add_attribute("k", "v".repeat(500));
        record.add_attribute("n", 7);
        let text = 1000 + "k".len() + 500 + "n".len();
        assert!(log_record_size(&record) >= text, "{text}");
    }

    #[test]
    fn a_span_is_counted_with_its_name_attributes_events_and_status() {
        use opentelemetry::trace::{Event, SpanContext, SpanId, SpanKind, Status};
        use std::time::UNIX_EPOCH;
        let mut events = opentelemetry_sdk::trace::SpanEvents::default();
        events.events.push(Event::new(
            "e".repeat(50),
            UNIX_EPOCH,
            vec![KeyValue::new("m", "z".repeat(200))],
            0,
        ));
        let span = SpanData {
            span_context: SpanContext::empty_context(),
            parent_span_id: SpanId::INVALID,
            parent_span_is_remote: false,
            span_kind: SpanKind::Internal,
            name: "n".repeat(100).into(),
            start_time: UNIX_EPOCH,
            end_time: UNIX_EPOCH,
            attributes: vec![KeyValue::new("a", "v".repeat(300))],
            dropped_attributes_count: 0,
            events,
            links: Default::default(),
            status: Status::error("s".repeat(40)),
            instrumentation_scope: Default::default(),
        };
        let text = 100 + "a".len() + 300 + 50 + "m".len() + 200 + 40;
        assert!(span_size(&span) >= text, "{text}");
    }
}
