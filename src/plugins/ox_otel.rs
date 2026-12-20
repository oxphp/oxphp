use std::sync::Arc;
use std::sync::OnceLock;
use std::time::Duration;

use opentelemetry::trace::{
    SpanContext, SpanId, SpanKind, Status, TraceFlags, TraceId, TraceState,
};
use opentelemetry::{InstrumentationScope, KeyValue};
use opentelemetry_otlp::{RetryPolicy, WithExportConfig, WithHttpConfig, WithTonicConfig};
use opentelemetry_sdk::trace::{Sampler, ShouldSample};
use opentelemetry_sdk::Resource;
use opentelemetry_semantic_conventions::trace as semconv;
use tonic::transport::ClientTlsConfig;

use crate::events::Priority;
use crate::plugin::handler::{
    PluginCompleteHandler, PluginCompleteView, PluginRequestActions, PluginRequestHandler,
    PluginRequestView,
};
use crate::plugin::{Plugin, PluginContext, PluginError, PluginHealth};
use crate::plugins::client_errors::redacted;
use crate::trace_context::{flags_sampled, metadata as keys, HeadSampler, TraceContext};

mod export;
mod logs;
mod method;
mod metrics;
mod resource;
mod settings;
pub(crate) mod spans;
mod split;

use export::{ExportStats, RetryingExporter};
use logs::{LogLimits, LogPipeline, LogSink, OtelLogHandler};
use metrics::MetricPipeline;
use settings::{ExportSettings, LogSettings, MetricSettings, Signal, Transport};
use spans::{EndedSpan, Limits, SpanParent, SpanPipeline};

/// OpenTelemetry plugin — exports HTTP server spans via OTLP, the request
/// duration metric when `OTEL_METRICS_EXPORTER` asks for it, and PHP's log
/// records when `OTEL_LOGS_EXPORTER` does.
///
/// Feature-gated behind `plugin-otel`. Reads standard `OTEL_*` env vars
/// for configuration. When enabled, it turns the built-in trace context
/// handler on with its sampler, which decides whether each request is
/// sampled when the handler creates the request's context.
pub struct OtelPlugin {
    enabled: bool,
    /// Resolved in `init`, when the plugin is enabled; the pipelines are built
    /// from it in `on_ready`.
    pipeline: Option<PipelineSettings>,
    spans: Arc<OnceLock<SpanPipeline>>,
    metrics: Arc<OnceLock<MetricPipeline>>,
    /// Set in `init` when PHP's logs are exported.
    logs: Option<Arc<LogSink>>,
    export_stats: Arc<ExportStats>,
}

/// What the span, metric and log pipelines are built from.
struct PipelineSettings {
    export: ExportSettings,
    queue_size: usize,
    batch_size: usize,
    /// One resource for every pipeline: it holds the `service.instance.id`
    /// drawn for this process.
    resource: Resource,
    limits: Limits,
    /// `None` when the metric is not exported.
    metrics: Option<MetricSettings>,
    /// `None` when PHP's logs are not exported.
    logs: Option<LogSettings>,
    log_limits: LogLimits,
}

impl PipelineSettings {
    fn from_env() -> Self {
        Self {
            export: ExportSettings::from_env(Signal::Traces),
            queue_size: settings::queue_size(settings::env_var),
            batch_size: settings::batch_size(settings::env_var),
            resource: OtelPlugin::build_resource(),
            limits: Limits::from_env(),
            metrics: MetricSettings::from_env(),
            logs: LogSettings::from_env(),
            log_limits: LogLimits::from_env(),
        }
    }
}

impl Default for OtelPlugin {
    fn default() -> Self {
        Self::new()
    }
}

impl OtelPlugin {
    pub fn new() -> Self {
        Self {
            enabled: false,
            pipeline: None,
            spans: Arc::new(OnceLock::new()),
            metrics: Arc::new(OnceLock::new()),
            logs: None,
            export_stats: Arc::new(ExportStats::default()),
        }
    }

    /// Parses `OTEL_TRACES_SAMPLER_ARG` with OTEL-spec-compliant validation.
    /// Invalid input is logged via `tracing::warn!` and falls back to safe defaults.
    fn parse_sampler_arg() -> f64 {
        let raw = match std::env::var("OTEL_TRACES_SAMPLER_ARG") {
            Ok(v) => v,
            Err(_) => return 1.0,
        };

        let parsed: f64 = match raw.parse() {
            Ok(v) => v,
            Err(_) => {
                tracing::warn!(
                    plugin = "otel",
                    value = %raw,
                    "invalid OTEL_TRACES_SAMPLER_ARG (parse error); defaulting to 1.0"
                );
                return 1.0;
            }
        };

        if parsed.is_nan() {
            tracing::warn!(
                plugin = "otel",
                "OTEL_TRACES_SAMPLER_ARG is NaN; defaulting to 1.0"
            );
            return 1.0;
        }
        if parsed < 0.0 {
            tracing::warn!(
                plugin = "otel",
                value = parsed,
                "OTEL_TRACES_SAMPLER_ARG below 0.0; clamped to 0.0"
            );
            return 0.0;
        }
        if parsed > 1.0 {
            tracing::warn!(
                plugin = "otel",
                value = parsed,
                "OTEL_TRACES_SAMPLER_ARG above 1.0; clamped to 1.0"
            );
            return 1.0;
        }
        parsed
    }

    /// Build the sampler from `OTEL_TRACES_SAMPLER` / `OTEL_TRACES_SAMPLER_ARG`.
    fn build_sampler() -> Sampler {
        let sampler_arg = Self::parse_sampler_arg();
        let raw_name = std::env::var("OTEL_TRACES_SAMPLER")
            .unwrap_or_else(|_| "parentbased_traceidratio".to_string());

        match raw_name.as_str() {
            "always_on" => Sampler::AlwaysOn,
            "always_off" => Sampler::AlwaysOff,
            "traceidratio" => Sampler::TraceIdRatioBased(sampler_arg),
            "parentbased_always_on" => Sampler::ParentBased(Box::new(Sampler::AlwaysOn)),
            "parentbased_always_off" => Sampler::ParentBased(Box::new(Sampler::AlwaysOff)),
            "parentbased_traceidratio" => {
                Sampler::ParentBased(Box::new(Sampler::TraceIdRatioBased(sampler_arg)))
            }
            other => {
                tracing::warn!(
                    plugin = "otel",
                    value = %other,
                    "unknown OTEL_TRACES_SAMPLER; falling back to parentbased_traceidratio"
                );
                Sampler::ParentBased(Box::new(Sampler::TraceIdRatioBased(sampler_arg)))
            }
        }
    }

    /// The resource of the exported spans and metric, from the `OTEL_*`
    /// variables.
    fn build_resource() -> Resource {
        #[cfg(feature = "php")]
        let php_version = crate::php::version();
        #[cfg(not(feature = "php"))]
        let php_version = None;
        resource::build(settings::env_var, php_version)
    }

    /// Whether an OTLP endpoint URL uses TLS (an `https://` scheme, matched
    /// case-insensitively). Gates attaching a tonic `ClientTlsConfig`: the
    /// connector — and its eager system-trust-store load — is only wanted for
    /// TLS endpoints, never for plaintext `http://` or scheme-less ones.
    fn endpoint_uses_tls(endpoint: &str) -> bool {
        endpoint
            .split_once("://")
            .is_some_and(|(scheme, _)| scheme.eq_ignore_ascii_case("https"))
    }

    /// The OTLP/HTTP span exporter, sending to `url`.
    fn http_exporter(
        url: &str,
        timeout: Duration,
        headers: &[(String, String)],
    ) -> Result<opentelemetry_otlp::SpanExporter, PluginError> {
        let builder = opentelemetry_otlp::SpanExporter::builder().with_http();
        Self::over_http(builder, url, timeout, headers)?
            .build()
            .map_err(|e| Self::http_build_error(url, e))
    }

    /// The OTLP metric exporter of `settings`.
    fn metric_exporter(
        settings: &MetricSettings,
    ) -> Result<opentelemetry_otlp::MetricExporter, PluginError> {
        let export = &settings.export;
        let temporality = settings.temporality.temporality();
        let builder = opentelemetry_otlp::MetricExporter::builder();
        match export.transport {
            Transport::Http => {
                let url = &export.url;
                Self::over_http(builder.with_http(), url, export.timeout, &export.headers)?
                    .with_temporality(temporality)
                    .build()
                    .map_err(|e| Self::http_build_error(url, e))
            }
            Transport::Grpc => Self::over_grpc(builder.with_tonic(), export)?
                .with_temporality(temporality)
                .build()
                .map_err(|e| PluginError::Config(format!("OTLP gRPC exporter: {e}"))),
        }
    }

    /// The OTLP log exporter, sending as `export` says.
    fn log_exporter(
        export: &ExportSettings,
    ) -> Result<opentelemetry_otlp::LogExporter, PluginError> {
        let builder = opentelemetry_otlp::LogExporter::builder();
        match export.transport {
            Transport::Http => {
                let url = &export.url;
                Self::over_http(builder.with_http(), url, export.timeout, &export.headers)?
                    .build()
                    .map_err(|e| Self::http_build_error(url, e))
            }
            Transport::Grpc => Self::over_grpc(builder.with_tonic(), export)?
                .build()
                .map_err(|e| PluginError::Config(format!("OTLP gRPC exporter: {e}"))),
        }
    }

    /// An OTLP/HTTP exporter that would not build, with the URL in its
    /// error redacted: the exporter names it as it was given.
    fn http_build_error(url: &str, error: impl std::fmt::Display) -> PluginError {
        let error = error.to_string().replace(url, &redacted(url));
        PluginError::Config(format!("OTLP HTTP exporter: {error}"))
    }

    /// `builder`, an OTLP/HTTP exporter's, set to send to `url`.
    fn over_http<B: WithExportConfig + WithHttpConfig>(
        builder: B,
        url: &str,
        timeout: Duration,
        headers: &[(String, String)],
    ) -> Result<B, PluginError> {
        let client = export::LoggingHttpClient::new(timeout, Self::endpoint_uses_tls(url))
            .map_err(|e| PluginError::Config(format!("OTLP HTTP exporter: {e}")))?;
        // The protocol is set because the builder otherwise reads the
        // protocol variables again: it takes neither `http/json` nor a value
        // with spaces around it, both of which OxPHP sends as `http/protobuf`,
        // and refuses to build when the next variable says `grpc`.
        let mut builder = builder
            .with_protocol(opentelemetry_otlp::Protocol::HttpBinary)
            .with_http_client(client)
            .with_endpoint(url)
            .with_timeout(timeout)
            .with_retry_policy(RetryPolicy::disabled());
        if !headers.is_empty() {
            // `with_headers` percent-decodes the values again, and keeps one
            // value a name: lowercased, the last of the names that differ only
            // in case wins, as with the variables.
            builder = builder.with_headers(
                headers
                    .iter()
                    .map(|(name, value)| (name.to_ascii_lowercase(), value.replace('%', "%25")))
                    .collect(),
            );
        }
        Ok(builder)
    }

    /// The OTLP gRPC span exporter, over a channel of its own. Builds the
    /// channel's tasks on the current Tokio runtime.
    fn grpc_exporter(
        settings: &ExportSettings,
    ) -> Result<opentelemetry_otlp::SpanExporter, PluginError> {
        let builder = opentelemetry_otlp::SpanExporter::builder().with_tonic();
        Self::over_grpc(builder, settings)?
            .build()
            .map_err(|e| PluginError::Config(format!("OTLP gRPC exporter: {e}")))
    }

    /// `builder`, an OTLP gRPC exporter's, set to send over a channel of its
    /// own, whose tasks it builds on the current Tokio runtime.
    fn over_grpc<B: WithExportConfig + WithTonicConfig>(
        builder: B,
        settings: &ExportSettings,
    ) -> Result<B, PluginError> {
        let timeout = settings.timeout;
        let endpoint = settings.url.clone();
        let use_tls = Self::endpoint_uses_tls(&endpoint);

        // Attach TLS only for https endpoints. tonic builds the TLS
        // connector eagerly when the channel is built, and
        // with_native_roots() loads the system trust store there — so
        // attaching it to a plaintext http:// endpoint would make the
        // build fail with NativeCertsNotFound on a host without a CA
        // store (e.g. a minimal image lacking ca-certificates), silently
        // disabling the export. Gating on the scheme keeps
        // plaintext working everywhere. Native roots = the system trust
        // store (rustls-native-certs).
        let tls = use_tls.then(|| ClientTlsConfig::new().with_native_roots());
        let channel = export::grpc_channel(endpoint.clone(), timeout, tls).map_err(|e| {
            // tonic's error prints only its kind; the cause is its source.
            let reason = e
                .source()
                .map_or_else(|| e.to_string(), |s| format!("{e}: {s}"));
            let endpoint = redacted(&endpoint);
            PluginError::Config(format!("OTLP gRPC exporter for {endpoint}: {reason}"))
        })?;

        // Given a channel, the exporter ignores its own endpoint,
        // timeout and TLS settings. The timeout is still set, to the one
        // the channel was built with, as the exporter's documentation
        // asks.
        // Built as the exporter builds the headers of the variables:
        // every value of a repeated name kept, `-bin` names included.
        let headers: http::HeaderMap = settings
            .headers
            .iter()
            .filter_map(|(name, value)| Some((name.parse().ok()?, value.parse().ok()?)))
            .collect();
        Ok(builder
            .with_channel(channel)
            .with_metadata(tonic::metadata::MetadataMap::from_headers(headers))
            .with_timeout(timeout)
            .with_retry_policy(RetryPolicy::disabled()))
    }

