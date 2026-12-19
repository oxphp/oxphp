//! The request duration metric, `http.server.request.duration` of the HTTP
//! server conventions, exported over OTLP by the SDK's periodic reader.

use std::time::Duration;

use opentelemetry::metrics::{Histogram, MeterProvider as _};
use opentelemetry::{InstrumentationScope, KeyValue};
use opentelemetry_sdk::error::OTelSdkResult;
use opentelemetry_sdk::metrics::exporter::PushMetricExporter;
use opentelemetry_sdk::metrics::{
    Aggregation, Instrument, PeriodicReader, SdkMeterProvider, Stream,
};
use opentelemetry_sdk::Resource;

use super::settings::HistogramAggregation;

/// The metric's name.
const DURATION: &str = "http.server.request.duration";

/// The bucket bounds, in seconds, the HTTP conventions advise for the metric.
const BOUNDS: [f64; 14] = [
    0.005, 0.01, 0.025, 0.05, 0.075, 0.1, 0.25, 0.5, 0.75, 1.0, 2.5, 5.0, 7.5, 10.0,
];

/// The base-2 exponential aggregation with the defaults of the OpenTelemetry
/// metrics SDK specification (v1.57.0, "Base2 Exponential Bucket Histogram
/// Aggregation").
const EXPONENTIAL: Aggregation = Aggregation::Base2ExponentialHistogram {
    max_size: 160,
    max_scale: 20,
    record_min_max: true,
};

/// The meter provider, which exports on a thread of its own, and the histogram
/// every request is recorded in.
#[derive(Debug)]
pub(crate) struct MetricPipeline {
    provider: SdkMeterProvider,
    duration: Histogram<f64>,
}

impl MetricPipeline {
    /// A pipeline whose reader hands `exporter` what it collects every
    /// `interval`, with `resource`, the histogram aggregated as `aggregation`
    /// says.
    pub(super) fn new(
        exporter: impl PushMetricExporter,
        interval: Duration,
        aggregation: HistogramAggregation,
        resource: Resource,
    ) -> Self {
        let reader = PeriodicReader::builder(exporter)
            .with_interval(interval)
            .build();
        let mut builder = SdkMeterProvider::builder()
            .with_resource(resource)
            .with_reader(reader);
        if aggregation == HistogramAggregation::Base2Exponential {
            builder = builder.with_view(|instrument: &Instrument| {
                if instrument.name() != DURATION {
                    return None;
                }
                Stream::builder().with_aggregation(EXPONENTIAL).build().ok()
            });
        }
        let provider = builder.build();
        let duration = provider
            .meter_with_scope(InstrumentationScope::builder("oxphp").build())
            .f64_histogram(DURATION)
            .with_unit("s")
            .with_description("Duration of HTTP server requests.")
            .with_boundaries(BOUNDS.to_vec())
            .build();
        Self { provider, duration }
    }

    /// Count one request that took `duration`.
    pub(crate) fn record(&self, duration: Duration, attributes: &[KeyValue]) {
        self.duration.record(duration.as_secs_f64(), attributes);
    }

    /// Export what the reader holds and stop it, waiting for the export at
    /// most five seconds (`opentelemetry_sdk` 0.33 `PeriodicReader::shutdown`);
    /// an export still running then goes on on the reader's thread. Only the
    /// first call does anything.
    pub(crate) fn shutdown(&self) -> OTelSdkResult {
        self.provider.shutdown()
    }

    #[cfg(test)]
    pub(crate) fn force_flush(&self) -> OTelSdkResult {
        self.provider.force_flush()
    }
}

#[cfg(test)]
pub(crate) mod testing {
    use std::sync::{Arc, Mutex};

    use opentelemetry_sdk::metrics::data::{AggregatedMetrics, MetricData, ResourceMetrics};
    use opentelemetry_sdk::metrics::Temporality;

    use super::*;

    /// One data point of the duration metric, as an export carried it.
    #[derive(Debug, Clone, PartialEq)]
    pub(crate) struct Point {
        pub(crate) scope: String,
        pub(crate) unit: String,
        pub(crate) temporality: Temporality,
        /// Whether it is a point of an exponential histogram.
        pub(crate) exponential: bool,
        /// The bucket bounds of an explicit-bucket point.
        pub(crate) bounds: Vec<f64>,
        /// Sorted by key, each value as its `Display` prints it.
        pub(crate) attributes: Vec<(String, String)>,
        pub(crate) count: u64,
        pub(crate) sum: f64,
    }

    /// An exporter that keeps the duration metric's points of every export,
    /// with the temporality it is built with.
    #[derive(Debug, Clone, Default)]
    pub(crate) struct Captured {
        exports: Arc<Mutex<Vec<Vec<Point>>>>,
        temporality: Temporality,
    }

    impl Captured {
        pub(crate) fn with_temporality(temporality: Temporality) -> Self {
            Self {
                temporality,
                ..Self::default()
            }
        }

        /// A pipeline exporting here, only when flushed or shut down.
        pub(crate) fn pipeline(&self, aggregation: HistogramAggregation) -> MetricPipeline {
            MetricPipeline::new(
                self.clone(),
                Duration::from_secs(3600),
                aggregation,
                Resource::builder_empty().build(),
            )
        }

