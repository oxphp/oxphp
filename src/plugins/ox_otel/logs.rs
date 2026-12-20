//! PHP's log records, exported over OTLP.
//!
//! The server raises each record PHP logs on the PHP thread that wrote it;
//! [`OtelLogHandler`] turns it into an OTLP log record there and hands it to
//! the SDK's batch log processor, which exports on a thread of its own. A
//! record is admitted against the processor's queue size first, as a span is,
//! so that one that does not fit is counted.

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, OnceLock, PoisonError};
use std::time::SystemTime;

use opentelemetry::logs::{AnyValue, LogRecord as _, Logger as _, LoggerProvider as _, Severity};
use opentelemetry::trace::{SpanId, TraceFlags, TraceId};
use opentelemetry::StringValue;
use opentelemetry_sdk::error::{OTelSdkError, OTelSdkResult};
use opentelemetry_sdk::logs::{
    BatchConfigBuilder, BatchLogProcessor, LogExporter, SdkLogger, SdkLoggerProvider,
};
use opentelemetry_sdk::Resource;
use opentelemetry_semantic_conventions::attribute::{
    CODE_FILE_PATH, CODE_LINE_NUMBER, CODE_STACKTRACE, EXCEPTION_STACKTRACE, EXCEPTION_TYPE,
};

use super::export::{Dequeued, ExportQueue, ExportStats, Queued};
use super::spans::{env_limit, shorten};
use super::split::Split;
use super::{strip_nul, truncate_attr};
use crate::plugin::{
    php_error_type_name, PhpLogEntry, PhpLogSource, PhpLogTrace, PluginPhpThreadHandler,
};

/// The most bytes of a record's body, and of its stack trace, exported. A
/// longer one is cut at a character boundary and marked.
const MAX_BYTES: usize = 8192;

/// The limits an exported log record's attributes are held to.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub(super) struct LogLimits {
    /// Characters per string attribute value; `None` is no limit.
    pub(super) attribute_value_length: Option<usize>,
    /// Attributes per record; `None` is no limit.
    pub(super) attribute_count: Option<usize>,
}

impl LogLimits {
    pub(super) fn from_env() -> Self {
        Self::resolve(super::settings::env_var)
    }

    /// Each `OTEL_LOGRECORD_ATTRIBUTE_*_LIMIT`, else its general
    /// `OTEL_ATTRIBUTE_*_LIMIT`, read as the span limits are.
    fn resolve(env: impl Fn(&str) -> Option<String>) -> Self {
        let limit = |own: &str, general: &str| {
            env_limit(&env, own)
                .or_else(|| env_limit(&env, general))
                .map(|n| n as usize)
        };
        Self {
            attribute_value_length: limit(
                "OTEL_LOGRECORD_ATTRIBUTE_VALUE_LENGTH_LIMIT",
                "OTEL_ATTRIBUTE_VALUE_LENGTH_LIMIT",
            ),
            attribute_count: limit(
                "OTEL_LOGRECORD_ATTRIBUTE_COUNT_LIMIT",
                "OTEL_ATTRIBUTE_COUNT_LIMIT",
            ),
        }
    }
}

/// The logger and the batch processor every exported PHP record passes
/// through, with the resource already set.
#[derive(Debug)]
pub(super) struct LogPipeline {
    provider: SdkLoggerProvider,
    logger: SdkLogger,
    queue: Arc<ExportQueue>,
    limits: LogLimits,
    shut_down: AtomicBool,
    /// A record came after the shutdown, and that was logged.
    late: AtomicBool,
}

impl LogPipeline {
    /// A pipeline over a batch processor exporting through `exporter`, whose
    /// queue holds `queue_size` records and whose exports carry up to
    /// `batch_size`, cut to `queue_size`, and fewer where they would be too
    /// large for a collector to take. The processor's other settings come
    /// from the `OTEL_BLRP_*` variables, as the SDK reads them. A record that
    /// finds the queue full is counted in `stats`.
    pub(super) fn new(
        exporter: impl LogExporter + 'static,
        queue_size: usize,
        batch_size: usize,
        resource: Resource,
        stats: Arc<ExportStats>,
        limits: LogLimits,
    ) -> Self {
        let queue = Arc::new(ExportQueue::new(queue_size, stats, Queued::LogRecords));
        let config = BatchConfigBuilder::default()
            .with_max_queue_size(queue_size)
            .with_max_export_batch_size(batch_size)
            .build();
        let exporter = Dequeued::new(Split::new(exporter), Arc::clone(&queue));
        let processor = BatchLogProcessor::builder(exporter)
            .with_batch_config(config)
            .build();
        let provider = SdkLoggerProvider::builder()
            .with_resource(resource)
            .with_log_processor(processor)
            .build();
        let logger = provider.logger("oxphp");
        Self {
            provider,
            logger,
            queue,
            limits,
            shut_down: AtomicBool::new(false),
            late: AtomicBool::new(false),
        }
    }