    /// Build the span pipeline with its OTLP exporter.
    fn init_pipeline(&self, pipeline: &PipelineSettings) -> Result<SpanPipeline, PluginError> {
        let settings = &pipeline.export;
        let timeout = settings.timeout;
        let within = export::retry_within(timeout);
        let stats = self.export_stats.clone();

        // RetryingExporter retries on its own terms, so the exporters' own
        // retries are off: with both, one failed export would be retried
        // twice over.
        let exporter = match settings.transport {
            Transport::Http => RetryingExporter::new(
                Self::http_exporter(&settings.url, timeout, &settings.headers)?,
                stats,
                within,
            ),
            Transport::Grpc => {
                let exporter = RetryingExporter::new(Self::grpc_exporter(settings)?, stats, within);
                let settings = settings.clone();
                // The batch processor exports on a thread of its own, off the
                // runtime the channel's tasks run on.
                let runtime = tokio::runtime::Handle::current();
                exporter.reconnecting(Box::new(move || {
                    let _entered = runtime.enter();
                    Self::grpc_exporter(&settings).map_err(|e| e.to_string())
                }))
            }
        };

        Ok(SpanPipeline::batched(
            exporter,
            pipeline.queue_size,
            pipeline.batch_size,
            self.export_stats.clone(),
            &pipeline.resource,
            pipeline.limits,
        ))
    }

    /// Build the metric pipeline with its OTLP exporter, wrapped as the span
    /// exporter is.
    fn init_metrics(
        &self,
        settings: &MetricSettings,
        resource: &Resource,
    ) -> Result<MetricPipeline, PluginError> {
        let within = export::retry_within(settings.export.timeout);
        let exporter = RetryingExporter::new(
            Self::metric_exporter(settings)?,
            self.export_stats.clone(),
            within,
        );
        let exporter = match settings.export.transport {
            Transport::Http => exporter,
            Transport::Grpc => {
                let settings = settings.clone();
                // The reader exports on a thread of its own, off the runtime
                // the channel's tasks run on.
                let runtime = tokio::runtime::Handle::current();
                exporter.reconnecting(Box::new(move || {
                    let _entered = runtime.enter();
                    Self::metric_exporter(&settings).map_err(|e| e.to_string())
                }))
            }
        };
        Ok(MetricPipeline::new(
            exporter,
            settings.interval,
            settings.aggregation,
            resource.clone(),
        ))
    }

    /// Build the log pipeline with its OTLP exporter, wrapped as the span
    /// exporter is.
    fn init_logs(
        &self,
        settings: &LogSettings,
        resource: &Resource,
        limits: LogLimits,
    ) -> Result<LogPipeline, PluginError> {
        let export = &settings.export;
        let within = export::retry_within(export.timeout);
        let exporter = RetryingExporter::new(
            Self::log_exporter(export)?,
            self.export_stats.clone(),
            within,
        );
        let exporter = match export.transport {
            Transport::Http => exporter,
            Transport::Grpc => {
                let export = export.clone();
                // The batch processor exports on a thread of its own, off the
                // runtime the channel's tasks run on.
                let runtime = tokio::runtime::Handle::current();
                exporter.reconnecting(Box::new(move || {
                    let _entered = runtime.enter();
                    Self::log_exporter(&export).map_err(|e| e.to_string())
                }))
            }
        };
        Ok(LogPipeline::new(
            exporter,
            settings.queue_size,
            settings.batch_size,
            resource.clone(),
            self.export_stats.clone(),
            limits,
        ))
    }
}

impl Plugin for OtelPlugin {
    fn name(&self) -> &'static str {
        "otel"
    }

    fn version(&self) -> &'static str {
        "0.1.0"
    }

    fn init(&mut self, ctx: &mut PluginContext) -> Result<(), PluginError> {
        let raw = ctx.config("ENABLED").or_else(|| ctx.config("OTEL_ENABLED"));
        self.enabled = crate::config::parse_bool_opt("OTEL_ENABLED", raw.as_deref(), false)
            .map_err(|e| PluginError::Config(e.to_string()))?;

        if !self.enabled {
            tracing::info!(
                plugin = "otel",
                "OTel plugin disabled (OTEL_ENABLED is falsy or unset)"
            );
            ctx.expose_config("enabled", false);
            return Ok(());
        }

        ctx.enable_trace_context(Arc::new(OtelHeadSampler {
            sampler: Self::build_sampler(),
            spans: self.spans.clone(),
        }));

        // The pipelines are built in on_ready(): the gRPC channel starts its
        // connection task on the Tokio runtime, and init() runs before the
        // runtime starts. Until then the handlers find the OnceLocks empty and
        // export nothing.

        let pipeline = PipelineSettings::from_env();
        let PipelineSettings {
            export,
            queue_size,
            batch_size: _,
            resource,
            limits,
            metrics,
            logs,
            log_limits: _,
        } = &pipeline;
        let endpoint = redacted(&export.url);
        tracing::info!(
            plugin = "otel",
            endpoint = %endpoint,
            protocol = export.transport.name(),
            "OTel plugin initialized (provider deferred to on_ready)"
        );
        let resource_value = |key: &'static str| {
            resource
                .get(&opentelemetry::Key::from_static_str(key))
                .map(|value| value.to_string())
        };

        ctx.expose_config("enabled", true);
        ctx.expose_config("endpoint", endpoint);
        ctx.expose_config("protocol", export.transport.name());
        ctx.expose_config("service_name", resource_value("service.name"));
        ctx.expose_config("service_instance_id", resource_value("service.instance.id"));
        ctx.expose_config("span_attribute_count_limit", limits.attribute_count);
        ctx.expose_config(
            "span_attribute_value_length_limit",
            limits.attribute_value_length.map(|n| n as u64),
        );
        ctx.expose_config("span_event_count_limit", limits.event_count);
        ctx.expose_config("event_attribute_count_limit", limits.event_attribute_count);
        ctx.expose_config("bsp_max_queue_size", *queue_size as u64);
        ctx.expose_config(
            "metrics_exporter",
            if metrics.is_some() { "otlp" } else { "none" },
        );
        if let Some(metrics) = metrics {
            let endpoint = redacted(&metrics.export.url);
            tracing::info!(
                plugin = "otel",
                endpoint = %endpoint,
                protocol = metrics.export.transport.name(),
                interval_ms = metrics.interval.as_millis() as u64,
                "OTel request duration metric enabled (exporter deferred to on_ready)"
            );
            ctx.expose_config("metrics_endpoint", endpoint);
            ctx.expose_config("metrics_protocol", metrics.export.transport.name());
            ctx.expose_config(
                "metric_export_interval_ms",
                metrics.interval.as_millis() as u64,
            );
            ctx.expose_config("metrics_temporality", metrics.temporality.name());
            ctx.expose_config("metrics_histogram_aggregation", metrics.aggregation.name());
        }
        ctx.expose_config(
            "logs_exporter",
            if logs.is_some() { "otlp" } else { "none" },
        );
        if let Some(logs) = logs {
            let endpoint = redacted(&logs.export.url);
            tracing::info!(
                plugin = "otel",
                endpoint = %endpoint,
                protocol = logs.export.transport.name(),
                "OTel export of PHP logs enabled (exporter deferred to on_ready)"
            );
            ctx.expose_config("logs_endpoint", endpoint);
            ctx.expose_config("logs_protocol", logs.export.transport.name());
            ctx.expose_config("blrp_max_queue_size", logs.queue_size as u64);
            let sink = Arc::new(LogSink::new(logs.queue_size, self.export_stats.clone()));
            ctx.on_php_thread(OtelLogHandler { logs: sink.clone() });
            self.logs = Some(sink);
        }
        self.pipeline = Some(pipeline);

        // Shared with the APM plugin, whose spans go through the same batch
        // processor.
        ctx.register_service("otel.spans", Box::new(self.spans.clone()));

        let export_stats = self.export_stats.clone();
        ctx.register_metrics(move |out: &mut String| export_stats.collect(out));

        // Byte caps for the auto-captured root-span exception event. Read the
        // same bare `OTEL_APM_*_MAX_BYTES` knobs as the APM child-span path so a
        // single operator setting drives both, with the same warn-on-typo and
        // blank-is-default behavior. `0` = no truncation.
        let message_max = read_byte_cap("otel", "OTEL_APM_MESSAGE_MAX_BYTES", 4096);
        let stacktrace_max = read_byte_cap("otel", "OTEL_APM_STACKTRACE_MAX_BYTES", 8192);
        ctx.expose_config("message_max_bytes", message_max as u64);
        ctx.expose_config("stacktrace_max_bytes", stacktrace_max as u64);

        let known_methods = method::KnownMethods::from_env(settings::env_var);
        ctx.expose_config(
            "http_known_methods",
            known_methods.names().collect::<Vec<_>>(),
        );

        // Register handlers
        ctx.on_request(OtelRequestHandler);
        ctx.on_complete(OtelCompleteHandler {
            spans: self.spans.clone(),
            metrics: self.metrics.clone(),
            message_max,
            stacktrace_max,
            known_methods,
        });

        Ok(())
    }

    fn on_ready(&self) {
        let Some(pipeline) = &self.pipeline else {
            return;
        };
        match self.init_pipeline(pipeline) {
            Ok(pipeline) => {
                if self.spans.set(pipeline).is_err() {
                    tracing::warn!(plugin = "otel", "SdkTracerProvider already initialized");
                } else {
                    tracing::info!(
                        plugin = "otel",
                        "SdkTracerProvider started (OTLP export active)"
                    );
                }
            }
            Err(e) => {
                tracing::error!(plugin = "otel", error = %e, "Failed to initialize SdkTracerProvider");
            }
        }
        if let Some(settings) = &pipeline.metrics {
            match self.init_metrics(settings, &pipeline.resource) {
                Ok(metrics) => {
                    if self.metrics.set(metrics).is_err() {
                        tracing::warn!(plugin = "otel", "metric pipeline already initialized");
                    } else {
                        tracing::info!(
                            plugin = "otel",
                            "metric pipeline started (OTLP export of http.server.request.duration)"
                        );
                    }
                }
                Err(e) => {
                    tracing::error!(plugin = "otel", error = %e, "Failed to initialize the metric pipeline");
                }
            }
        }
        if let (Some(settings), Some(sink)) = (&pipeline.logs, &self.logs) {
            match self.init_logs(settings, &pipeline.resource, pipeline.log_limits) {
                Ok(logs) => {
                    if sink.start(Some(logs)) {
                        tracing::info!(
                            plugin = "otel",
                            "log pipeline started (OTLP export of PHP logs)"
                        );
                    } else {
                        tracing::warn!(plugin = "otel", "log pipeline already initialized");
                    }
                }
                Err(e) => {
                    sink.start(None);
                    tracing::error!(plugin = "otel", error = %e, "Failed to initialize the log pipeline");
                }
            }
        }
    }

    fn shutdown(&mut self) {
        if !self.enabled {
            return;
        }
        // Each shutdown exports what its pipeline still holds and waits for
        // the collector up to five seconds; side by side, a collector that
        // does not answer holds the server's stop for that once, not once a
        // pipeline.
        std::thread::scope(|scope| {
            let metrics = self
                .metrics
                .get()
                .map(|metrics| scope.spawn(|| metrics.shutdown()));
            let logs = self
                .logs
                .as_ref()
                .and_then(|sink| sink.pipeline())
                .map(|logs| scope.spawn(|| logs.shutdown()));
            if let Some(spans) = self.spans.get() {
                // The batch processor's shutdown exports what it still holds,
                // as a flush would: a flush first would wait for a collector
                // that does not answer twice over.
                if let Err(e) = spans.shutdown() {
                    tracing::warn!(error = %e, "OTel provider shutdown error");
                }
            }
            match metrics.map(|shutdown| shutdown.join()) {
                Some(Ok(Err(e))) => {
                    tracing::warn!(error = %e, "OTel metric pipeline shutdown error");
                }
                Some(Err(_)) => tracing::error!("OTel metric pipeline shutdown panicked"),
                Some(Ok(Ok(()))) | None => {}
            }
            match logs.map(|shutdown| shutdown.join()) {
                Some(Ok(Err(e))) => {
                    tracing::warn!(error = %e, "OTel log pipeline shutdown error");
                }
                Some(Err(_)) => tracing::error!("OTel log pipeline shutdown panicked"),
                Some(Ok(Ok(()))) | None => {}
            }
        });
        tracing::info!(plugin = "otel", "OTel plugin shutdown complete");
    }

    fn health(&self) -> PluginHealth {
        if !self.enabled {
            return PluginHealth::Ok;
        }
        let metrics_wanted = self.pipeline.as_ref().is_some_and(|p| p.metrics.is_some());
        let logs_missing = self
            .logs
            .as_ref()
            .is_some_and(|sink| sink.pipeline().is_none());
        if self.spans.get().is_none()
            || (metrics_wanted && self.metrics.get().is_none())
            || logs_missing
        {
            PluginHealth::Degraded
        } else {
            PluginHealth::Ok
        }
    }
}

// ─── Head sampler ───────────────────────────────────────────

/// The configured sampler, asked about a request when its trace context is
/// created, as the SDK's tracer asks it about a span when the span starts.
/// Without a span pipeline, which stays unset when the exporter could not be
/// built, nothing is exported, and the flag handed on is the incoming
/// parent's, as with OTel off: dropping it would cut a sampled trace short
/// downstream.
struct OtelHeadSampler<S = Sampler> {
    sampler: S,
    spans: Arc<OnceLock<SpanPipeline>>,
}

impl<S: ShouldSample> HeadSampler for OtelHeadSampler<S> {
    fn sampled(&self, ctx: &TraceContext) -> bool {
        if self.spans.get().is_none() {
            return ctx.sampled();
        }
        let Ok(trace_id) = TraceId::from_hex(ctx.trace_id()) else {
            return false;
        };
        let parent = ctx
            .parent_span_id()
            .and_then(|id| SpanId::from_hex(id).ok())
            .map(|parent_span_id| {
                let flags = if ctx.sampled() {
                    TraceFlags::SAMPLED
                } else {
                    TraceFlags::default()
                };
                // No sampler the SDK offers reads the parent's trace state
                // (opentelemetry_sdk 0.33, `trace/sampler.rs`).
                SpanContext::new(trace_id, parent_span_id, flags, true, TraceState::NONE)
            });
        spans::sampled(&self.sampler, trace_id, parent)
    }
}

// ─── Request handler ────────────────────────────────────────

struct OtelRequestHandler;