        /// The points of each export so far, one list an export.
        pub(crate) fn exports(&self) -> Vec<Vec<Point>> {
            self.exports.lock().unwrap().clone()
        }

        /// The points of every export so far.
        pub(crate) fn points(&self) -> Vec<Point> {
            self.exports().into_iter().flatten().collect()
        }
    }

    fn attributes<'a>(kvs: impl Iterator<Item = &'a KeyValue>) -> Vec<(String, String)> {
        let mut attributes: Vec<_> = kvs
            .map(|kv| (kv.key.to_string(), kv.value.to_string()))
            .collect();
        attributes.sort();
        attributes
    }

    impl PushMetricExporter for Captured {
        async fn export(&self, metrics: &ResourceMetrics) -> OTelSdkResult {
            let mut points = Vec::new();
            for scope in metrics.scope_metrics() {
                for metric in scope.metrics().filter(|m| m.name() == DURATION) {
                    let point = |temporality, exponential, bounds, attributes, count, sum| Point {
                        scope: scope.scope().name().to_string(),
                        unit: metric.unit().to_string(),
                        temporality,
                        exponential,
                        bounds,
                        attributes,
                        count,
                        sum,
                    };
                    match metric.data() {
                        AggregatedMetrics::F64(MetricData::Histogram(h)) => {
                            for p in h.data_points() {
                                points.push(point(
                                    h.temporality(),
                                    false,
                                    p.bounds().collect(),
                                    attributes(p.attributes()),
                                    p.count(),
                                    p.sum(),
                                ));
                            }
                        }
                        AggregatedMetrics::F64(MetricData::ExponentialHistogram(h)) => {
                            for p in h.data_points() {
                                points.push(point(
                                    h.temporality(),
                                    true,
                                    Vec::new(),
                                    attributes(p.attributes()),
                                    p.count() as u64,
                                    p.sum(),
                                ));
                            }
                        }
                        other => panic!("{DURATION} aggregated as {other:?}"),
                    }
                }
            }
            self.exports.lock().unwrap().push(points);
            Ok(())
        }

        fn force_flush(&self) -> OTelSdkResult {
            Ok(())
        }

        fn shutdown_with_timeout(&self, _: Duration) -> OTelSdkResult {
            Ok(())
        }

        fn temporality(&self) -> Temporality {
            self.temporality
        }
    }
}

#[cfg(test)]
mod tests {
    use opentelemetry_sdk::metrics::Temporality;

    use super::testing::Captured;
    use super::*;

    #[test]
    fn the_histogram_has_the_name_unit_scope_and_bounds_of_the_conventions() {
        let captured = Captured::default();
        let pipeline = captured.pipeline(HistogramAggregation::ExplicitBuckets);
        pipeline.record(Duration::from_millis(30), &[KeyValue::new("k", "v")]);
        pipeline.force_flush().unwrap();

        let points = captured.points();
        assert_eq!(points.len(), 1, "{points:?}");
        let point = &points[0];
        assert_eq!(point.scope, "oxphp");
        assert_eq!(point.unit, "s");
        assert!(!point.exponential);
        assert_eq!(point.temporality, Temporality::Cumulative);
        assert_eq!(point.bounds, BOUNDS);
        assert_eq!(point.attributes, [("k".to_string(), "v".to_string())]);
        assert_eq!(point.count, 1);
        assert!((point.sum - 0.030).abs() < 1e-9, "{}", point.sum);
    }

    #[test]
    fn the_exponential_aggregation_is_the_one_the_settings_pick() {
        let captured = Captured::default();
        let pipeline = captured.pipeline(HistogramAggregation::Base2Exponential);
        pipeline.record(Duration::from_millis(30), &[]);
        pipeline.record(Duration::from_millis(40), &[]);
        pipeline.force_flush().unwrap();

        let points = captured.points();
        assert_eq!(points.len(), 1, "{points:?}");
        assert!(points[0].exponential);
        assert_eq!(points[0].count, 2);
    }

    #[test]
    fn the_temporality_is_the_one_the_exporter_asks_for() {
        for (temporality, second) in [(Temporality::Cumulative, 2), (Temporality::Delta, 1)] {
            let captured = Captured::with_temporality(temporality);
            let pipeline = captured.pipeline(HistogramAggregation::ExplicitBuckets);
            for _ in 0..2 {
                pipeline.record(Duration::from_millis(1), &[]);
                pipeline.force_flush().unwrap();
            }
            let exports = captured.exports();
            let counts: Vec<u64> = exports
                .iter()
                .map(|e| e.iter().map(|p| p.count).sum())
                .collect();
            assert_eq!(counts, [1, second], "{temporality:?}");
            assert!(captured
                .points()
                .iter()
                .all(|p| p.temporality == temporality));
        }
    }

    #[test]
    fn shutdown_exports_what_is_held_and_only_the_first_call_does() {
        let captured = Captured::default();
        let pipeline = captured.pipeline(HistogramAggregation::ExplicitBuckets);
        pipeline.record(Duration::from_millis(1), &[]);
        pipeline.shutdown().unwrap();
        assert_eq!(captured.points().len(), 1);
        assert!(pipeline.shutdown().is_err());
        pipeline.record(Duration::from_millis(1), &[]);
        assert_eq!(
            captured.points().len(),
            1,
            "nothing recorded after it is exported"
        );
    }
}