    /// Hand `entry` to the processor as a log record. Never waits: a record
    /// that finds the queue full is dropped and counted, and a call that
    /// starts once [`Self::shutdown`] has returned hands it nothing and says
    /// so in the server's log, the first time.
    pub(super) fn emit(&self, entry: &PhpLogEntry<'_>) {
        if self.shut_down.load(Ordering::Relaxed) {
            // The PHP threads stop after /metrics has stopped answering, so a
            // counter of these would go unread.
            if !self.late.swap(true, Ordering::Relaxed) {
                tracing::warn!(
                    plugin = "otel",
                    "PHP logged a record after the OTel log export stopped, as the \
                     server stops: it is not exported, nor is any after it; \
                     this is logged once"
                );
            }
            return;
        }
        if !self.queue.admit() {
            return;
        }
        let mut record = self.logger.create_log_record();
        record.set_timestamp(entry.time);
        let (number, text) = entry.source.severity();
        record.set_severity_number(severity(number));
        if let Some(text) = text {
            record.set_severity_text(text);
        }
        record.set_body(AnyValue::String(capped(entry.message)));
        if let Some(trace) = entry.trace {
            let flags = if trace.sampled {
                TraceFlags::SAMPLED
            } else {
                TraceFlags::default()
            };
            record.set_trace_context(
                TraceId::from_bytes(trace.trace_id),
                SpanId::from_bytes(trace.span_id),
                Some(flags),
            );
        }
        let file = entry.file.map(|file| {
            let file = strip_nul(file).into_owned();
            (CODE_FILE_PATH, self.limited(file.into()))
        });
        let line = entry
            .line
            .map(|line| (CODE_LINE_NUMBER, AnyValue::Int(i64::from(line))));
        let error_type = match entry.source {
            PhpLogSource::EngineError { error_type } => Some((
                "php.error.type",
                AnyValue::from(php_error_type_name(error_type)),
            )),
            _ => None,
        };
        let class = entry.exception_type.map(|class| {
            let class = strip_nul(class).into_owned();
            (EXCEPTION_TYPE, self.limited(class.into()))
        });
        let stacktrace = entry.stacktrace.map(|stacktrace| {
            // An uncaught exception's own trace, or the backtrace PHP keeps of
            // a fatal error.
            let key = match entry.source {
                PhpLogSource::UncaughtException => EXCEPTION_STACKTRACE,
                _ => CODE_STACKTRACE,
            };
            (key, self.limited(capped(stacktrace)))
        });
        let room = self.limits.attribute_count.unwrap_or(usize::MAX);
        for (key, value) in [file, line, error_type, class, stacktrace]
            .into_iter()
            .flatten()
            .take(room)
        {
            record.add_attribute(key, value);
        }
        self.logger.emit(record);
    }

    /// `value` cut to the attribute value length limit.
    fn limited(&self, mut value: StringValue) -> AnyValue {
        if let Some(max) = self.limits.attribute_value_length {
            shorten(&mut value, max);
        }
        AnyValue::String(value)
    }

    /// Export what the processor holds and stop it. Only the first call does
    /// anything; later ones answer [`OTelSdkError::AlreadyShutdown`].
    pub(super) fn shutdown(&self) -> OTelSdkResult {
        if self.shut_down.swap(true, Ordering::SeqCst) {
            return Err(OTelSdkError::AlreadyShutdown);
        }
        self.provider.shutdown()
    }
}

/// The severity numbers [`PhpLogSource::severity`] gives.
fn severity(number: u8) -> Severity {
    debug_assert!(matches!(number, 9 | 10 | 13 | 17), "severity {number}");
    match number {
        17 => Severity::Error,
        13 => Severity::Warn,
        9 => Severity::Info,
        _ => Severity::Info2,
    }
}