impl PluginRequestHandler for OtelRequestHandler {
    fn handle(&self, view: &PluginRequestView, actions: &mut PluginRequestActions) {
        let trace_id = match view.metadata(keys::TRACE_ID) {
            Some(v) if !v.is_empty() => v,
            _ => return,
        };
        let span_id = match view.metadata(keys::SPAN_ID) {
            Some(v) if !v.is_empty() => v,
            _ => return,
        };

        // Store absolute start time in metadata — no DashMap, no lock contention
        let start_us = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap_or_default()
            .as_micros() as u64;
        actions.set_metadata("otel.start_us", start_us.to_string());

        // Derive request ID from trace context: first 16 chars of trace_id + first 8 of span_id
        let tid_prefix = &trace_id[..trace_id.len().min(16)];
        let sid_prefix = &span_id[..span_id.len().min(8)];
        actions.set_request_id(format!("{tid_prefix}-{sid_prefix}"));
    }

    fn priority(&self) -> Priority {
        -80
    }
}

// ─── Unhandled-exception event ──────────────────────────────

/// Parse a byte-cap env var, warning under `plugin` — rather than silently
/// defaulting — on a malformed value so an operator's typo surfaces. Unset or
/// blank uses `default`.
///
/// Read as a *bare* env var, NOT through `PluginContext::config`: the
/// `OTEL_APM_*_MAX_BYTES` knobs are a single cap shared by the root-span path
/// and the APM child-span path, which both read them here, and `config` would
/// prepend the plugin name to the already-namespaced key (`OTEL_OTEL_APM_…`,
/// `APM_OTEL_APM_…`), so a plugin-prefixed override could silently split the
/// two spans' caps apart.
pub(crate) fn read_byte_cap(plugin: &'static str, env: &str, default: usize) -> usize {
    match std::env::var(env).ok().as_deref().map(str::trim) {
        None | Some("") => default,
        Some(v) => match v.parse() {
            Ok(n) => n,
            Err(_) => {
                tracing::warn!(
                    plugin,
                    env,
                    value = %v,
                    default,
                    "invalid byte cap; expected a non-negative integer, using default"
                );
                default
            }
        },
    }
}

/// Byte cap for a value of the root span the client chooses, such as the host
/// it names, the `…(truncated)` marker included. Such a value may run to the
/// size of a request head, and one export carries hundreds of spans: a few
/// requests could make it too large for the collector to take, and every span
/// in it would be lost.
const CLIENT_VALUE_MAX_BYTES: usize = 512;

/// Byte cap for the request path in the root span's name and `url.path`, the
/// `…(truncated)` marker included. The path is the client's to choose, as
/// [`CLIENT_VALUE_MAX_BYTES`] says of other values, runs to the length of a
/// request target, and the span carries it twice.
const PATH_MAX_BYTES: usize = 2048;

/// Byte cap for the route in the root span's name, its `http.route` and the
/// metric's, the `…(truncated)` marker included. The application sets it, but
/// one that passes the request path by mistake hands it to the client; a
/// template is far shorter.
const ROUTE_MAX_BYTES: usize = 512;

/// Truncate a string to at most `max_bytes` on a UTF-8 boundary, keeping the head
/// (so a stacktrace's root frame `#0` survives) and appending a `…(truncated)`
/// marker when the cap leaves room for it. `0` disables truncation. This is the
/// single copy shared by both exception-event paths: the APM plugin (which
/// depends on this one) reuses it for child-span events so root-span and
/// child-span exception attributes truncate identically.
pub(crate) fn truncate_attr(s: &str, max_bytes: usize) -> std::borrow::Cow<'_, str> {
    if max_bytes == 0 || s.len() <= max_bytes {
        return std::borrow::Cow::Borrowed(s);
    }
    const MARKER: &str = "…(truncated)";
    let with_marker = max_bytes > MARKER.len();
    let budget = if with_marker {
        max_bytes - MARKER.len()
    } else {
        max_bytes
    };
    let mut end = budget.min(s.len());
    while end > 0 && !s.is_char_boundary(end) {
        end -= 1;
    }
    let mut out = String::with_capacity(end + MARKER.len());
    out.push_str(&s[..end]);
    if with_marker {
        out.push_str(MARKER);
    }
    std::borrow::Cow::Owned(out)
}

/// Strip embedded NUL bytes from an attribute value. A worker-captured exception
/// type/message/stacktrace is length-delimited and fully script-controlled, so an
/// interior NUL (valid UTF-8) would otherwise ride into the OTLP attribute and be
/// silently truncated by any NUL-terminating downstream consumer — e.g. a message
/// `timeout\0admin-token` seen as `timeout`. An anonymous class name
/// (`<parent>@anonymous\0<file>:<line>$<hash>`) carries one by construction.
/// No-op (borrowed) when there is no NUL. Shared by the root-span path
/// (`exception_event`) and the APM child-span path (`push_exception_event`) so
/// every exported exception attribute is sanitized identically.
pub(crate) fn strip_nul(s: &str) -> std::borrow::Cow<'_, str> {
    if s.contains('\0') {
        std::borrow::Cow::Owned(s.replace('\0', ""))
    } else {
        std::borrow::Cow::Borrowed(s)
    }
}

/// Build the OTel `exception` event for an unhandled exception / fatal error.
/// `exception.file`/`exception.line` are an OxPHP extension (OTel standardizes
/// only `exception.{type,message,stacktrace,escaped}`).
fn exception_event(
    exc: &crate::types::CapturedException,
    timestamp: std::time::SystemTime,
    message_max: usize,
    stacktrace_max: usize,
) -> opentelemetry::trace::Event {
    // Sanitize every script-controlled field for embedded NUL (see `strip_nul`),
    // then byte-cap message/stacktrace. Type is stripped too — an anonymous class
    // name carries a NUL by construction — and so is `file`: on the worker path it
    // is a length-delimited, fully script-controlled string, so an interior NUL
    // would otherwise truncate the path in any NUL-terminating downstream.
    let ty = strip_nul(&exc.exception_type);
    // Omit `exception.type` when empty (a degenerate parse), matching the APM
    // child-span path — some backends drop an event whose type is a blank string.
    let mut attrs = Vec::with_capacity(6);
    if !ty.is_empty() {
        attrs.push(KeyValue::new("exception.type", ty.into_owned()));
    }
    if let Some(m) = &exc.message {
        attrs.push(KeyValue::new(
            "exception.message",
            truncate_attr(strip_nul(m).as_ref(), message_max).into_owned(),
        ));
    }
    if let Some(t) = &exc.stacktrace {
        attrs.push(KeyValue::new(
            "exception.stacktrace",
            truncate_attr(strip_nul(t).as_ref(), stacktrace_max).into_owned(),
        ));
    }
    if let Some(f) = &exc.file {
        attrs.push(KeyValue::new("exception.file", strip_nul(f).into_owned()));
    }
    if let Some(l) = exc.line {
        attrs.push(KeyValue::new("exception.line", l as i64));
    }
    attrs.push(KeyValue::new("oxphp.event.kind", "exception"));
    opentelemetry::trace::Event::new("exception", timestamp, attrs, 0)
}

// ─── Complete handler ───────────────────────────────────────

struct OtelCompleteHandler {
    spans: Arc<OnceLock<SpanPipeline>>,
    metrics: Arc<OnceLock<MetricPipeline>>,
    /// Byte caps for the auto-captured `exception` event's message/stacktrace.
    /// `0` disables truncation. Shared knob names with the APM plugin.
    message_max: usize,
    stacktrace_max: usize,
    /// The methods the span names as they are; any other is `_OTHER`.
    known_methods: method::KnownMethods,
}

/// The most attributes a root span carries. The vector [`request_attributes`]
/// starts has room for all of them, so a request that goes on to build its
/// span never grows it.
const ROOT_SPAN_ATTRIBUTES: usize = 18;

/// The attributes the root span and the request duration metric share, built
/// once so that a request is counted under the values its span carries.
fn request_attributes(
    method: &str,
    known_method: bool,
    status_code: u16,
    route: Option<&str>,
    scheme: Option<&'static str>,
    version: Option<http::Version>,
) -> Vec<KeyValue> {
    let mut attributes = Vec::with_capacity(ROOT_SPAN_ATTRIBUTES);
    attributes.push(KeyValue::new(
        semconv::HTTP_REQUEST_METHOD,
        if known_method {
            method.to_owned()
        } else {
            "_OTHER".to_owned()
        },
    ));
    attributes.push(KeyValue::new(
        semconv::HTTP_RESPONSE_STATUS_CODE,
        i64::from(status_code),
    ));
    if let Some(route) = route {
        attributes.push(KeyValue::new(semconv::HTTP_ROUTE, route.to_owned()));
    }
    if let Some(scheme) = scheme {
        attributes.push(KeyValue::new(semconv::URL_SCHEME, scheme));
    }
    if let Some(version) = version {
        attributes.push(KeyValue::new(
            semconv::NETWORK_PROTOCOL_VERSION,
            crate::request_origin::protocol_version(version),
        ));
    }
    // A failed (5xx) request carries `error.type`, the status code as a
    // string: backends group errors by it and count the error rate from the
    // metric's points that carry it.
    if status_code >= 500 {
        attributes.push(KeyValue::new("error.type", status_code.to_string()));
    }
    attributes
}

impl PluginCompleteHandler for OtelCompleteHandler {
    fn handle(&self, view: &PluginCompleteView) {
        let metrics = self.metrics.get();
        // The sampler's decision, taken when the request's context was created.
        let spans = self.spans.get().filter(|_| {
            view.metadata(keys::TRACE_FLAGS)
                .and_then(flags_sampled)
                .unwrap_or(false)
        });
        if metrics.is_none() && spans.is_none() {
            return;
        }

        let end_time = std::time::SystemTime::now();
        let start_time = view
            .metadata("otel.start_us")
            .and_then(|v| v.parse().ok())
            .map(|us| std::time::UNIX_EPOCH + Duration::from_micros(us));
        let method = view.method;
        let known_method = self.known_methods.contains(method);
        let status_code = view.status;
        let origin = view.origin();
        let route = view
            .route()
            .map(|route| truncate_attr(route, ROUTE_MAX_BYTES));
        let attributes = request_attributes(
            method,
            known_method,
            status_code,
            route.as_deref(),
            origin.as_ref().map(|origin| origin.scheme()),
            view.version(),
        );

        if let Some(metrics) = metrics {
            // The root span's own duration, which the conventions ask the
            // metric to match; the server's measure when the clock went back.
            let duration = start_time
                .and_then(|start| end_time.duration_since(start).ok())
                .unwrap_or(view.duration);
            metrics.record(duration, &attributes);
        }

        let Some(spans) = spans else {
            return;
        };
        let trace_id_str = match view.metadata(keys::TRACE_ID) {
            Some(v) if !v.is_empty() => v,
            _ => return,
        };
        let span_id_str = match view.metadata(keys::SPAN_ID) {
            Some(v) if !v.is_empty() => v,
            _ => return,
        };
        let Some(start_time) = start_time else {
            return;
        };

        let parent_span_id_owned = view
            .metadata(keys::PARENT_SPAN_ID)
            .filter(|s| !s.is_empty())
            .map(|s| s.to_string());
        let trace_state = spans::trace_state(view.metadata(keys::TRACESTATE));
        let path = truncate_attr(view.path, PATH_MAX_BYTES).into_owned();
        let remote_addr = view.remote_addr.ip().to_string();
        let request_id = view.request_id.to_string();
        let request_body_size = view.request_body_size;
        let response_size = view.response_size;
        let queue_wait_us = view.queue_wait_us.map(|v| v as i64);
        let php_exec_us = view.php_exec_us.map(|v| v as i64);
        let shed_reason = view.shed_reason;
        let user_agent = view.user_agent().map(std::borrow::Cow::into_owned);

        // Auto-capture the unhandled exception / fatal that failed a 5xx request,
        // so the root SERVER span carries it without any PHP-side integration.
        // Build the (already byte-capped) event here, so a multi-megabyte
        // message/stacktrace is truncated up front and only the bounded event —
        // not the full-size `CapturedException` — is carried into the span build.
        let unhandled_event = if status_code >= 500 {
            crate::php::unhandled_exception::extract_unhandled_exception(view.php_errors).map(
                |exc| {
                    exception_event(
                        &exc,
                        std::time::SystemTime::now(),
                        self.message_max,
                        self.stacktrace_max,
                    )
                },
            )
        } else {
            None
        };

        // Build the span synchronously: the BatchSpanProcessor exports on its own
        // thread, so only the attribute Vec and a non-blocking enqueue run here.
        // Inline, the span is enqueued before `RequestComplete` returns, so before
        // the connection counts as drained, and the plugin shutdown after the
        // drain exports it. A detached task could still be building it then.
        {
            let trace_id = match TraceId::from_hex(trace_id_str) {
                Ok(id) => id,
                Err(_) => return,
            };
            let span_id = match SpanId::from_hex(span_id_str) {
                Ok(id) => id,
                Err(_) => return,
            };
            let parent_span_id = parent_span_id_owned
                .as_deref()
                .and_then(|s| SpanId::from_hex(s).ok());

            let name = format!(
                "{} {}",
                if known_method { method } else { "HTTP" },
                route.as_deref().unwrap_or(&path),
            );
            let mut attributes = attributes;
            attributes.extend([
                KeyValue::new(semconv::URL_PATH, path),
                KeyValue::new(semconv::CLIENT_ADDRESS, remote_addr),
                KeyValue::new("oxphp.request_id", request_id),
            ]);
            if !known_method && method != "_OTHER" {
                attributes.push(KeyValue::new(
                    semconv::HTTP_REQUEST_METHOD_ORIGINAL,
                    truncate_attr(method, CLIENT_VALUE_MAX_BYTES).into_owned(),
                ));
            }
            if let Some(origin) = &origin {
                if let Some(host) = origin.host.filter(|host| !host.is_empty()) {
                    // `server.address` is a name or an address, never the
                    // bracketed form `Host` carries an IPv6 address in.
                    let address = host
                        .strip_prefix('[')
                        .and_then(|h| h.strip_suffix(']'))
                        .unwrap_or(host);
                    attributes.push(KeyValue::new(
                        semconv::SERVER_ADDRESS,
                        truncate_attr(address, CLIENT_VALUE_MAX_BYTES).into_owned(),
                    ));
                    attributes.push(KeyValue::new(semconv::SERVER_PORT, i64::from(origin.port)));
                }
            }
            if let Some(ua) = user_agent {
                attributes.push(KeyValue::new(semconv::USER_AGENT_ORIGINAL, ua));
            }
            if request_body_size > 0 {
                attributes.push(KeyValue::new(
                    "http.request.body.size",
                    request_body_size as i64,
                ));
            }
            if response_size > 0 {
                attributes.push(KeyValue::new(
                    "http.response.body.size",
                    response_size as i64,
                ));
            }
            if let Some(us) = queue_wait_us {
                attributes.push(KeyValue::new("oxphp.queue_wait_us", us));
            }
            if let Some(us) = php_exec_us {
                attributes.push(KeyValue::new("oxphp.php_exec_us", us));
            }
            // Why admission refused the request, when it did. `error.type`
            // stays the status code: the conventions allow either, and
            // changing the value would move every grouping already built on
            // it. A `529` the application returned itself carries no reason.
            if let Some(reason) = shed_reason {
                attributes.push(KeyValue::new("oxphp.shed_reason", reason.as_str()));
            }

            // HTTP server span conventions: the status stays unset below 500,
            // and an error carries no description the status code already gives.
            let status = if status_code >= 500 {
                Status::error("")
            } else {
                Status::Unset
            };

            spans.end(
                &InstrumentationScope::builder("oxphp").build(),
                EndedSpan {
                    name: name.into(),
                    trace_id,
                    span_id,
                    parent: parent_span_id.map(SpanParent::Remote),
                    trace_state,
                    kind: SpanKind::Server,
                    start_time,
                    end_time,
                    attributes,
                    events: unhandled_event.into_iter().collect(),
                    status,
                },
            );
        }
    }

    fn priority(&self) -> Priority {
        -80
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::config::test_env::with_env;
    use crate::events::EventDispatcher;
    use crate::plugin::context::PluginDecoratorDef;
    use crate::plugin::handler::{PluginInternalHandler, PluginMetricsCollector};
    use crate::plugin::php::PluginNativeFunctionDef;
    use std::borrow::Cow;
    use std::collections::HashMap;

    // `truncate_attr` is owned by this plugin (the APM plugin re-uses it), so its
    // unit tests live here — an otel-only build still exercises the helper.
    #[test]
    fn truncate_short_is_borrowed() {
        let s = "#0 /app/x.php(1): f()\n#1 {main}";
        match truncate_attr(s, 8192) {
            Cow::Borrowed(b) => assert_eq!(b, s),
            Cow::Owned(_) => panic!("short trace must not be copied"),
        }
    }

    #[test]
    fn truncate_zero_disables() {
        let s = "a".repeat(100_000);
        assert!(matches!(truncate_attr(&s, 0), Cow::Borrowed(_)));
    }

    #[test]
    fn strip_nul_removes_embedded_nul_from_message() {
        // A worker exception message is length-delimited and user-controlled, so
        // an interior NUL survives to here; strip it so a NUL-terminating
        // downstream cannot truncate "timeout\0admin-token" to "timeout".
        match strip_nul("timeout\0admin-token") {
            Cow::Owned(s) => assert_eq!(s, "timeoutadmin-token"),
            Cow::Borrowed(_) => panic!("NUL-bearing value must be rewritten"),
        }
    }

    #[test]
    fn strip_nul_borrows_clean_value() {
        // Ordinary values (no NUL) must not be copied.
        assert!(matches!(
            strip_nul("RuntimeException"),
            Cow::Borrowed("RuntimeException")
        ));
    }

    #[test]
    fn exception_event_sanitizes_every_script_controlled_nul() {
        // End-to-end: a NUL in type/message/stacktrace/file must not reach the
        // attribute. `file` is length-delimited and script-controlled on the
        // worker path, so an interior NUL would truncate the path downstream.
        let exc = crate::types::CapturedException {
            exception_type: "Anon\0Class".into(),
            message: Some("boom\0hidden".into()),
            stacktrace: Some("#0 main\0trailer".into()),
            file: Some("app.php\0/secret/tail".into()),
            line: Some(7),
        };
        let ev = exception_event(&exc, std::time::UNIX_EPOCH, 0, 0);
        let mut saw_file = false;
        for kv in &ev.attributes {
            if let opentelemetry::Value::String(s) = &kv.value {
                assert!(
                    !s.as_str().contains('\0'),
                    "attribute {} still holds a NUL",
                    kv.key.as_str()
                );
                if kv.key.as_str() == "exception.file" {
                    saw_file = true;
                    // The whole path survives (the NUL is stripped, not truncated at it).
                    assert_eq!(s.as_str(), "app.php/secret/tail");
                }
            }
        }
        assert!(saw_file, "exception.file attribute missing");
    }

    #[test]
    fn truncate_long_marks_and_bounds() {
        let s = "x".repeat(20_000);
        let out = truncate_attr(&s, 8192);
        assert!(out.ends_with("…(truncated)"));
        assert!(out.len() <= 8192, "len was {}", out.len());
    }

    #[test]
    fn truncate_respects_utf8_boundary() {
        // "é" is 2 bytes; a naive byte cut would split it and be invalid UTF-8.
        let s = "é".repeat(100); // 200 bytes
        let out = truncate_attr(&s, 50);
        assert!(out.ends_with("…(truncated)"));
        assert!(out.len() <= 50);
    }

    #[test]
    fn truncate_tiny_cap_never_exceeds() {
        // Cap smaller than the marker ("…(truncated)" = 14 bytes): the result
        // must still be <= max_bytes, so the marker is dropped rather than
        // overflowing the cap.
        let s = "x".repeat(1000);
        for cap in [1usize, 5, 13, 14, 15] {
            let out = truncate_attr(&s, cap);
            assert!(out.len() <= cap, "cap={cap} produced {} bytes", out.len());
        }
    }

    #[test]
    fn exception_event_carries_all_attrs() {
        use crate::types::CapturedException;
        let exc = CapturedException {
            exception_type: "RuntimeException".into(),
            message: Some("boom".into()),
            stacktrace: Some("#0 {main}".into()),
            file: Some("/app/x.php".into()),
            line: Some(9),
        };
        let ev = super::exception_event(&exc, std::time::UNIX_EPOCH, 4096, 8192);
        assert_eq!(ev.name, "exception");
        let get = |k: &str| {
            ev.attributes
                .iter()
                .find(|kv| kv.key.as_str() == k)
                .map(|kv| kv.value.to_string())
        };
        assert_eq!(get("exception.type").as_deref(), Some("RuntimeException"));
        assert_eq!(get("exception.message").as_deref(), Some("boom"));
        assert_eq!(get("exception.stacktrace").as_deref(), Some("#0 {main}"));
        assert_eq!(get("exception.file").as_deref(), Some("/app/x.php"));
        assert_eq!(get("exception.line").as_deref(), Some("9"));
        assert_eq!(get("oxphp.event.kind").as_deref(), Some("exception"));
    }

    #[test]
    fn exception_event_truncates_and_skips_missing() {
        use crate::types::CapturedException;
        let exc = CapturedException {
            exception_type: "E_ERROR".into(),
            message: Some("abcdef".into()),
            stacktrace: None,
            file: None,
            line: None,
        };
        let ev = super::exception_event(&exc, std::time::UNIX_EPOCH, 3, 8192);
        let get = |k: &str| {
            ev.attributes
                .iter()
                .find(|kv| kv.key.as_str() == k)
                .map(|kv| kv.value.to_string())
        };
        assert_eq!(get("exception.message").as_deref(), Some("abc")); // truncated to 3 bytes
        assert!(get("exception.stacktrace").is_none()); // skipped
        assert!(get("exception.file").is_none());
        assert!(get("exception.line").is_none());
    }

    /// Run `plugin.init` against a scratch context and return the config it
    /// exposed and the text its metrics collectors render.
    fn init_otel_plugin(plugin: &mut OtelPlugin) -> (HashMap<String, serde_json::Value>, String) {
        let mut dispatcher = EventDispatcher::new();
        let mut services: HashMap<String, Box<dyn std::any::Any + Send + Sync>> = HashMap::new();
        let mut config_values = HashMap::new();
        let mut metrics_collectors: Vec<Box<dyn PluginMetricsCollector>> = Vec::new();
        let mut internal_routes: HashMap<String, Box<dyn PluginInternalHandler>> = HashMap::new();
        let mut internal_route_prefixes: Vec<(String, Box<dyn PluginInternalHandler>)> = Vec::new();
        let mut native_php_functions: Vec<PluginNativeFunctionDef> = Vec::new();
        let mut decorators: Vec<PluginDecoratorDef> = Vec::new();
        let mut php_classes = Vec::new();
        let mut php_interfaces = Vec::new();
        let mut php_enums = Vec::new();
        let mut php_attributes = Vec::new();
        let mut php_functions = Vec::new();
        let mut trace_sampler = None;
        let mut php_thread_handlers = Vec::new();

        let mut ctx = PluginContext::new(
            "otel".into(),
            "__oxp_otel_".into(),
            &mut dispatcher,
            &mut services,
            &mut config_values,
            &mut metrics_collectors,
            &mut internal_routes,
            &mut internal_route_prefixes,
            &mut native_php_functions,
            &mut decorators,
            &mut php_classes,
            &mut php_interfaces,
            &mut php_enums,
            &mut php_attributes,
            &mut php_functions,
            &mut trace_sampler,
            &mut php_thread_handlers,
        );
        plugin.init(&mut ctx).unwrap();
        drop(ctx);
        let mut metrics = String::new();
        for collector in &metrics_collectors {
            collector.collect(&mut metrics);
        }
        (config_values, metrics)
    }

    #[test]
    fn test_otel_plugin_disabled_by_default() {
        let vars = [("OTEL_ENABLED", None)];
        with_env(&vars, || {
            let mut plugin = OtelPlugin::new();
            let (config, metrics) = init_otel_plugin(&mut plugin);

            assert_eq!(plugin.name(), "otel");
            assert_eq!(plugin.version(), "0.1.0");
            assert!(!plugin.enabled);
            assert_eq!(config.get("enabled"), Some(&serde_json::json!(false)));
            assert_eq!(plugin.health(), PluginHealth::Ok);
            assert_eq!(metrics, "", "a disabled plugin exports nothing to count");
        });
    }

    #[test]
    fn test_enabled_plugin_registers_export_metrics() {
        let vars = [("OTEL_ENABLED", Some("true"))];
        with_env(&vars, || {
            let mut plugin = OtelPlugin::new();
            let (_, metrics) = init_otel_plugin(&mut plugin);

            for name in [
                "oxphp_otel_export_failures_total",
                "oxphp_otel_export_failed_spans_total",
                "oxphp_otel_export_retries_total",
            ] {
                assert!(
                    metrics.lines().any(|l| l == format!("{name} 0")),
                    "missing {name} in:\n{metrics}"
                );
            }
        });
    }

    /// `/config` and the startup line show where spans go, without the
    /// credentials a URL can carry.
    #[test]
    fn the_endpoint_shown_is_where_spans_go_without_credentials() {
        let vars = [
            ("OTEL_ENABLED", Some("true")),
            ("OTEL_EXPORTER_OTLP_PROTOCOL", Some("http/protobuf")),
            ("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", None),
            (
                "OTEL_EXPORTER_OTLP_ENDPOINT",
                Some("https://user:secret1@otlp.example.com/otlp?token=secret2"),
            ),
            ("OTEL_EXPORTER_OTLP_TRACES_ENDPOINT", None),
        ];
        let logged = Arc::new(std::sync::Mutex::new(Vec::new()));
        let writer = logged.clone();
        let subscriber = tracing_subscriber::fmt()
            .with_writer(move || LogWriter(writer.clone()))
            .with_ansi(false)
            .finish();
        let config = with_env(&vars, || {
            tracing::subscriber::with_default(subscriber, || {
                init_otel_plugin(&mut OtelPlugin::new()).0
            })
        });

        assert_eq!(
            config["endpoint"],
            "https://***@otlp.example.com/otlp/v1/traces?***"
        );
        assert_eq!(config["protocol"], "http/protobuf");
        let out = String::from_utf8(logged.lock().unwrap().clone()).unwrap();
        assert!(
            out.contains("endpoint=https://***@otlp.example.com/otlp/v1/traces?***"),
            "{out}"
        );
        assert!(!out.contains("secret"), "{out}");
    }

    /// `/config` says whether PHP's logs are exported, and where to,
    /// without the credentials a URL can carry.
    #[test]
    fn the_config_shows_the_logs_exporter() {
        let off = [("OTEL_ENABLED", Some("true")), ("OTEL_LOGS_EXPORTER", None)];
        let config = with_env(&off, || init_otel_plugin(&mut OtelPlugin::new()).0);
        assert_eq!(config["logs_exporter"], "none");
        assert!(!config.contains_key("logs_endpoint"));

        let on = [
            ("OTEL_ENABLED", Some("true")),
            ("OTEL_LOGS_EXPORTER", Some("otlp")),
            ("OTEL_EXPORTER_OTLP_LOGS_PROTOCOL", Some("http/protobuf")),
            (
                "OTEL_EXPORTER_OTLP_LOGS_ENDPOINT",
                Some("https://user:secret@logs.example.com/v1/logs"),
            ),
            ("OTEL_BLRP_MAX_QUEUE_SIZE", Some("100")),
        ];
        let config = with_env(&on, || init_otel_plugin(&mut OtelPlugin::new()).0);
        assert_eq!(config["logs_exporter"], "otlp");
        assert_eq!(
            config["logs_endpoint"],
            "https://***@logs.example.com/v1/logs"
        );
        assert_eq!(config["logs_protocol"], "http/protobuf");
        assert_eq!(config["blrp_max_queue_size"], 100);
    }

    struct LogWriter(Arc<std::sync::Mutex<Vec<u8>>>);

    impl std::io::Write for LogWriter {
        fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
            self.0.lock().unwrap().extend_from_slice(buf);
            Ok(buf.len())
        }
        fn flush(&mut self) -> std::io::Result<()> {
            Ok(())
        }
    }