/// `text` without NUL bytes, at most [`MAX_BYTES`] of it.
fn capped(text: &str) -> StringValue {
    let text = super::strip_nul(text);
    super::truncate_attr(&text, MAX_BYTES).into_owned().into()
}

/// Where the records PHP logs go: the pipeline, once the server is ready and
/// has built it, and until then a buffer of the pipeline's queue size. Worker
/// threads start, and a worker boots, before that.
pub(super) struct LogSink {
    pipeline: OnceLock<LogPipeline>,
    /// `None` once [`Self::start`] has run.
    early: Mutex<Option<Vec<EarlyRecord>>>,
    capacity: usize,
    stats: Arc<ExportStats>,
}

impl LogSink {
    /// Holds up to `capacity` records until the start; one past it is
    /// counted in `stats` as a record the queue dropped.
    pub(super) fn new(capacity: usize, stats: Arc<ExportStats>) -> Self {
        Self {
            pipeline: OnceLock::new(),
            early: Mutex::new(Some(Vec::new())),
            capacity,
            stats,
        }
    }

    /// Hand `entry` to the pipeline, or hold it until there is one. Never
    /// waits on the exporter.
    pub(super) fn emit(&self, entry: &PhpLogEntry<'_>) {
        if let Some(pipeline) = self.pipeline.get() {
            return pipeline.emit(entry);
        }
        let mut early = self.early.lock().unwrap_or_else(PoisonError::into_inner);
        // `start` sets the pipeline before it takes the lock: a record that
        // finds none under the lock is in the buffer `start` empties.
        if let Some(pipeline) = self.pipeline.get() {
            drop(early);
            return pipeline.emit(entry);
        }
        match early.as_mut() {
            Some(held) if held.len() < self.capacity => held.push(EarlyRecord::new(entry)),
            Some(_) => self.stats.queue_full(Queued::LogRecords),
            None => {}
        }
    }

    /// Export through `pipeline` from now on, the records held so far first.
    /// `None`: the export could not start, and the records held are let go.
    /// False when the sink had started already, and `pipeline` is dropped.
    pub(super) fn start(&self, pipeline: Option<LogPipeline>) -> bool {
        let started = match pipeline {
            Some(pipeline) => self.pipeline.set(pipeline).is_ok(),
            None => true,
        };
        let held = self
            .early
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .take();
        if let (Some(pipeline), Some(held)) = (self.pipeline.get(), held) {
            for record in &held {
                pipeline.emit(&record.entry());
            }
        }
        started
    }

    pub(super) fn pipeline(&self) -> Option<&LogPipeline> {
        self.pipeline.get()
    }
}

/// A record logged before the pipeline was built.
struct EarlyRecord {
    source: PhpLogSource,
    message: String,
    file: Option<String>,
    line: Option<u32>,
    exception_type: Option<String>,
    stacktrace: Option<String>,
    time: SystemTime,
    trace: Option<PhpLogTrace>,
}

impl EarlyRecord {
    fn new(entry: &PhpLogEntry<'_>) -> Self {
        // Cut as the pipeline cuts them, so that the buffer holds no more
        // than the queue it stands in for.
        let cut = |text: &str| truncate_attr(text, MAX_BYTES).into_owned();
        Self {
            source: entry.source,
            message: cut(entry.message),
            file: entry.file.map(str::to_owned),
            line: entry.line,
            exception_type: entry.exception_type.map(str::to_owned),
            stacktrace: entry.stacktrace.map(cut),
            time: entry.time,
            trace: entry.trace,
        }
    }

    fn entry(&self) -> PhpLogEntry<'_> {
        PhpLogEntry {
            source: self.source,
            message: &self.message,
            file: self.file.as_deref(),
            line: self.line,
            exception_type: self.exception_type.as_deref(),
            stacktrace: self.stacktrace.as_deref(),
            time: self.time,
            trace: self.trace,
        }
    }
}

/// Exports each record PHP logs.
pub(super) struct OtelLogHandler {
    pub(super) logs: Arc<LogSink>,
}

impl PluginPhpThreadHandler for OtelLogHandler {
    fn php_logged(&self, entry: &PhpLogEntry<'_>) {
        self.logs.emit(entry);
    }

    fn takes_php_logs(&self) -> bool {
        true
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Mutex;
    use std::time::{Duration, Instant, UNIX_EPOCH};

    use opentelemetry::logs::{AnyValue, Severity};
    use opentelemetry::trace::{SpanId, TraceFlags, TraceId};
    use opentelemetry_sdk::logs::{LogBatch, SdkLogRecord};

    use crate::config::test_env::with_env;
    use crate::plugin::{PhpLogEntry, PhpLogSource, PhpLogTrace};

    /// Keeps a copy of every record it is handed.
    #[derive(Debug, Clone, Default)]
    struct Kept(Arc<Mutex<Vec<SdkLogRecord>>>);

    impl LogExporter for Kept {
        async fn export(&self, batch: LogBatch<'_>) -> OTelSdkResult {
            let mut kept = self.0.lock().unwrap();
            kept.extend(batch.iter().map(|(record, _)| record.clone()));
            Ok(())
        }
    }

    fn entry(source: PhpLogSource, message: &str) -> PhpLogEntry<'_> {
        PhpLogEntry {
            source,
            message,
            file: None,
            line: None,
            exception_type: None,
            stacktrace: None,
            time: UNIX_EPOCH + Duration::from_secs(5),
            trace: None,
        }
    }

    /// The one record `entry` is exported as.
    fn exported(entry: &PhpLogEntry<'_>, limits: LogLimits) -> SdkLogRecord {
        let kept = Kept::default();
        let pipeline = LogPipeline::new(
            kept.clone(),
            2048,
            512,
            Resource::builder_empty().build(),
            Arc::default(),
            limits,
        );
        pipeline.emit(entry);
        pipeline.shutdown().expect("shutdown");
        let mut records = kept.0.lock().unwrap();
        assert_eq!(records.len(), 1, "{records:?}");
        records.pop().unwrap()
    }