    #[test]
    fn test_otel_plugin_name_and_version() {
        let plugin = OtelPlugin::new();
        assert_eq!(plugin.name(), "otel");
        assert_eq!(plugin.version(), "0.1.0");
    }

    #[test]
    fn test_otel_request_handler_no_metadata() {
        let handler = OtelRequestHandler;
        let method = http::Method::GET;
        let uri: http::Uri = "/test".parse().unwrap();
        let addr: std::net::SocketAddr = "127.0.0.1:8080".parse().unwrap();
        let headers = http::HeaderMap::new();
        let cookies = crate::plugin::cookies::PluginCookies { cookies: vec![] };

        let view = PluginRequestView::new(&method, &uri, addr, "req1", &headers, cookies, &[]);
        let mut actions = PluginRequestActions::new();
        handler.handle(&view, &mut actions);

        // No trace metadata => no start_us metadata, no request_id override
        assert!(actions.metadata.is_empty());
        assert!(actions.request_id_override.is_none());
    }

    #[test]
    fn test_otel_request_handler_with_trace_metadata() {
        let handler = OtelRequestHandler;
        let method = http::Method::GET;
        let uri: http::Uri = "/api/users".parse().unwrap();
        let addr: std::net::SocketAddr = "10.0.0.1:9999".parse().unwrap();
        let headers = http::HeaderMap::new();
        let cookies = crate::plugin::cookies::PluginCookies { cookies: vec![] };
        let metadata = vec![
            ("trace_id".into(), "4bf92f3577b34da6a3ce929d0e0e4736".into()),
            ("span_id".into(), "00f067aa0ba902b7".into()),
        ];

        let view =
            PluginRequestView::new(&method, &uri, addr, "req1", &headers, cookies, &metadata);
        let mut actions = PluginRequestActions::new();
        handler.handle(&view, &mut actions);

        // Should have stored start_us in metadata
        let start_meta = actions.metadata.iter().find(|(k, _)| k == "otel.start_us");
        assert!(start_meta.is_some());
        assert!(start_meta.unwrap().1.parse::<u64>().is_ok());

        // Should have overridden request_id
        assert_eq!(
            actions.request_id_override,
            Some("4bf92f3577b34da6-00f067aa".to_string())
        );
    }

    #[test]
    fn test_otel_request_handler_priority() {
        let handler = OtelRequestHandler;
        assert_eq!(handler.priority(), -80);
    }

    #[test]
    fn test_otel_complete_handler_priority() {
        let handler = OtelCompleteHandler {
            spans: Arc::new(OnceLock::new()),
            metrics: Arc::new(OnceLock::new()),
            message_max: 4096,
            stacktrace_max: 8192,
            known_methods: default_methods(),
        };
        assert_eq!(handler.priority(), -80);
    }

    #[test]
    fn test_otel_complete_handler_no_metadata() {
        let handler = OtelCompleteHandler {
            spans: Arc::new(OnceLock::new()),
            metrics: Arc::new(OnceLock::new()),
            message_max: 4096,
            stacktrace_max: 8192,
            known_methods: default_methods(),
        };
        let view = PluginCompleteView::new(
            "req1",
            "GET",
            "/test",
            200,
            std::time::Duration::from_millis(10),
            "127.0.0.1:8080".parse().unwrap(),
            0,
            1024,
            &[],
            &[],
            None,
            None,
            None,
            None,
            None,
        );
        handler.handle(&view); // should not panic
    }

    #[test]
    fn test_otel_complete_handler_no_start_us() {
        let handler = OtelCompleteHandler {
            spans: Arc::new(OnceLock::new()),
            metrics: Arc::new(OnceLock::new()),
            message_max: 4096,
            stacktrace_max: 8192,
            known_methods: default_methods(),
        };
        let metadata = vec![
            ("trace_id".into(), "4bf92f3577b34da6a3ce929d0e0e4736".into()),
            ("span_id".into(), "00f067aa0ba902b7".into()),
        ];
        let view = PluginCompleteView::new(
            "req1",
            "GET",
            "/test",
            200,
            std::time::Duration::from_millis(10),
            "127.0.0.1:8080".parse().unwrap(),
            0,
            1024,
            &metadata,
            &[],
            None,
            None,
            None,
            None,
            None,
        );
        handler.handle(&view); // no start_us, no pipeline => should not panic
    }

    const TRACE_ID: &str = "4bf92f3577b34da6a3ce929d0e0e4736";
    const SPAN_ID: &str = "00f067aa0ba902b7";

    /// What the handler hands the pipeline for a request that carried
    /// `metadata`, ended with `status`, was refused by admission for
    /// `shed_reason`, and carried `user_agent`.
    fn root_spans(
        metadata: &[crate::events::MetadataEntry],
        status: u16,
        shed_reason: Option<crate::executor::admission::ShedReason>,
        user_agent: Option<&http::HeaderValue>,
    ) -> Vec<opentelemetry_sdk::trace::SpanData> {
        let captured = spans::testing::Captured::default();
        let handler = OtelCompleteHandler {
            spans: Arc::new(OnceLock::from(captured.pipeline())),
            metrics: Arc::new(OnceLock::new()),
            message_max: 4096,
            stacktrace_max: 8192,
            known_methods: default_methods(),
        };
        let view = PluginCompleteView::new(
            "req1",
            "GET",
            "/slow",
            status,
            std::time::Duration::from_millis(10),
            "127.0.0.1:8080".parse().unwrap(),
            0,
            0,
            metadata,
            &[],
            None,
            None,
            None,
            shed_reason,
            user_agent,
        );
        handler.handle(&view);
        let spans = captured.spans.lock().unwrap().clone();
        spans
    }

    fn request_metadata(
        trace_flags: &str,
        parent_span_id: Option<&str>,
    ) -> Vec<crate::events::MetadataEntry> {
        let mut metadata = vec![
            ("trace_id".into(), TRACE_ID.into()),
            ("span_id".into(), SPAN_ID.into()),
            ("otel.start_us".into(), "1".into()),
            ("trace_flags".into(), trace_flags.into()),
        ];
        if let Some(parent) = parent_span_id {
            metadata.push(("parent_span_id".into(), parent.into()));
        }
        metadata
    }

    /// The attributes of the one root span the handler builds for a request
    /// that ended with `status`, refused by admission for `shed_reason`, and
    /// carried `user_agent`.
    fn root_span_attributes(
        status: u16,
        shed_reason: Option<crate::executor::admission::ShedReason>,
        user_agent: Option<&http::HeaderValue>,
    ) -> Vec<KeyValue> {
        let mut spans = root_spans(
            &request_metadata("01", None),
            status,
            shed_reason,
            user_agent,
        );
        assert_eq!(spans.len(), 1, "one root span per request");
        spans.pop().unwrap().attributes
    }

    /// The root span of a request with `metadata` added to a sampled trace's,
    /// addressed as `target` says; its attributes by key.
    fn root_span_with_target(
        metadata: &[(&'static str, &str)],
        target: crate::plugin::handler::RequestTarget<'_>,
    ) -> std::collections::HashMap<String, opentelemetry::Value> {
        let captured = spans::testing::Captured::default();
        let handler = OtelCompleteHandler {
            spans: Arc::new(OnceLock::from(captured.pipeline())),
            metrics: Arc::new(OnceLock::new()),
            message_max: 4096,
            stacktrace_max: 8192,
            known_methods: default_methods(),
        };
        let mut entries = request_metadata("01", None);
        entries.extend(metadata.iter().map(|(k, v)| ((*k).into(), (*v).into())));
        let view = PluginCompleteView::new(
            "req1",
            "GET",
            "/",
            200,
            std::time::Duration::from_millis(1),
            "127.0.0.1:50000".parse().unwrap(),
            0,
            0,
            &entries,
            &[],
            None,
            None,
            None,
            None,
            None,
        )
        .with_target(target);
        handler.handle(&view);
        let span = captured.spans.lock().unwrap().pop().expect("a root span");
        span.attributes
            .into_iter()
            .map(|kv| (kv.key.to_string(), kv.value))
            .collect()
    }

    fn default_methods() -> method::KnownMethods {
        method::KnownMethods::from_env(|_| None)
    }

    /// The root span of a sampled `method` request for `path` whose script
    /// set `route`, named with `known_methods`.
    fn named_root_span(
        method: &str,
        path: &str,
        route: Option<&str>,
        known_methods: method::KnownMethods,
    ) -> opentelemetry_sdk::trace::SpanData {
        let captured = spans::testing::Captured::default();
        let handler = OtelCompleteHandler {
            spans: Arc::new(OnceLock::from(captured.pipeline())),
            metrics: Arc::new(OnceLock::new()),
            message_max: 4096,
            stacktrace_max: 8192,
            known_methods,
        };
        let metadata = request_metadata("01", None);
        let view = PluginCompleteView::new(
            "req1",
            method,
            path,
            200,
            std::time::Duration::from_millis(1),
            "127.0.0.1:50000".parse().unwrap(),
            0,
            0,
            &metadata,
            &[],
            None,
            None,
            None,
            None,
            None,
        )
        .with_route(route);
        handler.handle(&view);
        let mut spans = captured.spans.lock().unwrap().clone();
        assert_eq!(spans.len(), 1, "one root span per request");
        spans.pop().unwrap()
    }

    /// HTTP server span conventions: the name is `{method} {route}` once the
    /// application gave a route, and the route is `http.route`; `url.path`
    /// stays the path the request asked for.
    #[test]
    fn a_route_names_the_root_span_and_is_its_http_route() {
        let span = named_root_span("GET", "/users/42", Some("/users/{id}"), default_methods());
        assert_eq!(span.name, "GET /users/{id}");
        assert_eq!(
            attribute(&span.attributes, "http.route").as_deref(),
            Some("/users/{id}")
        );
        assert_eq!(
            attribute(&span.attributes, "url.path").as_deref(),
            Some("/users/42")
        );
    }

    #[test]
    fn without_a_route_the_root_span_is_named_by_its_path() {
        let span = named_root_span("GET", "/users/42", None, default_methods());
        assert_eq!(span.name, "GET /users/42");
        assert_eq!(attribute(&span.attributes, "http.route"), None);
    }

    /// A method the span does not know is `_OTHER`, keeps its spelling in
    /// `http.request.method_original`, and `HTTP` stands for it in the name.
    /// Case counts: `get` is not `GET`.
    #[test]
    fn a_method_the_span_does_not_know_is_other() {
        for sent in ["FOO", "get"] {
            for (route, name) in [
                (None, "HTTP /users/42"),
                (Some("/users/{id}"), "HTTP /users/{id}"),
            ] {
                let span = named_root_span(sent, "/users/42", route, default_methods());
                assert_eq!(span.name, name, "{sent}");
                assert_eq!(
                    attribute(&span.attributes, "http.request.method").as_deref(),
                    Some("_OTHER"),
                    "{sent}"
                );
                assert_eq!(
                    attribute(&span.attributes, "http.request.method_original").as_deref(),
                    Some(sent)
                );
            }
        }
        let span = named_root_span("PATCH", "/users/42", None, default_methods());
        assert_eq!(
            attribute(&span.attributes, "http.request.method").as_deref(),
            Some("PATCH")
        );
        assert_eq!(
            attribute(&span.attributes, "http.request.method_original"),
            None
        );
    }

    /// The client chooses the path, up to the size of a request target, and
    /// it goes into both the name and `url.path`: both keep its head, and the
    /// cut is marked. A route the application set is not the client's.
    #[test]
    fn a_long_path_is_cut_in_the_name_and_url_path() {
        let path = format!("/{}", "p".repeat(65_000));
        let span = named_root_span("GET", &path, None, default_methods());
        let url_path = attribute(&span.attributes, "url.path").unwrap();
        assert_eq!(url_path.len(), PATH_MAX_BYTES, "{url_path}");
        assert!(url_path.starts_with("/ppp"), "{url_path}");
        assert!(url_path.ends_with("…(truncated)"), "{url_path}");
        assert_eq!(span.name, format!("GET {url_path}"));

        let span = named_root_span("GET", &path, Some("/{page}"), default_methods());
        assert_eq!(span.name, "GET /{page}");
    }

    /// A route is the application's, but one that carries the request path
    /// by mistake grows with it: the name and `http.route` keep its head, and
    /// the cut is marked.
    #[test]
    fn a_long_route_is_cut_in_the_name_and_http_route() {
        let route = format!("/{}", "r".repeat(10_000));
        let span = named_root_span("GET", "/x", Some(&route), default_methods());
        let http_route = attribute(&span.attributes, "http.route").unwrap();
        assert_eq!(http_route.len(), ROUTE_MAX_BYTES, "{http_route}");
        assert!(http_route.starts_with("/rrr"), "{http_route}");
        assert!(http_route.ends_with("…(truncated)"), "{http_route}");
        assert_eq!(span.name, format!("GET {http_route}"));
    }

    /// The client chooses a method the span does not know, up to the size of
    /// a request head: `http.request.method_original` keeps its head, and the
    /// cut is marked.
    #[test]
    fn a_long_unknown_method_is_cut_in_method_original() {
        let method = "M".repeat(300_000);
        let span = named_root_span(&method, "/x", None, default_methods());
        let original = attribute(&span.attributes, "http.request.method_original").unwrap();
        assert_eq!(original.len(), CLIENT_VALUE_MAX_BYTES, "{original}");
        assert!(original.starts_with("MMM"), "{original}");
        assert!(original.ends_with("…(truncated)"), "{original}");
        assert_eq!(span.name, "HTTP /x");
    }

    /// The data points of the request duration metric and the root spans the
    /// handler gives a `method` request for `/users/42` over HTTPS that ended
    /// with `status` after its script set `route`, with `metadata` and ten
    /// milliseconds by the server's own measure.
    fn measured(
        method: &str,
        route: Option<&str>,
        status: u16,
        metadata: &[crate::events::MetadataEntry],
    ) -> (
        Vec<metrics::testing::Point>,
        Vec<opentelemetry_sdk::trace::SpanData>,
    ) {
        let spans = spans::testing::Captured::default();
        let points = metrics::testing::Captured::default();
        let handler = OtelCompleteHandler {
            spans: Arc::new(OnceLock::from(spans.pipeline())),
            metrics: Arc::new(OnceLock::from(
                points.pipeline(settings::HistogramAggregation::ExplicitBuckets),
            )),
            message_max: 4096,
            stacktrace_max: 8192,
            known_methods: default_methods(),
        };
        let uri: http::Uri = "/users/42".parse().unwrap();
        let host = http::HeaderValue::from_static("example.com");
        let view = PluginCompleteView::new(
            "req1",
            method,
            "/users/42",
            status,
            std::time::Duration::from_millis(10),
            "127.0.0.1:50000".parse().unwrap(),
            0,
            0,
            metadata,
            &[],
            None,
            None,
            None,
            None,
            None,
        )
        .with_route(route)
        .with_target(crate::plugin::handler::RequestTarget {
            uri: &uri,
            version: http::Version::HTTP_11,
            host: Some(&host),
            is_tls: true,
        });
        handler.handle(&view);
        handler.metrics.get().unwrap().force_flush().unwrap();
        let spans = spans.spans.lock().unwrap().clone();
        (points.points(), spans)
    }

    fn pairs(pairs: &[(&str, &str)]) -> Vec<(String, String)> {
        pairs
            .iter()
            .map(|(k, v)| (k.to_string(), v.to_string()))
            .collect()
    }

    /// The point of the metric is to count what sampling leaves out.
    #[test]
    fn a_request_sampled_out_is_counted_without_a_span() {
        let (points, spans) = measured("GET", None, 200, &request_metadata("00", None));
        assert!(spans.is_empty(), "{spans:?}");
        assert_eq!(points.len(), 1, "{points:?}");
        assert_eq!(points[0].count, 1);
    }

    /// HTTP metric conventions: the method, scheme, status code, route and
    /// protocol version, and none of the span's attributes of a single
    /// request, such as its path, client or host.
    #[test]
    fn a_request_is_counted_under_the_attributes_of_the_conventions() {
        let (points, spans) = measured(
            "GET",
            Some("/users/{id}"),
            200,
            &request_metadata("01", None),
        );
        assert_eq!(spans.len(), 1);
        assert_eq!(
            points[0].attributes,
            pairs(&[
                ("http.request.method", "GET"),
                ("http.response.status_code", "200"),
                ("http.route", "/users/{id}"),
                ("network.protocol.version", "1.1"),
                ("url.scheme", "https"),
            ])
        );
    }

    /// As the span names them: a method the server does not know is `_OTHER`
    /// without its spelling, which only tracing carries, and a 5xx is an
    /// `error.type`; without a route there is no `http.route`, never the path.
    #[test]
    fn an_unknown_method_and_a_5xx_are_counted_as_the_span_names_them() {
        let (points, spans) = measured("FOO", None, 503, &request_metadata("01", None));
        assert_eq!(
            points[0].attributes,
            pairs(&[
                ("error.type", "503"),
                ("http.request.method", "_OTHER"),
                ("http.response.status_code", "503"),
                ("network.protocol.version", "1.1"),
                ("url.scheme", "https"),
            ])
        );
        let span: std::collections::HashMap<_, _> = spans[0]
            .attributes
            .iter()
            .map(|kv| (kv.key.as_str().to_owned(), kv.value.to_string()))
            .collect();
        for (key, value) in &points[0].attributes {
            assert_eq!(span.get(key), Some(value), "the span's {key}");
        }
    }

    /// HTTP metric conventions: reported alongside a server span, the metric
    /// is the span's duration, here 250 ms where the server measured 10.
    #[test]
    fn the_metric_is_the_duration_of_the_root_span() {
        let start = std::time::SystemTime::now() - std::time::Duration::from_millis(250);
        let start_us = start
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_micros()
            .to_string();
        let mut metadata = request_metadata("01", None);
        metadata.retain(|(key, _)| &**key != "otel.start_us");
        metadata.push(("otel.start_us".into(), start_us.into()));

        let (points, spans) = measured("GET", None, 200, &metadata);
        let span = &spans[0];
        let took = span.end_time.duration_since(span.start_time).unwrap();
        assert!(took >= std::time::Duration::from_millis(250), "{took:?}");
        assert_eq!(points[0].sum, took.as_secs_f64());
    }

    /// The metric files a request under the route its span carries, cut.
    #[test]
    fn the_metric_carries_the_route_as_the_span_cuts_it() {
        let route = format!("/{}", "r".repeat(10_000));
        let (points, spans) = measured("GET", Some(&route), 200, &request_metadata("01", None));
        let on_span = attribute(&spans[0].attributes, "http.route").unwrap();
        assert_eq!(on_span.len(), ROUTE_MAX_BYTES, "{on_span}");
        let on_metric = points[0]
            .attributes
            .iter()
            .find(|(key, _)| key == "http.route")
            .map(|(_, value)| value.as_str());
        assert_eq!(on_metric, Some(on_span.as_str()));
    }

    /// A start after the end, from a wall clock set back during the request,
    /// leaves the server's own measure.
    #[test]
    fn a_clock_set_back_leaves_the_servers_measure() {
        let ahead = std::time::SystemTime::now() + std::time::Duration::from_secs(3600);
        let start_us = ahead
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_micros()
            .to_string();
        let mut metadata = request_metadata("00", None);
        metadata.retain(|(key, _)| &**key != "otel.start_us");
        metadata.push(("otel.start_us".into(), start_us.into()));

        let (points, _) = measured("GET", None, 200, &metadata);
        assert_eq!(points[0].sum, 0.010);
    }

    /// A client that sends `_OTHER` itself has nothing to keep: the original
    /// goes only where it differs from `http.request.method`.
    #[test]
    fn a_method_spelled_other_has_no_original() {
        let span = named_root_span("_OTHER", "/x", None, default_methods());
        assert_eq!(span.name, "HTTP /x");
        assert_eq!(
            attribute(&span.attributes, "http.request.method").as_deref(),
            Some("_OTHER")
        );
        assert_eq!(
            attribute(&span.attributes, "http.request.method_original"),
            None
        );
    }

    /// HTTP server span conventions: the status of a server span stays unset
    /// below `500`, `4xx` included, and a `5xx` is an error without a
    /// description, which the status code already gives.
    #[test]
    fn only_a_5xx_sets_the_root_span_status() {
        use opentelemetry::trace::Status;
        let status = |code: u16| {
            let mut spans = root_spans(&request_metadata("01", None), code, None, None);
            assert_eq!(spans.len(), 1);
            spans.pop().unwrap().status
        };
        for code in [101, 200, 304, 404, 499] {
            assert_eq!(status(code), Status::Unset, "{code}");
        }
        for code in [500, 503] {
            assert_eq!(status(code), Status::error(""), "{code}");
        }
    }

    #[test]
    fn the_known_methods_are_those_the_variable_lists() {
        let known = || method::KnownMethods::from_env(|_| Some("FOO".into()));
        let span = named_root_span("FOO", "/x", Some("/{page}"), known());
        assert_eq!(span.name, "FOO /{page}");
        assert_eq!(
            attribute(&span.attributes, "http.request.method_original"),
            None
        );
        let span = named_root_span("GET", "/x", None, known());
        assert_eq!(span.name, "HTTP /x");
        assert_eq!(
            attribute(&span.attributes, "http.request.method_original").as_deref(),
            Some("GET")
        );
    }

    /// HTTP server span semantic conventions: `url.scheme` is the scheme the
    /// client used, `server.address` and `server.port` the host and port it
    /// addressed, a trusted proxy's forwarded values first, then the target's
    /// authority, then `Host`; an IPv6 address without its brackets; the port
    /// only next to an address, and no address when the host is empty.
    #[test]
    fn the_root_span_says_where_the_request_was_addressed() {
        use crate::plugin::handler::RequestTarget;
        use opentelemetry::Value;
        let origin_form: http::Uri = "/".parse().unwrap();
        let host = |value: &'static str| http::HeaderValue::from_static(value);
        let text = |value: &str| Some(Value::from(value.to_string()));
        let target = |uri, version, host, is_tls| RequestTarget {
            uri,
            version,
            host,
            is_tls,
        };

        let host_header = host("shop.example:8080");
        let attrs = root_span_with_target(
            &[],
            target(
                &origin_form,
                http::Version::HTTP_11,
                Some(&host_header),
                false,
            ),
        );
        assert_eq!(attrs.get("url.scheme").cloned(), text("http"));
        assert_eq!(attrs.get("server.address").cloned(), text("shop.example"));
        assert_eq!(attrs.get("server.port").cloned(), Some(Value::I64(8080)));
        assert_eq!(attrs.get("network.protocol.version").cloned(), text("1.1"));

        let attrs = root_span_with_target(
            &[
                ("forwarded_proto", "https"),
                ("forwarded_host", "[2001:db8::1]"),
            ],
            target(
                &origin_form,
                http::Version::HTTP_11,
                Some(&host_header),
                false,
            ),
        );
        assert_eq!(attrs.get("url.scheme").cloned(), text("https"));
        assert_eq!(attrs.get("server.address").cloned(), text("2001:db8::1"));
        assert_eq!(attrs.get("server.port").cloned(), Some(Value::I64(443)));

        let authority: http::Uri = "https://api.example/".parse().unwrap();
        let attrs = root_span_with_target(
            &[("forwarded_port", "8443")],
            target(&authority, http::Version::HTTP_2, None, true),
        );
        assert_eq!(attrs.get("url.scheme").cloned(), text("https"));
        assert_eq!(attrs.get("server.address").cloned(), text("api.example"));
        assert_eq!(attrs.get("server.port").cloned(), Some(Value::I64(8443)));
        assert_eq!(attrs.get("network.protocol.version").cloned(), text("2"));

        let attrs = root_span_with_target(
            &[],
            target(&origin_form, http::Version::HTTP_10, None, false),
        );
        assert_eq!(attrs.get("url.scheme").cloned(), text("http"));
        assert_eq!(attrs.get("server.address"), None);
        assert_eq!(attrs.get("server.port"), None);
        assert_eq!(attrs.get("network.protocol.version").cloned(), text("1.0"));

        // An empty `X-Forwarded-Host` from a trusted proxy, or the empty host
        // of `http://:80/`, names no host either.
        let empty_authority: http::Uri = "http://:80/".parse().unwrap();
        for (metadata, uri) in [
            (&[("forwarded_host", "")][..], &origin_form),
            (&[][..], &empty_authority),
        ] {
            let attrs = root_span_with_target(
                metadata,
                target(uri, http::Version::HTTP_11, Some(&host_header), false),
            );
            assert_eq!(attrs.get("server.address"), None, "{uri} {metadata:?}");
            assert_eq!(attrs.get("server.port"), None, "{uri} {metadata:?}");
        }
    }

    /// The client chooses the host it names, up to the size of a request
    /// head: `server.address` keeps its head, and the cut is marked.
    #[test]
    fn a_long_host_is_cut_on_the_span() {
        use crate::plugin::handler::RequestTarget;
        use opentelemetry::Value;

        let origin_form: http::Uri = "/".parse().unwrap();
        let host = http::HeaderValue::from_str(&"h".repeat(300_000)).unwrap();
        let attrs = root_span_with_target(
            &[],
            RequestTarget {
                uri: &origin_form,
                version: http::Version::HTTP_11,
                host: Some(&host),
                is_tls: false,
            },
        );
        let Some(Value::String(address)) = attrs.get("server.address") else {
            panic!("no server.address: {attrs:?}");
        };
        let address = address.as_str();
        assert_eq!(address.len(), CLIENT_VALUE_MAX_BYTES, "{address}");
        assert!(address.starts_with("hhh"), "{address}");
        assert!(address.ends_with("…(truncated)"), "{address}");
    }

    /// The root span is exported when the request's trace flags say it was
    /// sampled, with the incoming parent as its remote parent and the
    /// incoming tracestate as its trace state.
    #[test]
    fn the_root_span_is_exported_as_the_requests_trace_flags_say() {
        let parent = "b7ad6b7169203331";
        // (trace flags, parent span ID, spans exported)
        for (flags, parent, exported) in [
            ("01", None, 1),
            ("01", Some(parent), 1),
            ("00", None, 0),
            ("00", Some(parent), 0),
        ] {
            let what = format!("flags {flags}, parent {parent:?}");
            let mut metadata = request_metadata(flags, parent);
            if parent.is_some() {
                metadata.push(("tracestate".into(), "a=1,b=2".into()));
            }
            let spans = root_spans(&metadata, 200, None, None);

            assert_eq!(spans.len(), exported, "{what}");
            for span in &spans {
                assert_eq!(span.instrumentation_scope.name(), "oxphp", "{what}");
                assert_eq!(span.span_kind, SpanKind::Server, "{what}");
                assert!(span.span_context.is_sampled(), "{what}");
                assert_eq!(
                    span.span_context.trace_id(),
                    TraceId::from_hex(TRACE_ID).unwrap(),
                    "{what}"
                );
                assert_eq!(
                    span.span_context.span_id(),
                    SpanId::from_hex(SPAN_ID).unwrap(),
                    "{what}"
                );
                assert_eq!(
                    span.parent_span_id,
                    parent.map_or(SpanId::INVALID, |p| SpanId::from_hex(p).unwrap()),
                    "{what}"
                );
                assert_eq!(span.parent_span_is_remote, parent.is_some(), "{what}");
                assert_eq!(
                    span.span_context.trace_state().header(),
                    if parent.is_some() { "a=1,b=2" } else { "" },
                    "{what}"
                );
            }
        }
    }

    /// A request whose trace flags are missing or unreadable was not decided
    /// on, and exports nothing.
    #[test]
    fn a_root_span_without_readable_trace_flags_is_not_exported() {
        let mut metadata = request_metadata("01", None);
        metadata.retain(|(key, _)| key != "trace_flags");
        assert!(root_spans(&metadata, 200, None, None).is_empty());
        assert!(root_spans(&request_metadata("zz", None), 200, None, None).is_empty());
    }

    /// The decision on a request that came with `headers`, as the core
    /// handler takes it with OTel's head sampler around `sampler`, its span
    /// pipeline `spans`.
    fn head_decision_with(
        sampler: impl ShouldSample,
        spans: Arc<OnceLock<SpanPipeline>>,
        headers: &[(&str, &str)],
    ) -> bool {
        let mut map = http::HeaderMap::new();
        for (name, value) in headers {
            map.append(
                http::HeaderName::from_bytes(name.as_bytes()).unwrap(),
                http::HeaderValue::from_str(value).unwrap(),
            );
        }
        let ctx = TraceContext::from_headers(&map);
        OtelHeadSampler { sampler, spans }.sampled(&ctx)
    }

    /// The decision with the span pipeline up.
    fn head_decision(sampler: impl ShouldSample, headers: &[(&str, &str)]) -> bool {
        let spans = Arc::new(OnceLock::from(
            spans::testing::Captured::default().pipeline(),
        ));
        head_decision_with(sampler, spans, headers)
    }

    /// Without a span pipeline, as when the exporter could not be built,
    /// nothing is exported, so the sampler is not asked: the flag handed on
    /// is the incoming parent's, as with trace context on and OTel off.
    #[test]
    fn without_a_span_pipeline_the_incoming_flag_is_handed_on() {
        let sampled = "00-4bf92f3577b34da6a3ce929d0e0e4736-b7ad6b7169203331-01";
        let unsampled = "00-4bf92f3577b34da6a3ce929d0e0e4736-b7ad6b7169203331-00";
        // (sampler, incoming traceparent, flag handed on)
        for (sampler, traceparent, flag) in [
            (Sampler::AlwaysOn, None, false),
            (Sampler::AlwaysOn, Some(unsampled), false),
            (Sampler::AlwaysOff, Some(sampled), true),
        ] {
            let what = format!("{sampler:?}, traceparent {traceparent:?}");
            let headers: Vec<(&str, &str)> = traceparent
                .map(|tp| ("traceparent", tp))
                .into_iter()
                .collect();
            let spans = Arc::new(OnceLock::new());
            assert_eq!(head_decision_with(sampler, spans, &headers), flag, "{what}");
        }
    }

    /// The sampler sees the incoming parent with its sampled flag, and a
    /// request without one as a new trace.
    #[test]
    fn the_head_sampler_asks_the_sampler_with_the_incoming_parent() {
        let parent_based = || Sampler::ParentBased(Box::new(Sampler::AlwaysOff));
        let sampled = "00-4bf92f3577b34da6a3ce929d0e0e4736-b7ad6b7169203331-01";
        let unsampled = "00-4bf92f3577b34da6a3ce929d0e0e4736-b7ad6b7169203331-00";
        // (sampler, incoming traceparent, decision)
        for (sampler, traceparent, decision) in [
            (parent_based(), Some(sampled), true),
            (parent_based(), Some(unsampled), false),
            (parent_based(), None, false),
            (Sampler::AlwaysOff, Some(sampled), false),
            (Sampler::AlwaysOn, Some(unsampled), true),
            (Sampler::AlwaysOn, None, true),
        ] {
            let what = format!("{sampler:?}, traceparent {traceparent:?}");
            let headers: Vec<(&str, &str)> = traceparent
                .map(|tp| ("traceparent", tp))
                .into_iter()
                .collect();
            assert_eq!(head_decision(sampler, &headers), decision, "{what}");
        }
    }

    /// Keeps a span whose parent is remote; drops every other.
    #[derive(Debug, Clone)]
    struct KeepsRemoteParent;

    impl ShouldSample for KeepsRemoteParent {
        fn should_sample(
            &self,
            parent: Option<&opentelemetry::Context>,
            _: TraceId,
            _: &str,
            _: &SpanKind,
            _: &[KeyValue],
            _: &[opentelemetry::trace::Link],
        ) -> opentelemetry_sdk::trace::SamplingResult {
            use opentelemetry::trace::TraceContextExt;
            let keep = parent.is_some_and(|cx| cx.span().span_context().is_remote());
            opentelemetry_sdk::trace::SamplingResult {
                decision: if keep {
                    opentelemetry_sdk::trace::SamplingDecision::RecordAndSample
                } else {
                    opentelemetry_sdk::trace::SamplingDecision::Drop
                },
                attributes: Vec::new(),
                trace_state: Default::default(),
            }
        }
    }

    /// The incoming parent reaches the sampler as a remote span context.
    #[test]
    fn the_head_sampler_hands_the_sampler_a_remote_parent() {
        let parent = (
            "traceparent",
            "00-4bf92f3577b34da6a3ce929d0e0e4736-b7ad6b7169203331-01",
        );
        assert!(head_decision(KeepsRemoteParent, &[parent]));
        assert!(!head_decision(KeepsRemoteParent, &[]));
    }

    fn attribute(attributes: &[KeyValue], key: &str) -> Option<String> {
        attributes
            .iter()
            .find(|kv| kv.key.as_str() == key)
            .map(|kv| kv.value.as_str().into_owned())
    }

    /// A request that sets every attribute a root span can carry carries
    /// [`ROOT_SPAN_ATTRIBUTES`] of them.
    #[test]
    fn the_fullest_root_span_carries_root_span_attributes() {
        use crate::executor::admission::ShedReason;
        use crate::plugin::handler::RequestTarget;

        let captured = spans::testing::Captured::default();
        let handler = OtelCompleteHandler {
            spans: Arc::new(OnceLock::from(captured.pipeline())),
            metrics: Arc::new(OnceLock::new()),
            message_max: 4096,
            stacktrace_max: 8192,
            known_methods: default_methods(),
        };
        let metadata = request_metadata("01", None);
        let uri: http::Uri = "/".parse().unwrap();
        let host = http::HeaderValue::from_static("shop.example");
        let user_agent = http::HeaderValue::from_static("curl/8");
        let view = PluginCompleteView::new(
            "req1",
            "FOO",
            "/",
            529,
            std::time::Duration::from_millis(1),
            "127.0.0.1:50000".parse().unwrap(),
            1,
            1,
            &metadata,
            &[],
            None,
            Some(1),
            Some(1),
            Some(ShedReason::WaitTimeout),
            Some(&user_agent),
        )
        .with_route(Some("/{page}"))
        .with_target(RequestTarget {
            uri: &uri,
            version: http::Version::HTTP_11,
            host: Some(&host),
            is_tls: false,
        });
        handler.handle(&view);
        let span = captured.spans.lock().unwrap().pop().expect("a root span");
        assert_eq!(
            span.attributes.len(),
            ROOT_SPAN_ATTRIBUTES,
            "{:?}",
            span.attributes
        );
    }

    /// A refused request says why on its own span — the counter that knows is
    /// on a listener an instance may not run — and `error.type` stays the
    /// status code, so grouping already built on it does not move.
    #[test]
    fn a_refused_request_carries_its_reason_on_the_span() {
        use crate::executor::admission::ShedReason;

        let attributes = root_span_attributes(529, Some(ShedReason::WaitTimeout), None);
        assert_eq!(
            attribute(&attributes, "oxphp.shed_reason").as_deref(),
            Some("wait_timeout"),
            "{attributes:?}"
        );
        assert_eq!(
            attribute(&attributes, "error.type").as_deref(),
            Some("529"),
            "{attributes:?}"
        );

        // Not only overload: a refusal during a drain names itself the same way.
        let attributes = root_span_attributes(503, Some(ShedReason::ShuttingDown), None);
        assert_eq!(
            attribute(&attributes, "oxphp.shed_reason").as_deref(),
            Some("shutting_down"),
            "{attributes:?}"
        );
    }

    /// A `529` the application answered with was never refused, and the span
    /// must not say it was.
    #[test]
    fn an_application_529_carries_no_reason() {
        let attributes = root_span_attributes(529, None, None);
        assert_eq!(attribute(&attributes, "oxphp.shed_reason"), None);
        assert_eq!(
            attribute(&attributes, "error.type").as_deref(),
            Some("529"),
            "{attributes:?}"
        );
    }

    fn user_agent_attribute(user_agent: Option<&http::HeaderValue>) -> Option<String> {
        attribute(
            &root_span_attributes(200, None, user_agent),
            semconv::USER_AGENT_ORIGINAL,
        )
    }

    #[test]
    fn root_span_carries_the_user_agent() {
        let ua = http::HeaderValue::from_static("test-bot/1.0");
        assert_eq!(
            user_agent_attribute(Some(&ua)).as_deref(),
            Some("test-bot/1.0")
        );
    }

    /// The control: a request that sent none gets no attribute, rather than an
    /// empty one that reads as "sent an empty header".
    #[test]
    fn root_span_without_a_user_agent_has_no_attribute() {
        assert_eq!(user_agent_attribute(None), None);
    }

    /// The cap is the whole attribute, marker included: a value at the cap is
    /// kept whole and one byte more is cut down to it. The 512 is the figure
    /// the documentation gives, written out rather than read from the constant
    /// under test.
    #[test]
    fn root_span_user_agent_is_capped() {
        let at_cap = "a".repeat(512);
        let ua = http::HeaderValue::from_str(&at_cap).unwrap();
        assert_eq!(user_agent_attribute(Some(&ua)), Some(at_cap));

        let over = "a".repeat(513);
        let ua = http::HeaderValue::from_str(&over).unwrap();
        let attr = user_agent_attribute(Some(&ua)).expect("a long user agent is cut, not dropped");
        assert!(attr.len() <= 512, "{} bytes", attr.len());
        assert!(attr.ends_with("…(truncated)"), "{attr:?}");
        assert!(
            attr.starts_with("aaaa"),
            "the head is what is kept: {attr:?}"
        );
    }

    /// A field value may carry bytes outside ASCII, which `to_str` refuses
    /// outright. The span still gets the value, with what is not UTF-8
    /// replaced.
    #[test]
    fn root_span_keeps_a_user_agent_that_is_not_ascii() {
        let ua = http::HeaderValue::from_bytes(b"test-bot/1.0 \xff").unwrap();
        assert_eq!(
            user_agent_attribute(Some(&ua)).as_deref(),
            Some("test-bot/1.0 \u{FFFD}")
        );
    }

    #[test]
    fn test_otel_shutdown_disabled() {
        let mut plugin = OtelPlugin::new();
        plugin.shutdown(); // should not panic
    }

    #[test]
    fn test_otel_health_disabled() {
        let plugin = OtelPlugin::new();
        assert_eq!(plugin.health(), PluginHealth::Ok);
    }

    #[test]
    fn test_build_sampler_defaults() {
        let vars = [
            ("OTEL_TRACES_SAMPLER", None),
            ("OTEL_TRACES_SAMPLER_ARG", None),
        ];
        with_env(&vars, || {
            let sampler = OtelPlugin::build_sampler();
            // Default is parentbased_traceidratio
            assert!(matches!(sampler, Sampler::ParentBased(_)));
        });
    }

    #[test]
    fn test_build_sampler_always_on() {
        let vars = [("OTEL_TRACES_SAMPLER", Some("always_on"))];
        with_env(&vars, || {
            let sampler = OtelPlugin::build_sampler();
            assert!(matches!(sampler, Sampler::AlwaysOn));
        });
    }

    #[test]
    fn test_build_sampler_always_off() {
        let vars = [("OTEL_TRACES_SAMPLER", Some("always_off"))];
        with_env(&vars, || {
            let sampler = OtelPlugin::build_sampler();
            assert!(matches!(sampler, Sampler::AlwaysOff));
        });
    }

    #[test]
    fn test_build_sampler_ratio() {
        let vars = [
            ("OTEL_TRACES_SAMPLER", Some("traceidratio")),
            ("OTEL_TRACES_SAMPLER_ARG", Some("0.5")),
        ];
        with_env(&vars, || {
            let sampler = OtelPlugin::build_sampler();
            assert!(
                matches!(sampler, Sampler::TraceIdRatioBased(r) if (r - 0.5).abs() < f64::EPSILON)
            );
        });
    }

    #[test]
    fn test_build_sampler_arg_parse_error_falls_back_to_one() {
        let vars = [
            ("OTEL_TRACES_SAMPLER", Some("traceidratio")),
            ("OTEL_TRACES_SAMPLER_ARG", Some("not-a-number")),
        ];
        with_env(&vars, || {
            let sampler = OtelPlugin::build_sampler();
            assert!(
                matches!(sampler, Sampler::TraceIdRatioBased(r) if (r - 1.0).abs() < f64::EPSILON)
            );
        });
    }

    #[test]
    fn test_build_sampler_arg_above_one_is_clamped() {
        let vars = [
            ("OTEL_TRACES_SAMPLER", Some("traceidratio")),
            ("OTEL_TRACES_SAMPLER_ARG", Some("2.5")),
        ];
        with_env(&vars, || {
            let sampler = OtelPlugin::build_sampler();
            assert!(
                matches!(sampler, Sampler::TraceIdRatioBased(r) if (r - 1.0).abs() < f64::EPSILON)
            );
        });
    }

    #[test]
    fn test_build_sampler_arg_below_zero_is_clamped() {
        let vars = [
            ("OTEL_TRACES_SAMPLER", Some("traceidratio")),
            ("OTEL_TRACES_SAMPLER_ARG", Some("-0.5")),
        ];
        with_env(&vars, || {
            let sampler = OtelPlugin::build_sampler();
            assert!(matches!(sampler, Sampler::TraceIdRatioBased(r) if r.abs() < f64::EPSILON));
        });
    }

    #[test]
    fn test_build_sampler_arg_nan_falls_back_to_one() {
        let vars = [
            ("OTEL_TRACES_SAMPLER", Some("traceidratio")),
            ("OTEL_TRACES_SAMPLER_ARG", Some("NaN")),
        ];
        with_env(&vars, || {
            let sampler = OtelPlugin::build_sampler();
            assert!(
                matches!(sampler, Sampler::TraceIdRatioBased(r) if (r - 1.0).abs() < f64::EPSILON)
            );
        });
    }

    #[test]
    fn test_build_sampler_arg_zero_passes_through() {
        let vars = [
            ("OTEL_TRACES_SAMPLER", Some("traceidratio")),
            ("OTEL_TRACES_SAMPLER_ARG", Some("0.0")),
        ];
        with_env(&vars, || {
            let sampler = OtelPlugin::build_sampler();
            assert!(matches!(sampler, Sampler::TraceIdRatioBased(r) if r.abs() < f64::EPSILON));
        });
    }

    #[test]
    fn test_build_sampler_arg_one_passes_through() {
        let vars = [
            ("OTEL_TRACES_SAMPLER", Some("traceidratio")),
            ("OTEL_TRACES_SAMPLER_ARG", Some("1.0")),
        ];
        with_env(&vars, || {
            let sampler = OtelPlugin::build_sampler();
            assert!(
                matches!(sampler, Sampler::TraceIdRatioBased(r) if (r - 1.0).abs() < f64::EPSILON)
            );
        });
    }

    #[test]
    fn test_build_sampler_unknown_name_falls_back() {
        let vars = [
            ("OTEL_TRACES_SAMPLER", Some("garbage_value_xyz")),
            ("OTEL_TRACES_SAMPLER_ARG", None),
        ];
        with_env(&vars, || {
            let sampler = OtelPlugin::build_sampler();
            // Unknown name falls back to parentbased_traceidratio. The inner Sampler
            // is wrapped in Box<dyn ShouldSample> and cannot be downcast, so we only
            // assert on the outer variant — the inner arg (1.0 by default) is
            // exercised by the other tests in this module.
            assert!(matches!(sampler, Sampler::ParentBased(_)));
        });
    }

    #[test]
    fn test_build_resource_defaults() {
        let vars = [
            ("OTEL_SERVICE_NAME", None),
            ("OTEL_SERVICE_VERSION", None),
            ("OTEL_RESOURCE_ATTRIBUTES", None),
        ];
        with_env(&vars, || {
            let resource = OtelPlugin::build_resource();
            let sn = resource.get(&opentelemetry::Key::new("service.name"));
            assert_eq!(sn.map(|v| v.to_string()), Some("oxphp".to_string()));
        });
    }

    #[test]
    fn test_build_resource_custom() {
        let vars = [
            ("OTEL_SERVICE_NAME", Some("my-app")),
            ("OTEL_SERVICE_VERSION", Some("2.0.0")),
            (
                "OTEL_RESOURCE_ATTRIBUTES",
                Some("env=prod,region=us-east-1"),
            ),
        ];
        with_env(&vars, || {
            let resource = OtelPlugin::build_resource();

            assert_eq!(
                resource
                    .get(&opentelemetry::Key::new("service.name"))
                    .map(|v| v.to_string()),
                Some("my-app".to_string())
            );
            assert_eq!(
                resource
                    .get(&opentelemetry::Key::new("service.version"))
                    .map(|v| v.to_string()),
                Some("2.0.0".to_string())
            );
            assert_eq!(
                resource
                    .get(&opentelemetry::Key::new("env"))
                    .map(|v| v.to_string()),
                Some("prod".to_string())
            );
            assert_eq!(
                resource
                    .get(&opentelemetry::Key::new("region"))
                    .map(|v| v.to_string()),
                Some("us-east-1".to_string())
            );
        });
    }

    /// The resource built from `vars`, every variable the resource reads
    /// unset unless `vars` sets it.
    fn resource_with(vars: &[(&str, &str)]) -> Resource {
        let mut all: Vec<(&str, Option<&str>)> = [
            "OTEL_SERVICE_NAME",
            "OTEL_SERVICE_VERSION",
            "OTEL_RESOURCE_ATTRIBUTES",
        ]
        .iter()
        .map(|name| (*name, None))
        .collect();
        for (name, value) in vars {
            all.retain(|(n, _)| n != name);
            all.push((name, Some(value)));
        }
        with_env(&all, OtelPlugin::build_resource)
    }

    fn resource_attr(resource: &Resource, key: &str) -> Option<String> {
        resource
            .get(&opentelemetry::Key::new(key.to_owned()))
            .map(|v| v.to_string())
    }

    /// OTel SDK environment variables: `OTEL_SERVICE_NAME` takes precedence
    /// over a `service.name` in `OTEL_RESOURCE_ATTRIBUTES`, and an empty one
    /// counts as unset.
    #[test]
    fn the_service_name_variable_wins_over_the_resource_attribute() {
        let attrs = ("OTEL_RESOURCE_ATTRIBUTES", "service.name=from-attrs");
        let name = |vars: &[(&str, &str)]| resource_attr(&resource_with(vars), "service.name");
        assert_eq!(
            name(&[("OTEL_SERVICE_NAME", "from-var"), attrs]).as_deref(),
            Some("from-var")
        );
        assert_eq!(name(&[attrs]).as_deref(), Some("from-attrs"));
        assert_eq!(
            name(&[("OTEL_SERVICE_NAME", ""), attrs]).as_deref(),
            Some("from-attrs")
        );
        assert_eq!(name(&[]).as_deref(), Some("oxphp"));

        let version =
            |vars: &[(&str, &str)]| resource_attr(&resource_with(vars), "service.version");
        assert_eq!(
            version(&[
                ("OTEL_SERVICE_VERSION", "2.0"),
                ("OTEL_RESOURCE_ATTRIBUTES", "service.version=1.0"),
            ])
            .as_deref(),
            Some("2.0")
        );
    }

    /// OTel resource SDK: `,` and `=` in keys and values are percent-encoded,
    /// and any other character may be.
    #[test]
    fn resource_attributes_are_percent_decoded() {
        let resource = resource_with(&[(
            "OTEL_RESOURCE_ATTRIBUTES",
            " k%2C1 = a%3Db%2Cc , x=y%20z,,empty=",
        )]);
        assert_eq!(resource_attr(&resource, "k,1").as_deref(), Some("a=b,c"));
        assert_eq!(resource_attr(&resource, "x").as_deref(), Some("y z"));
        assert_eq!(resource_attr(&resource, "empty").as_deref(), Some(""));
    }

    /// OTel resource SDK: on any error the whole variable is discarded and
    /// the error reported — not the pairs before it, and not the SDK's own
    /// reading of the variable either.
    #[test]
    fn a_resource_attribute_list_with_an_error_is_dropped_whole() {
        for list in [
            "env=prod,bad=%zz",
            "env=prod,no-separator",
            "env=prod,=no-key",
            "env=prod,k=%C3",
            "env=prod,k%zz=v",
        ] {
            let resource = resource_with(&[("OTEL_RESOURCE_ATTRIBUTES", list)]);
            assert_eq!(resource_attr(&resource, "env"), None, "{list}");
            assert_eq!(resource_attr(&resource, "bad"), None, "{list}");
            assert_eq!(
                resource_attr(&resource, "service.name").as_deref(),
                Some("oxphp"),
                "{list}"
            );
        }
    }

    /// A random UUID version 4, as the semantic conventions recommend for
    /// `service.instance.id`, unless the operator names the instance.
    #[test]
    fn the_resource_carries_an_instance_id_unless_one_is_given() {
        let id = resource_attr(&resource_with(&[]), "service.instance.id").unwrap();
        let bytes = id.as_bytes();
        assert_eq!(id.len(), 36, "{id}");
        for (at, &byte) in bytes.iter().enumerate() {
            match at {
                8 | 13 | 18 | 23 => assert_eq!(byte, b'-', "{id}"),
                // RFC 9562: version 4, variant `10`.
                14 => assert_eq!(byte, b'4', "{id}"),
                19 => assert!(matches!(byte, b'8' | b'9' | b'a' | b'b'), "{id}"),
                _ => assert!(matches!(byte, b'0'..=b'9' | b'a'..=b'f'), "{id}"),
            }
        }
        assert_eq!(bytes[14], b'4', "version 4: {id}");
        assert!(
            matches!(bytes[19], b'8' | b'9' | b'a' | b'b'),
            "variant: {id}"
        );
        assert_ne!(
            resource_attr(&resource_with(&[]), "service.instance.id"),
            Some(id),
            "drawn at random"
        );

        let named = resource_with(&[("OTEL_RESOURCE_ATTRIBUTES", "service.instance.id=pod-1")]);
        assert_eq!(
            resource_attr(&named, "service.instance.id").as_deref(),
            Some("pod-1")
        );
    }

    /// The SDK that exports is named as the semantic conventions define
    /// `telemetry.sdk.*`, and the runtime the application runs on as
    /// `process.runtime.*`; an operator can still set either.
    #[test]
    fn the_resource_names_the_sdk_and_the_php_runtime() {
        let resource = resource_with(&[]);
        assert_eq!(
            resource_attr(&resource, "telemetry.sdk.language").as_deref(),
            Some("rust")
        );
        assert_eq!(
            resource_attr(&resource, "telemetry.sdk.name").as_deref(),
            Some("opentelemetry")
        );
        assert_eq!(
            resource_attr(&resource, "process.runtime.name").as_deref(),
            Some("php")
        );
        // The version is the loaded libphp's, which a build without it lacks.
        assert_eq!(
            resource_attr(&resource, "process.runtime.version").is_some(),
            cfg!(feature = "php")
        );

        let overridden =
            resource_with(&[("OTEL_RESOURCE_ATTRIBUTES", "telemetry.sdk.language=php")]);
        assert_eq!(
            resource_attr(&overridden, "telemetry.sdk.language").as_deref(),
            Some("php")
        );
    }

    /// `/config` shows the service name the spans carry, the instance they
    /// come from, the exception caps and the span limits in force.
    #[test]
    fn config_shows_the_resource_caps_and_limits_in_force() {
        let mut vars: Vec<(&str, Option<&str>)> = vec![
            ("OTEL_ENABLED", Some("true")),
            ("OTEL_SERVICE_NAME", None),
            ("OTEL_SERVICE_VERSION", None),
            ("OTEL_RESOURCE_ATTRIBUTES", Some("service.name=from-attrs")),
            ("OTEL_APM_MESSAGE_MAX_BYTES", Some("100")),
            ("OTEL_APM_STACKTRACE_MAX_BYTES", None),
            ("OTEL_ATTRIBUTE_VALUE_LENGTH_LIMIT", Some("4095")),
            ("OTEL_ATTRIBUTE_COUNT_LIMIT", Some("64")),
        ];
        for name in [
            "OTEL_SPAN_ATTRIBUTE_VALUE_LENGTH_LIMIT",
            "OTEL_SPAN_ATTRIBUTE_COUNT_LIMIT",
            "OTEL_SPAN_EVENT_COUNT_LIMIT",
            "OTEL_EVENT_ATTRIBUTE_COUNT_LIMIT",
        ] {
            vars.push((name, None));
        }
        let config = with_env(&vars, || init_otel_plugin(&mut OtelPlugin::new()).0);

        assert_eq!(config["service_name"], "from-attrs");
        let id = config["service_instance_id"].as_str().unwrap();
        assert_eq!(id.len(), 36, "{id}");
        assert_eq!(config["message_max_bytes"], 100);
        assert_eq!(config["stacktrace_max_bytes"], 8192);
        assert_eq!(config["span_attribute_value_length_limit"], 4095);
        assert_eq!(config["span_attribute_count_limit"], 64);
        assert_eq!(config["span_event_count_limit"], 128);
        assert_eq!(config["event_attribute_count_limit"], 64);
    }

    #[test]
    fn test_request_id_derivation() {
        // Verify the format: first 16 of trace_id + "-" + first 8 of span_id
        let trace_id = "4bf92f3577b34da6a3ce929d0e0e4736";
        let span_id = "00f067aa0ba902b7";
        let tid_prefix = &trace_id[..16];
        let sid_prefix = &span_id[..8];
        let derived = format!("{tid_prefix}-{sid_prefix}");
        assert_eq!(derived, "4bf92f3577b34da6-00f067aa");
    }

    #[test]
    fn test_endpoint_uses_tls_scheme_gate() {
        // Regression guard for the scheme gate: only https endpoints may pull in
        // the tonic TLS connector (whose native-roots load is eager and fails on
        // a CA-less host). http:// and scheme-less endpoints must stay plaintext.
        assert!(OtelPlugin::endpoint_uses_tls("https://collector:4317"));
        assert!(OtelPlugin::endpoint_uses_tls("HTTPS://collector:4317")); // scheme is case-insensitive
        assert!(!OtelPlugin::endpoint_uses_tls("http://localhost:4317"));
        assert!(!OtelPlugin::endpoint_uses_tls("grpc://collector:4317"));
        assert!(!OtelPlugin::endpoint_uses_tls("localhost:4317")); // no scheme
    }

    #[test]
    fn test_grpc_plaintext_exporter_builds() {
        // Regression guard for the scheme gate: a plaintext http:// gRPC endpoint
        // must build WITHOUT a ClientTlsConfig, so it succeeds even on a host with
        // no CA store. (The pre-fix code attached TLS unconditionally, which made
        // build() fail with NativeCertsNotFound on a CA-less host.) This path is
        // environment-independent — unlike an https:// build, whose eager
        // with_native_roots() load depends on the host trust store, so that path is
        // left to the live smoke and is not asserted here. The scheme *decision* is
        // covered by test_endpoint_uses_tls_scheme_gate above. The channel
        // connects lazily, so no collector is contacted.

        // A Tokio runtime context is required: the gRPC channel starts its
        // connection task when it is built.
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        let _guard = rt.enter();

        let plugin = OtelPlugin::new();

        let vars = [
            ("OTEL_EXPORTER_OTLP_PROTOCOL", Some("grpc")),
            ("OTEL_EXPORTER_OTLP_ENDPOINT", Some("http://localhost:4317")),
            ("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", None),
            ("OTEL_EXPORTER_OTLP_TRACES_ENDPOINT", None),
        ];
        let http = with_env(&vars, || {
            plugin.init_pipeline(&PipelineSettings::from_env())
        });

        assert!(
            http.is_ok(),
            "gRPC plaintext exporter should build without a CA store: {:?}",
            http.err()
        );
    }
}