    fn attribute<'r>(record: &'r SdkLogRecord, key: &str) -> Option<&'r AnyValue> {
        record
            .attributes_iter()
            .find(|(k, _)| k.as_str() == key)
            .map(|(_, value)| value)
    }

    fn string(value: &str) -> AnyValue {
        AnyValue::String(value.to_string().into())
    }

    /// The records of each export, and the bytes of text they carry.
    #[derive(Debug, Clone, Default)]
    struct Exports(Arc<Mutex<Vec<(usize, usize)>>>);

    impl LogExporter for Exports {
        async fn export(&self, batch: LogBatch<'_>) -> OTelSdkResult {
            let text = |value: &AnyValue| match value {
                AnyValue::String(text) => text.as_str().len(),
                _ => 0,
            };
            let bytes = batch
                .iter()
                .map(|(record, _)| {
                    record.body().map_or(0, text)
                        + record
                            .attributes_iter()
                            .map(|(_, value)| text(value))
                            .sum::<usize>()
                })
                .sum();
            let records = batch.iter().count();
            self.0.lock().unwrap().push((records, bytes));
            Ok(())
        }
    }

    /// Exceptions a worker's handler lets out, each with its stack trace both
    /// in the body and in an attribute at the cap: a batch of them is over the
    /// 10^6 bytes a request New Relic takes, and a gRPC collector's 4 MiB.
    #[test]
    fn a_burst_of_long_records_goes_out_in_exports_a_collector_takes() {
        let exports = Exports::default();
        let pipeline = LogPipeline::new(
            exports.clone(),
            2048,
            512,
            Resource::builder_empty().build(),
            Arc::default(),
            LogLimits::default(),
        );
        let long = "x".repeat(MAX_BYTES);
        for _ in 0..600 {
            pipeline.emit(&PhpLogEntry {
                exception_type: Some("Boom"),
                stacktrace: Some(&long),
                ..entry(PhpLogSource::UncaughtException, &long)
            });
        }
        pipeline.shutdown().expect("shutdown");

        let exports = exports.0.lock().unwrap();
        assert_eq!(
            exports.iter().map(|&(records, _)| records).sum::<usize>(),
            600
        );
        for &(records, bytes) in exports.iter() {
            assert!(
                bytes < 1_000_000,
                "one export of {records} records carries {bytes} bytes of text"
            );
        }
    }

    #[test]
    fn a_record_carries_the_entry_and_its_trace() {
        let record = exported(
            &PhpLogEntry {
                file: Some("/app/a.php"),
                line: Some(7),
                trace: Some(PhpLogTrace {
                    trace_id: [1; 16],
                    span_id: [2; 8],
                    sampled: true,
                }),
                ..entry(PhpLogSource::EngineError { error_type: 2 }, "Undefined $x")
            },
            LogLimits::default(),
        );
        assert_eq!(record.severity_number(), Some(Severity::Warn));
        assert_eq!(record.severity_text(), Some("Warning"));
        assert_eq!(record.body(), Some(&string("Undefined $x")));
        assert_eq!(
            record.timestamp(),
            Some(UNIX_EPOCH + Duration::from_secs(5))
        );
        assert_eq!(
            attribute(&record, "code.file.path"),
            Some(&string("/app/a.php"))
        );
        assert_eq!(
            attribute(&record, "code.line.number"),
            Some(&AnyValue::Int(7))
        );
        assert_eq!(
            attribute(&record, "php.error.type"),
            Some(&string("E_WARNING"))
        );
        let trace = record.trace_context().expect("trace context");
        assert_eq!(trace.trace_id, TraceId::from_bytes([1; 16]));
        assert_eq!(trace.span_id, SpanId::from_bytes([2; 8]));
        assert_eq!(trace.trace_flags, Some(TraceFlags::SAMPLED));
    }

    #[test]
    fn an_unsampled_trace_is_kept_without_the_flag() {
        let record = exported(
            &PhpLogEntry {
                trace: Some(PhpLogTrace {
                    trace_id: [1; 16],
                    span_id: [2; 8],
                    sampled: false,
                }),
                ..entry(PhpLogSource::ErrorLog, "m")
            },
            LogLimits::default(),
        );
        let trace = record.trace_context().expect("trace context");
        assert_eq!(trace.trace_flags, Some(TraceFlags::default()));
    }

    #[test]
    fn an_error_log_record_has_no_text_and_no_code_attributes() {
        let record = exported(
            &entry(PhpLogSource::ErrorLog, "hello"),
            LogLimits::default(),
        );
        assert_eq!(record.severity_number(), Some(Severity::Info2));
        assert_eq!(record.severity_text(), None);
        assert_eq!(record.body(), Some(&string("hello")));
        assert_eq!(record.attributes_iter().count(), 0);
        assert!(record.trace_context().is_none(), "no request, no trace");
    }

    #[test]
    fn an_uncaught_exception_names_its_class_and_its_trace() {
        let record = exported(
            &PhpLogEntry {
                file: Some("/app/w.php"),
                line: Some(3),
                exception_type: Some("RuntimeException"),
                stacktrace: Some("#0 {main}"),
                ..entry(PhpLogSource::UncaughtException, "boom")
            },
            LogLimits::default(),
        );
        assert_eq!(record.severity_number(), Some(Severity::Error));
        assert_eq!(record.severity_text(), Some("Fatal error"));
        assert_eq!(
            attribute(&record, "exception.type"),
            Some(&string("RuntimeException"))
        );
        assert_eq!(
            attribute(&record, "exception.stacktrace"),
            Some(&string("#0 {main}"))
        );
        assert_eq!(attribute(&record, "php.error.type"), None);
        assert_eq!(attribute(&record, "code.stacktrace"), None);
    }

    #[test]
    fn a_fatal_errors_backtrace_is_the_code_stacktrace() {
        let record = exported(
            &PhpLogEntry {
                exception_type: Some("LogicException"),
                stacktrace: Some("#0 /app/a.php(2): f()"),
                ..entry(
                    PhpLogSource::EngineError { error_type: 1 },
                    "Uncaught LogicException",
                )
            },
            LogLimits::default(),
        );
        assert_eq!(record.severity_number(), Some(Severity::Error));
        assert_eq!(
            attribute(&record, "php.error.type"),
            Some(&string("E_ERROR"))
        );
        assert_eq!(
            attribute(&record, "exception.type"),
            Some(&string("LogicException"))
        );
        assert_eq!(
            attribute(&record, "code.stacktrace"),
            Some(&string("#0 /app/a.php(2): f()"))
        );
        assert_eq!(attribute(&record, "exception.stacktrace"), None);
    }

    #[test]
    fn body_is_capped_at_a_char_boundary() {
        // As PHP's bytes reach the record: invalid UTF-8 replaced.
        let huge = format!(
            "{}{}",
            "é".repeat(500_000),
            String::from_utf8_lossy(&[0xFF])
        );
        let record = exported(
            &PhpLogEntry {
                stacktrace: Some(&huge),
                ..entry(PhpLogSource::EngineError { error_type: 1 }, &huge)
            },
            LogLimits::default(),
        );
        for value in [record.body(), attribute(&record, "code.stacktrace")] {
            let Some(AnyValue::String(value)) = value else {
                panic!("not a string: {value:?}");
            };
            let value = value.as_str();
            assert!(value.len() <= 8192, "{} bytes", value.len());
            assert!(
                value.ends_with("…(truncated)"),
                "{}",
                &value[value.len() - 20..]
            );
        }
    }

    #[test]
    fn a_nul_in_the_message_is_dropped() {
        let record = exported(&entry(PhpLogSource::ErrorLog, "a\0b"), LogLimits::default());
        assert_eq!(record.body(), Some(&string("ab")));
    }

    /// PHP strings can hold a NUL, and an anonymous class's name always does.
    #[test]
    fn a_nul_in_the_exception_type_and_the_file_is_dropped() {
        let record = exported(
            &PhpLogEntry {
                file: Some("/app/a\0.php"),
                exception_type: Some("class@anonymous\0/app/a.php:3$0"),
                ..entry(PhpLogSource::UncaughtException, "boom")
            },
            LogLimits::default(),
        );
        assert_eq!(
            attribute(&record, "exception.type"),
            Some(&string("class@anonymous/app/a.php:3$0"))
        );
        assert_eq!(
            attribute(&record, "code.file.path"),
            Some(&string("/app/a.php"))
        );
    }

    #[test]
    fn attributes_follow_the_logrecord_count_limit() {
        let limits = |vars: &[(&str, &str)]| {
            LogLimits::resolve(|name| {
                vars.iter()
                    .find(|(n, _)| *n == name)
                    .map(|(_, v)| v.to_string())
            })
        };
        assert_eq!(limits(&[]).attribute_count, None);
        assert_eq!(
            limits(&[("OTEL_ATTRIBUTE_COUNT_LIMIT", "3")]).attribute_count,
            Some(3)
        );
        assert_eq!(
            limits(&[
                ("OTEL_ATTRIBUTE_COUNT_LIMIT", "3"),
                ("OTEL_LOGRECORD_ATTRIBUTE_COUNT_LIMIT", "2"),
            ])
            .attribute_count,
            Some(2)
        );
        assert_eq!(
            limits(&[("OTEL_SPAN_ATTRIBUTE_COUNT_LIMIT", "2")]).attribute_count,
            None,
            "the span limit is not the log record limit"
        );

        // The first attributes added are kept, as the SDK keeps a span's.
        let record = exported(
            &PhpLogEntry {
                file: Some("/app/a.php"),
                line: Some(7),
                ..entry(PhpLogSource::EngineError { error_type: 2 }, "m")
            },
            LogLimits {
                attribute_count: Some(2),
                ..LogLimits::default()
            },
        );
        assert_eq!(record.attributes_iter().count(), 2);
        assert!(attribute(&record, "code.file.path").is_some());
        assert!(attribute(&record, "code.line.number").is_some());
        assert_eq!(attribute(&record, "php.error.type"), None);
    }

    #[test]
    fn attribute_values_follow_the_logrecord_length_limit() {
        let limits = |vars: &[(&str, &str)]| {
            LogLimits::resolve(|name| {
                vars.iter()
                    .find(|(n, _)| *n == name)
                    .map(|(_, v)| v.to_string())
            })
        };
        assert_eq!(limits(&[]).attribute_value_length, None);
        assert_eq!(
            limits(&[("OTEL_ATTRIBUTE_VALUE_LENGTH_LIMIT", "6")]).attribute_value_length,
            Some(6)
        );
        assert_eq!(
            limits(&[
                ("OTEL_ATTRIBUTE_VALUE_LENGTH_LIMIT", "6"),
                ("OTEL_LOGRECORD_ATTRIBUTE_VALUE_LENGTH_LIMIT", "4"),
            ])
            .attribute_value_length,
            Some(4)
        );
        assert_eq!(
            limits(&[("OTEL_SPAN_ATTRIBUTE_VALUE_LENGTH_LIMIT", "4")]).attribute_value_length,
            None,
            "the span limit is not the log record limit"
        );

        let record = exported(
            &PhpLogEntry {
                file: Some("/app/a.php"),
                ..entry(
                    PhpLogSource::EngineError { error_type: 2 },
                    "the body is not cut",
                )
            },
            LogLimits {
                attribute_value_length: Some(4),
                ..LogLimits::default()
            },
        );
        assert_eq!(attribute(&record, "code.file.path"), Some(&string("/app")));
        assert_eq!(record.body(), Some(&string("the body is not cut")));
    }

    /// An exporter that says when each export starts and holds it until the
    /// test lets it go.
    #[derive(Debug)]
    struct Held {
        started: Mutex<std::sync::mpsc::Sender<usize>>,
        release: Mutex<std::sync::mpsc::Receiver<()>>,
    }

    impl LogExporter for Held {
        async fn export(&self, batch: LogBatch<'_>) -> OTelSdkResult {
            let _ = self.started.lock().unwrap().send(batch.iter().count());
            // Returns at once once the test has dropped its sender.
            let _ = self.release.lock().unwrap().recv();
            Ok(())
        }
    }

    /// The processor holds a record in export and two in its queue; the
    /// seven emitted after them do not fit and are counted.
    #[test]
    fn a_full_queue_drops_and_counts() {
        let (started_tx, started) = std::sync::mpsc::channel();
        let (release, release_rx) = std::sync::mpsc::channel::<()>();
        let stats = Arc::new(ExportStats::default());
        let exporter = Held {
            started: Mutex::new(started_tx),
            release: Mutex::new(release_rx),
        };
        // One record a batch, and no export on the schedule within the test.
        let vars = [("OTEL_BLRP_SCHEDULE_DELAY", Some("3600000"))];
        let pipeline = with_env(&vars, || {
            LogPipeline::new(
                exporter,
                2,
                1,
                Resource::builder_empty().build(),
                stats.clone(),
                LogLimits::default(),
            )
        });

        pipeline.emit(&entry(PhpLogSource::ErrorLog, "in export"));
        assert_eq!(
            started.recv_timeout(Duration::from_secs(5)),
            Ok(1),
            "the first record did not reach the exporter"
        );
        for _ in 0..9 {
            pipeline.emit(&entry(PhpLogSource::ErrorLog, "after"));
        }
        let mut out = String::new();
        stats.collect(&mut out);
        assert!(
            out.lines()
                .any(|l| l == "oxphp_otel_log_queue_dropped_records_total 7"),
            "{out}"
        );
        assert!(
            out.lines()
                .any(|l| l == "oxphp_otel_export_queue_dropped_spans_total 0"),
            "{out}"
        );

        drop(release);
        pipeline.shutdown().expect("shutdown");
    }

    #[test]
    fn emit_never_waits_for_the_exporter() {
        let (started_tx, started) = std::sync::mpsc::channel();
        let (release, release_rx) = std::sync::mpsc::channel::<()>();
        let pipeline = LogPipeline::new(
            Held {
                started: Mutex::new(started_tx),
                release: Mutex::new(release_rx),
            },
            2048,
            1,
            Resource::builder_empty().build(),
            Arc::default(),
            LogLimits::default(),
        );
        pipeline.emit(&entry(PhpLogSource::ErrorLog, "in export"));
        started
            .recv_timeout(Duration::from_secs(5))
            .expect("the first record did not reach the exporter");

        let began = Instant::now();
        for _ in 0..1000 {
            pipeline.emit(&entry(PhpLogSource::ErrorLog, "while held"));
        }
        assert!(
            began.elapsed() < Duration::from_millis(500),
            "{:?}",
            began.elapsed()
        );

        drop(release);
        pipeline.shutdown().expect("shutdown");
    }

    fn kept_pipeline(kept: &Kept, stats: Arc<ExportStats>) -> LogPipeline {
        LogPipeline::new(
            kept.clone(),
            2048,
            512,
            Resource::builder_empty().build(),
            stats,
            LogLimits::default(),
        )
    }

    fn bodies(kept: &Kept) -> Vec<String> {
        kept.0
            .lock()
            .unwrap()
            .iter()
            .map(|record| match record.body() {
                Some(AnyValue::String(body)) => body.to_string(),
                other => format!("{other:?}"),
            })
            .collect()
    }

    fn dropped(stats: &ExportStats) -> String {
        let mut out = String::new();
        stats.collect(&mut out);
        out.lines()
            .find(|l| l.starts_with("oxphp_otel_log_queue_dropped_records_total "))
            .unwrap_or_default()
            .to_string()
    }

    /// A worker boots before the server builds the pipeline.
    #[test]
    fn records_logged_before_the_export_starts_are_exported_when_it_does() {
        let stats = Arc::new(ExportStats::default());
        let sink = LogSink::new(2, stats.clone());
        sink.emit(&entry(PhpLogSource::ErrorLog, "before"));
        let kept = Kept::default();
        sink.start(Some(kept_pipeline(&kept, stats)));
        sink.emit(&entry(PhpLogSource::ErrorLog, "after"));
        sink.pipeline()
            .expect("started")
            .shutdown()
            .expect("shutdown");

        assert_eq!(bodies(&kept), ["before", "after"]);
        let records = kept.0.lock().unwrap();
        assert_eq!(
            records[0].timestamp(),
            Some(UNIX_EPOCH + Duration::from_secs(5)),
            "the time PHP logged it, not the start's"
        );
    }

    #[test]
    fn records_before_the_start_past_the_queue_size_are_counted() {
        let stats = Arc::new(ExportStats::default());
        let sink = LogSink::new(2, stats.clone());
        for message in ["a", "b", "c", "d", "e"] {
            sink.emit(&entry(PhpLogSource::ErrorLog, message));
        }
        let kept = Kept::default();
        sink.start(Some(kept_pipeline(&kept, stats.clone())));
        sink.pipeline()
            .expect("started")
            .shutdown()
            .expect("shutdown");

        assert_eq!(bodies(&kept), ["a", "b"]);
        assert_eq!(
            dropped(&stats),
            "oxphp_otel_log_queue_dropped_records_total 3"
        );
    }

    #[test]
    fn records_are_not_held_once_the_export_could_not_start() {
        let stats = Arc::new(ExportStats::default());
        let sink = LogSink::new(2, stats.clone());
        sink.emit(&entry(PhpLogSource::ErrorLog, "before"));
        sink.start(None);
        for _ in 0..5 {
            sink.emit(&entry(PhpLogSource::ErrorLog, "after"));
        }
        assert!(sink.pipeline().is_none());
        assert_eq!(
            dropped(&stats),
            "oxphp_otel_log_queue_dropped_records_total 0",
            "nothing waits for a queue that will never be"
        );
    }

    #[test]
    fn nothing_is_emitted_after_shutdown() {
        let kept = Kept::default();
        let pipeline = LogPipeline::new(
            kept.clone(),
            2048,
            512,
            Resource::builder_empty().build(),
            Arc::default(),
            LogLimits::default(),
        );
        pipeline.shutdown().expect("shutdown");
        pipeline.emit(&entry(PhpLogSource::ErrorLog, "late"));
        assert!(pipeline.shutdown().is_err(), "a second shutdown");
        assert!(kept.0.lock().unwrap().is_empty());
    }

    /// What a worker logs once its loop returns at the server's stop comes
    /// after the export has stopped: the server's log says so, once.
    #[test]
    fn a_record_after_shutdown_is_logged_as_not_exported_once() {
        let pipeline = LogPipeline::new(
            Kept::default(),
            2048,
            512,
            Resource::builder_empty().build(),
            Arc::default(),
            LogLimits::default(),
        );
        pipeline.shutdown().expect("shutdown");
        let logged = Arc::new(Mutex::new(Vec::new()));
        let writer = logged.clone();
        let subscriber = tracing_subscriber::fmt()
            .with_writer(move || Logged(writer.clone()))
            .with_ansi(false)
            .finish();
        tracing::subscriber::with_default(subscriber, || {
            pipeline.emit(&entry(PhpLogSource::ErrorLog, "late"));
            pipeline.emit(&entry(PhpLogSource::ErrorLog, "later"));
        });

        let out = String::from_utf8(logged.lock().unwrap().clone()).unwrap();
        assert_eq!(out.matches("WARN").count(), 1, "{out}");
        assert!(out.contains("not exported"), "{out}");
    }

    struct Logged(Arc<Mutex<Vec<u8>>>);

    impl std::io::Write for Logged {
        fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
            self.0.lock().unwrap().extend_from_slice(buf);
            Ok(buf.len())
        }

        fn flush(&mut self) -> std::io::Result<()> {
            Ok(())
        }
    }
}
