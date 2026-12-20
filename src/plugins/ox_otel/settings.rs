//! Where spans, metrics and logs are exported to, over which transport, how long an
//! export may take and which headers it carries: the `OTEL_EXPORTER_OTLP_*`
//! variables OxPHP reads itself, resolved as the OTLP exporter specification
//! says; the sizes of the batch processor's queue and batches; and whether,
//! how often and how the request duration metric is exported. The exporter
//! reads the compression variables on its own.
//!
//! A gRPC endpoint without a scheme gets `https://`, or `http://` when
//! `OTEL_EXPORTER_OTLP_INSECURE` says `true`: OxPHP builds the channel, so the
//! exporter's own rule for it does not apply.
//!
//! For each setting the variable of the signal is read first, such as
//! `OTEL_EXPORTER_OTLP_TRACES_ENDPOINT`, then the general one. A value that is
//! empty or only spaces counts as unset, and an invalid one is logged at warn
//! level and skipped like an unset one, except that an invalid insecure flag is
//! read as `false`.

use std::time::Duration;

use opentelemetry_sdk::logs::{
    OTEL_BLRP_MAX_EXPORT_BATCH_SIZE, OTEL_BLRP_MAX_EXPORT_BATCH_SIZE_DEFAULT,
    OTEL_BLRP_MAX_QUEUE_SIZE, OTEL_BLRP_MAX_QUEUE_SIZE_DEFAULT,
};
use opentelemetry_sdk::metrics::Temporality;
use opentelemetry_sdk::trace::{
    OTEL_BSP_MAX_EXPORT_BATCH_SIZE, OTEL_BSP_MAX_EXPORT_BATCH_SIZE_DEFAULT,
    OTEL_BSP_MAX_QUEUE_SIZE, OTEL_BSP_MAX_QUEUE_SIZE_DEFAULT,
};

/// What an exporter sends, which picks its own variables and its path under
/// an OTLP/HTTP base URL.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum Signal {
    Traces,
    Metrics,
    Logs,
}

impl Signal {
    /// The signal's own variable for `setting`, such as
    /// `OTEL_EXPORTER_OTLP_TRACES_ENDPOINT` for `ENDPOINT`.
    fn variable(self, setting: &str) -> String {
        let signal = match self {
            Signal::Traces => "TRACES",
            Signal::Metrics => "METRICS",
            Signal::Logs => "LOGS",
        };
        format!("OTEL_EXPORTER_OTLP_{signal}_{setting}")
    }

    /// Where the signal goes under an OTLP/HTTP base URL.
    fn path(self) -> &'static str {
        match self {
            Signal::Traces => "v1/traces",
            Signal::Metrics => "v1/metrics",
            Signal::Logs => "v1/logs",
        }
    }

    /// The signal's own variable for `setting`, then the general one.
    fn variables(self, setting: &str) -> [String; 2] {
        [
            self.variable(setting),
            format!("OTEL_EXPORTER_OTLP_{setting}"),
        ]
    }
}

/// The transport spans or metrics are exported over.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum Transport {
    Grpc,
    Http,
}

impl Transport {
    /// The protocol name the variables use for it.
    pub(super) fn name(self) -> &'static str {
        match self {
            Transport::Grpc => "grpc",
            Transport::Http => "http/protobuf",
        }
    }
}

/// The export timeout when no variable sets one.
const DEFAULT_TIMEOUT: Duration = Duration::from_millis(10_000);

/// The timeout `0` stands for. The specification reads `0` as no limit and
/// allows the largest 32-bit millisecond count in its place.
pub(super) const NO_LIMIT: Duration = Duration::from_millis(i32::MAX as u64);

#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) struct ExportSettings {
    pub(super) transport: Transport,
    /// The URL the signal is sent to: the gRPC endpoint, or the full OTLP/HTTP
    /// URL.
    pub(super) url: String,
    pub(super) timeout: Duration,
    /// The headers sent with every export, names and values as the exporter
    /// reads them from the variable. The exporter reads the header variables
    /// again and puts what it finds over these, which is the same headers,
    /// except where it takes a variable of the signal that is set but blank as
    /// no headers at all.
    pub(super) headers: Vec<(String, String)>,
}

/// The value of the environment variable `name`; `None` when it is unset, or
/// is not valid Unicode, which is logged.
pub(super) fn env_var(name: &str) -> Option<String> {
    match std::env::var(name) {
        Ok(value) => Some(value),
        Err(std::env::VarError::NotPresent) => None,
        Err(std::env::VarError::NotUnicode(_)) => {
            tracing::warn!(
                plugin = "otel",
                env = name,
                "OTel variable is not valid Unicode; ignored"
            );
            None
        }
    }
}

/// The value of `name`, trimmed; `None` when it is unset or blank.
fn trimmed(env: &impl Fn(&str) -> Option<String>, name: &str) -> Option<String> {
    env(name)
        .map(|v| v.trim().to_string())
        .filter(|v| !v.is_empty())
}

impl ExportSettings {
    pub(super) fn from_env(signal: Signal) -> Self {
        Self::resolve(signal, env_var)
    }

    fn resolve(signal: Signal, env: impl Fn(&str) -> Option<String>) -> Self {
        let value = |name: &str| trimmed(&env, name);
        let transport = transport(&value, signal);
        let [own, general] = signal.variables("HEADERS");
        Self {
            transport,
            url: url(&value, signal, transport),
            timeout: timeout(&value, signal),
            headers: value(&own)
                .or_else(|| value(&general))
                .map_or_else(Vec::new, |raw| parse_headers(&raw)),
        }
    }
}

fn transport(value: &impl Fn(&str) -> Option<String>, signal: Signal) -> Transport {
    for name in signal.variables("PROTOCOL") {
        let name = name.as_str();
        let Some(v) = value(name) else { continue };
        if v.eq_ignore_ascii_case("grpc") {
            return Transport::Grpc;
        }
        if v.eq_ignore_ascii_case("http/protobuf") {
            return Transport::Http;
        }
        if v.eq_ignore_ascii_case("http/json") {
            // Sent as http/protobuf: a collector serves both on the same port
            // and path, and gRPC sent there would never be answered.
            tracing::warn!(
                plugin = "otel",
                env = name,
                value = %v,
                "OTLP http/json is not supported; exporting http/protobuf to the same endpoint"
            );
            return Transport::Http;
        }
        tracing::warn!(
            plugin = "otel",
            env = name,
            value = %v,
            "unknown OTLP protocol, expected grpc or http/protobuf; ignored"
        );
    }
    Transport::Grpc
}

fn url(value: &impl Fn(&str) -> Option<String>, signal: Signal, transport: Transport) -> String {
    let [own, general] = signal.variables("ENDPOINT");
    let own = value(&own);
    let base = value(&general);
    match transport {
        Transport::Grpc => {
            let url = own
                .or(base)
                .unwrap_or_else(|| "http://localhost:4317".into());
            // The channel refuses a unix socket path, which has no `://`.
            if has_scheme(&url) || url.starts_with("unix:") {
                url
            } else if insecure(value, signal) {
                format!("http://{url}")
            } else {
                format!("https://{url}")
            }
        }
        Transport::Http => own.unwrap_or_else(|| {
            http_signal_url(base.as_deref().unwrap_or("http://localhost:4318"), signal)
        }),
    }
}

/// Whether `url` names its scheme: a `://` before any `/`, `?` or `#`, as the
/// exporter decides it.
fn has_scheme(url: &str) -> bool {
    url.split_once("://")
        .is_some_and(|(scheme, _)| !scheme.contains(['/', '?', '#']))
}

/// Whether a gRPC endpoint without a scheme is reached without TLS. The
/// specification reads a boolean variable as `true` only when it says so; any
/// other value but `false` is logged.
fn insecure(value: &impl Fn(&str) -> Option<String>, signal: Signal) -> bool {
    for name in signal.variables("INSECURE") {
        let name = name.as_str();
        let Some(v) = value(name) else { continue };
        if v.eq_ignore_ascii_case("true") {
            return true;
        }
        if !v.eq_ignore_ascii_case("false") {
            tracing::warn!(
                plugin = "otel",
                env = name,
                value = %v,
                "invalid OTLP insecure flag, expected true or false; read as false"
            );
        }
        return false;
    }
    false
}

/// The URL the HTTP exporter posts `signal` to, given the base URL of
/// `OTEL_EXPORTER_OTLP_ENDPOINT`: the specification sends traces to
/// `v1/traces` under it and metrics to `v1/metrics`. The path goes after a
/// slash the base's path already ends in, or after one added when it does
/// not, and before its query.
fn http_signal_url(base: &str, signal: Signal) -> String {
    let (path, query) = base.split_at(base.find(['?', '#']).unwrap_or(base.len()));
    let slash = if path.ends_with('/') { "" } else { "/" };
    format!("{path}{slash}{}{query}", signal.path())
}

fn timeout(value: &impl Fn(&str) -> Option<String>, signal: Signal) -> Duration {
    for name in signal.variables("TIMEOUT") {
        let name = name.as_str();
        let Some(v) = value(name) else { continue };
        match v.parse::<u64>() {
            Ok(0) => return NO_LIMIT,
            Ok(ms) if ms <= NO_LIMIT.as_millis() as u64 => return Duration::from_millis(ms),
            _ => tracing::warn!(
                plugin = "otel",
                env = name,
                value = %v,
                "invalid OTLP export timeout, expected milliseconds from 0 to 2147483647; ignored"
            ),
        }
    }
    DEFAULT_TIMEOUT
}

/// The metric export interval when `OTEL_METRIC_EXPORT_INTERVAL` does not set
/// one, as the specification has it.
const DEFAULT_INTERVAL: Duration = Duration::from_secs(60);

/// How the request duration metric is exported.
#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) struct MetricSettings {
    pub(super) export: ExportSettings,
    /// Between the start of one export and the next.
    pub(super) interval: Duration,
    pub(super) temporality: TemporalityPreference,
    pub(super) aggregation: HistogramAggregation,
}

/// `OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum TemporalityPreference {
    Cumulative,
    Delta,
    LowMemory,
}

impl TemporalityPreference {
    /// The value of the variable that picks it.
    pub(super) fn name(self) -> &'static str {
        match self {
            Self::Cumulative => "cumulative",
            Self::Delta => "delta",
            Self::LowMemory => "lowmemory",
        }
    }

    pub(super) fn temporality(self) -> Temporality {
        match self {
            Self::Cumulative => Temporality::Cumulative,
            Self::Delta => Temporality::Delta,
            Self::LowMemory => Temporality::LowMemory,
        }
    }
}

/// `OTEL_EXPORTER_OTLP_METRICS_DEFAULT_HISTOGRAM_AGGREGATION`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(super) enum HistogramAggregation {
    /// Buckets with fixed bounds, those the HTTP conventions advise.
    ExplicitBuckets,
    /// Buckets whose bounds follow the values recorded, base-2 exponential.
    Base2Exponential,
}

impl HistogramAggregation {
    /// The value of the variable that picks it.
    pub(super) fn name(self) -> &'static str {
        match self {
            Self::ExplicitBuckets => "explicit_bucket_histogram",
            Self::Base2Exponential => "base2_exponential_bucket_histogram",
        }
    }
}

impl MetricSettings {
    /// `None` when the metric is not exported.
    pub(super) fn from_env() -> Option<Self> {
        Self::resolve(env_var)
    }

    fn resolve(env: impl Fn(&str) -> Option<String>) -> Option<Self> {
        if !otlp_metrics(&env) {
            return None;
        }
        let value = |name: &str| trimmed(&env, name);
        Some(Self {
            export: ExportSettings::resolve(Signal::Metrics, &env),
            interval: interval(&value),
            temporality: temporality(&value),
            aggregation: aggregation(&value),
        })
    }
}

/// How PHP's log records are exported.
#[derive(Debug, Clone, PartialEq, Eq)]
pub(super) struct LogSettings {
    pub(super) export: ExportSettings,
    /// `OTEL_BLRP_MAX_QUEUE_SIZE`, read as [`queue_size`].
    pub(super) queue_size: usize,
    /// `OTEL_BLRP_MAX_EXPORT_BATCH_SIZE`, read as [`batch_size`]: the
    /// processor cuts it to the queue size.
    pub(super) batch_size: usize,
}

impl LogSettings {
    /// `None` when logs are not exported: `OTEL_LOGS_EXPORTER` does not name
    /// `otlp`, as [`names_otlp`] reads it.
    pub(super) fn from_env() -> Option<Self> {
        Self::resolve(env_var)
    }

    fn resolve(env: impl Fn(&str) -> Option<String>) -> Option<Self> {
        if !names_otlp(&env, "OTEL_LOGS_EXPORTER", "logs") {
            return None;
        }
        Some(Self {
            export: ExportSettings::resolve(Signal::Logs, &env),
            queue_size: item_count(
                &env,
                OTEL_BLRP_MAX_QUEUE_SIZE,
                OTEL_BLRP_MAX_QUEUE_SIZE_DEFAULT,
                "log records",
            ),
            batch_size: item_count(
                &env,
                OTEL_BLRP_MAX_EXPORT_BATCH_SIZE,
                OTEL_BLRP_MAX_EXPORT_BATCH_SIZE_DEFAULT,
                "log records",
            ),
        })
    }
}

/// Whether `OTEL_METRICS_EXPORTER` names `otlp`; see [`names_otlp`].
fn otlp_metrics(env: &impl Fn(&str) -> Option<String>) -> bool {
    names_otlp(env, "OTEL_METRICS_EXPORTER", "metrics")
}

/// Whether the exporter variable `name` names `otlp`, in any letter case,
/// alone or in a comma-separated list. Unset, it does not: where the
/// specification's default is `otlp`, OxPHP exports the signal only when
/// asked to. Any other exporter but `none` is logged and ignored.
fn names_otlp(env: &impl Fn(&str) -> Option<String>, name: &str, signal: &str) -> bool {
    let Some(list) = env(name) else {
        return false;
    };
    let mut otlp = false;
    for exporter in list.split(',').map(str::trim).filter(|n| !n.is_empty()) {
        if exporter.eq_ignore_ascii_case("otlp") {
            otlp = true;
        } else if !exporter.eq_ignore_ascii_case("none") {
            tracing::warn!(
                plugin = "otel",
                env = name,
                value = %exporter,
                "unsupported {signal} exporter, expected otlp or none; ignored"
            );
        }
    }
    otlp
}

fn interval(value: &impl Fn(&str) -> Option<String>) -> Duration {
    const NAME: &str = "OTEL_METRIC_EXPORT_INTERVAL";
    let Some(v) = value(NAME) else {
        return DEFAULT_INTERVAL;
    };
    match v.parse::<u64>() {
        Ok(ms) if (1..=NO_LIMIT.as_millis() as u64).contains(&ms) => Duration::from_millis(ms),
        _ => {
            tracing::warn!(
                plugin = "otel",
                env = NAME,
                value = %v,
                "invalid metric export interval, expected milliseconds from 1 to 2147483647; ignored"
            );
            DEFAULT_INTERVAL
        }
    }
}

fn temporality(value: &impl Fn(&str) -> Option<String>) -> TemporalityPreference {
    const NAME: &str = "OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE";
    let Some(v) = value(NAME) else {
        return TemporalityPreference::Cumulative;
    };
    [
        TemporalityPreference::Cumulative,
        TemporalityPreference::Delta,
        TemporalityPreference::LowMemory,
    ]
    .into_iter()
    .find(|t| v.eq_ignore_ascii_case(t.name()))
    .unwrap_or_else(|| {
        tracing::warn!(
            plugin = "otel",
            env = NAME,
            value = %v,
            "unknown metrics temporality preference, expected cumulative, delta or lowmemory; ignored"
        );
        TemporalityPreference::Cumulative
    })
}

fn aggregation(value: &impl Fn(&str) -> Option<String>) -> HistogramAggregation {
    const NAME: &str = "OTEL_EXPORTER_OTLP_METRICS_DEFAULT_HISTOGRAM_AGGREGATION";
    let Some(v) = value(NAME) else {
        return HistogramAggregation::ExplicitBuckets;
    };
    [
        HistogramAggregation::ExplicitBuckets,
        HistogramAggregation::Base2Exponential,
    ]
    .into_iter()
    .find(|a| v.eq_ignore_ascii_case(a.name()))
    .unwrap_or_else(|| {
        tracing::warn!(
            plugin = "otel",
            env = NAME,
            value = %v,
            "unknown histogram aggregation, expected explicit_bucket_histogram or \
             base2_exponential_bucket_histogram; ignored"
        );
        HistogramAggregation::ExplicitBuckets
    })
}

/// The number of spans the batch processor's queue holds,
/// `OTEL_BSP_MAX_QUEUE_SIZE`, read like the other variables here: trimmed, and
/// a value that is not a whole number logged and ignored. The processor is
/// given this number over its own reading, which does not trim, so that the
/// spans that do not fit are counted against the size it uses.
pub(super) fn queue_size(env: impl Fn(&str) -> Option<String>) -> usize {
    item_count(
        &env,
        OTEL_BSP_MAX_QUEUE_SIZE,
        OTEL_BSP_MAX_QUEUE_SIZE_DEFAULT,
        "spans",
    )
}

/// The most spans one export carries, `OTEL_BSP_MAX_EXPORT_BATCH_SIZE`, read
/// as [`queue_size`]. The processor cuts it to its queue size when it reads
/// the variables, so it is given this one too: cut to its own reading of the
/// queue size, a batch could end up smaller than the queue it is given allows.
pub(super) fn batch_size(env: impl Fn(&str) -> Option<String>) -> usize {
    item_count(
        &env,
        OTEL_BSP_MAX_EXPORT_BATCH_SIZE,
        OTEL_BSP_MAX_EXPORT_BATCH_SIZE_DEFAULT,
        "spans",
    )
}

fn item_count(
    env: &impl Fn(&str) -> Option<String>,
    name: &str,
    default: usize,
    items: &str,
) -> usize {
    let Some(value) = env(name) else {
        return default;
    };
    let value = value.trim();
    if value.is_empty() {
        return default;
    }
    value.parse().unwrap_or_else(|_| {
        tracing::warn!(
            plugin = "otel",
            env = name,
            value = %value,
            "invalid OTel batch processor size, expected a whole number of {items}; ignored"
        );
        default
    })
}

/// `key=value,key2=value2`, read as the exporter reads it: names trimmed,
/// values trimmed and percent-decoded, or kept as written, untrimmed, when
/// that fails, and a pair with an empty name or value skipped.
fn parse_headers(raw: &str) -> Vec<(String, String)> {
    raw.split_terminator(',')
        .filter_map(|pair| {
            let (name, value) = pair.trim().split_once('=')?;
            let name = name.trim();
            let value = exporter_decoded(value.trim()).unwrap_or_else(|| value.to_string());
            (!name.is_empty() && !value.is_empty()).then(|| (name.to_string(), value))
        })
        .collect()
}

/// `value` with each `%XX` replaced by the byte it names, or `None` when one is
/// malformed or the bytes are not UTF-8.
pub(super) fn percent_decoded(value: &str) -> Option<String> {
    let hex = |digit: u8| char::from(digit).to_digit(16);
    decoded(value, |[high, low]| {
        Some((hex(high)? * 16 + hex(low)?) as u8)
    })
}

/// As the exporter of `opentelemetry-otlp` 0.33 decodes a header value: it
/// reads the two characters after `%` with `u8::from_str_radix`, which takes a
/// sign, so `%+f` is the byte 0x0f (`exporter/mod.rs`, `url_decode`). A value
/// decoded differently would be sent where the exporter drops it.
fn exporter_decoded(value: &str) -> Option<String> {
    decoded(value, |pair| {
        u8::from_str_radix(std::str::from_utf8(&pair).ok()?, 16).ok()
    })
}

fn decoded(value: &str, byte_of: impl Fn([u8; 2]) -> Option<u8>) -> Option<String> {
    let mut bytes = Vec::with_capacity(value.len());
    let mut rest = value.as_bytes();
    while let Some((&byte, tail)) = rest.split_first() {
        if byte == b'%' {
            let (&pair, tail) = tail.split_first_chunk()?;
            bytes.push(byte_of(pair)?);
            rest = tail;
        } else {
            bytes.push(byte);
            rest = tail;
        }
    }
    String::from_utf8(bytes).ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_batch_sizes_are_read_trimmed_and_an_invalid_one_ignored() {
        type Read = fn(&dyn Fn(&str) -> Option<String>) -> usize;
        let sizes: [(&str, usize, Read); 2] = [
            ("OTEL_BSP_MAX_QUEUE_SIZE", 2048, |env| queue_size(env)),
            ("OTEL_BSP_MAX_EXPORT_BATCH_SIZE", 512, |env| batch_size(env)),
        ];
        for (variable, default_size, read) in sizes {
            let size = |value: Option<&str>| {
                read(&|name: &str| (name == variable).then(|| value.map(str::to_string))?)
            };
            assert_eq!(size(Some("100")), 100, "{variable}");
            assert_eq!(size(Some(" 100 ")), 100, "{variable}");
            assert_eq!(size(Some("0")), 0, "{variable}");
            for default in [None, Some(""), Some("  "), Some("1k"), Some("-1")] {
                assert_eq!(size(default), default_size, "{variable} {default:?}");
            }
        }
    }

    /// The value `vars` gives `name`.
    fn var<'a>(vars: &'a [(&str, &str)]) -> impl Fn(&str) -> Option<String> + 'a {
        |name| {
            vars.iter()
                .find(|(n, _)| *n == name)
                .map(|(_, v)| v.to_string())
        }
    }

    fn resolve(vars: &[(&str, &str)]) -> ExportSettings {
        ExportSettings::resolve(Signal::Traces, var(vars))
    }

    fn metrics(vars: &[(&str, &str)]) -> Option<MetricSettings> {
        MetricSettings::resolve(var(vars))
    }

    /// The settings of the metric exporter, which `vars` turns on.
    fn metric_export(vars: &[(&str, &str)]) -> ExportSettings {
        let mut vars = vars.to_vec();
        vars.push(("OTEL_METRICS_EXPORTER", "otlp"));
        metrics(&vars).expect("on").export
    }

    fn logs(vars: &[(&str, &str)]) -> Option<LogSettings> {
        LogSettings::resolve(var(vars))
    }

    /// What `f` logs, its own thread's lines only.
    fn logged(f: impl FnOnce()) -> String {
        // While one dispatcher is live, tracing-core 0.1.36 sets a call site's
        // interest from the subscriber of the thread that reaches it first
        // (`has_just_one`), and never again: a site another test's thread
        // reaches first, with no subscriber, stays off for this one. A second
        // dispatcher, kept for the whole run, has every site ask them all.
        static SECOND: std::sync::OnceLock<tracing::Dispatch> = std::sync::OnceLock::new();
        SECOND.get_or_init(|| tracing::Dispatch::new(tracing::subscriber::NoSubscriber::default()));
        let logged = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
        let writer = logged.clone();
        let subscriber = tracing_subscriber::fmt()
            .with_writer(move || Writer(writer.clone()))
            .with_ansi(false)
            .finish();
        tracing::subscriber::with_default(subscriber, f);
        let out = logged.lock().unwrap().clone();
        String::from_utf8(out).unwrap()
    }

    #[test]
    fn a_capture_sees_a_call_site_another_thread_reaches_first() {
        fn warn_from_a_call_site_of_its_own() {
            tracing::warn!("reached from two threads");
        }
        let out = logged(|| {
            std::thread::spawn(warn_from_a_call_site_of_its_own)
                .join()
                .unwrap();
            warn_from_a_call_site_of_its_own();
        });
        assert!(out.contains("reached from two threads"), "{out:?}");
    }

    #[test]
    fn logs_are_exported_only_when_the_exporter_variable_names_otlp() {
        let out = logged(|| {
            assert!(logs(&[]).is_none());
            for off in ["", "  ", "none", "console", "logging"] {
                assert!(logs(&[("OTEL_LOGS_EXPORTER", off)]).is_none(), "{off:?}");
            }
            for on in ["otlp", "OTLP", " Otlp ", "none, otlp", "console,otlp"] {
                assert!(logs(&[("OTEL_LOGS_EXPORTER", on)]).is_some(), "{on:?}");
            }
        });
        assert!(
            out.contains("unsupported logs exporter, expected otlp or none; ignored"),
            "{out}"
        );
        assert!(
            out.contains("env=\"OTEL_LOGS_EXPORTER\" value=console"),
            "{out}"
        );
        assert_eq!(out.matches(" WARN ").count(), 3, "{out}");
    }

    #[test]
    fn the_logs_signal_reads_its_own_variables_first() {
        let own = logs(&[
            ("OTEL_LOGS_EXPORTER", "otlp"),
            ("OTEL_EXPORTER_OTLP_LOGS_ENDPOINT", "http://c:4318/x"),
            ("OTEL_EXPORTER_OTLP_LOGS_PROTOCOL", "http/protobuf"),
            ("OTEL_EXPORTER_OTLP_ENDPOINT", "http://general:4318"),
            (
                "OTEL_EXPORTER_OTLP_METRICS_ENDPOINT",
                "http://metrics:4318/m",
            ),
        ])
        .expect("on")
        .export;
        assert_eq!(own.transport, Transport::Http);
        assert_eq!(own.url, "http://c:4318/x");

        let general = logs(&[
            ("OTEL_LOGS_EXPORTER", "otlp"),
            ("OTEL_EXPORTER_OTLP_PROTOCOL", "http/protobuf"),
            ("OTEL_EXPORTER_OTLP_ENDPOINT", "http://c:4318"),
        ])
        .expect("on")
        .export;
        assert_eq!(general.url, "http://c:4318/v1/logs");
    }

    #[test]
    fn blrp_sizes_default_to_the_specification() {
        let sizes = |vars: &[(&str, &str)]| {
            let mut vars = vars.to_vec();
            vars.push(("OTEL_LOGS_EXPORTER", "otlp"));
            let settings = logs(&vars).expect("on");
            (settings.queue_size, settings.batch_size)
        };
        assert_eq!(sizes(&[]), (2048, 512));
        assert_eq!(
            sizes(&[
                ("OTEL_BLRP_MAX_QUEUE_SIZE", " 100 "),
                ("OTEL_BLRP_MAX_EXPORT_BATCH_SIZE", "500"),
            ]),
            (100, 500)
        );
        let out = logged(|| {
            assert_eq!(
                sizes(&[
                    ("OTEL_BLRP_MAX_QUEUE_SIZE", "many"),
                    ("OTEL_BLRP_MAX_EXPORT_BATCH_SIZE", "-1"),
                ]),
                (2048, 512)
            );
        });
        assert!(
            out.contains("expected a whole number of log records; ignored"),
            "{out}"
        );
        assert!(
            out.contains("env=\"OTEL_BLRP_MAX_QUEUE_SIZE\" value=many"),
            "{out}"
        );
        // The span processor's variables are not the log processor's.
        assert_eq!(sizes(&[("OTEL_BSP_MAX_QUEUE_SIZE", "7")]), (2048, 512));
    }

    #[test]
    fn metrics_are_exported_only_when_the_exporter_variable_names_otlp() {
        for off in [
            "",
            "  ",
            "none",
            "None",
            "prometheus",
            "console,none",
            "otlp/stdout",
        ] {
            assert_eq!(metrics(&[("OTEL_METRICS_EXPORTER", off)]), None, "{off:?}");
        }
        assert_eq!(metrics(&[]), None);
        for on in ["otlp", " OTLP ", "prometheus, otlp", "otlp,,none"] {
            let settings = metrics(&[("OTEL_METRICS_EXPORTER", on)]);
            assert_eq!(
                settings,
                Some(MetricSettings {
                    export: ExportSettings {
                        transport: Transport::Grpc,
                        url: "http://localhost:4317".into(),
                        timeout: Duration::from_secs(10),
                        headers: Vec::new(),
                    },
                    interval: Duration::from_secs(60),
                    temporality: TemporalityPreference::Cumulative,
                    aggregation: HistogramAggregation::ExplicitBuckets,
                }),
                "{on:?}"
            );
        }
    }

    #[test]
    fn the_metrics_variables_are_read_before_the_general_ones_and_not_those_of_traces() {
        let http = metric_export(&[
            ("OTEL_EXPORTER_OTLP_PROTOCOL", "http/protobuf"),
            (
                "OTEL_EXPORTER_OTLP_ENDPOINT",
                "https://otlp.example.com/otlp?k=v",
            ),
            (
                "OTEL_EXPORTER_OTLP_TRACES_ENDPOINT",
                "https://traces.example.com/t",
            ),
            ("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", "grpc"),
            ("OTEL_EXPORTER_OTLP_TRACES_TIMEOUT", "1"),
            ("OTEL_EXPORTER_OTLP_TRACES_HEADERS", "t=1"),
            ("OTEL_EXPORTER_OTLP_HEADERS", "g=1"),
        ]);
        assert_eq!(http.transport, Transport::Http);
        assert_eq!(http.url, "https://otlp.example.com/otlp/v1/metrics?k=v");
        assert_eq!(http.timeout, Duration::from_secs(10));
        assert_eq!(http.headers, [("g".to_string(), "1".to_string())]);

        let own = metric_export(&[
            ("OTEL_EXPORTER_OTLP_METRICS_PROTOCOL", "grpc"),
            ("OTEL_EXPORTER_OTLP_PROTOCOL", "http/protobuf"),
            ("OTEL_EXPORTER_OTLP_METRICS_ENDPOINT", "collector:4317"),
            ("OTEL_EXPORTER_OTLP_ENDPOINT", "http://other:4318"),
            ("OTEL_EXPORTER_OTLP_METRICS_INSECURE", "true"),
            ("OTEL_EXPORTER_OTLP_INSECURE", "false"),
            ("OTEL_EXPORTER_OTLP_METRICS_TIMEOUT", "2500"),
            ("OTEL_EXPORTER_OTLP_TIMEOUT", "7000"),
            ("OTEL_EXPORTER_OTLP_METRICS_HEADERS", "m=a%20b"),
            ("OTEL_EXPORTER_OTLP_HEADERS", "g=1"),
        ]);
        assert_eq!(own.transport, Transport::Grpc);
        assert_eq!(own.url, "http://collector:4317");
        assert_eq!(own.timeout, Duration::from_millis(2500));
        assert_eq!(own.headers, [("m".to_string(), "a b".to_string())]);

        let full = metric_export(&[
            ("OTEL_EXPORTER_OTLP_METRICS_PROTOCOL", "http/protobuf"),
            (
                "OTEL_EXPORTER_OTLP_METRICS_ENDPOINT",
                "https://otlp.example.com/m",
            ),
        ]);
        assert_eq!(full.url, "https://otlp.example.com/m", "no path is added");
        let default = metric_export(&[("OTEL_EXPORTER_OTLP_PROTOCOL", "http/protobuf")]);
        assert_eq!(default.url, "http://localhost:4318/v1/metrics");
    }

    #[test]
    fn the_metric_interval_temporality_and_aggregation_are_read_trimmed_in_any_case() {
        let on = |vars: &[(&str, &str)]| {
            let mut vars = vars.to_vec();
            vars.push(("OTEL_METRICS_EXPORTER", "otlp"));
            metrics(&vars).expect("on")
        };
        let interval = |v| on(&[("OTEL_METRIC_EXPORT_INTERVAL", v)]).interval;
        assert_eq!(interval(" 1000 "), Duration::from_secs(1));
        assert_eq!(interval("2147483647"), NO_LIMIT);
        for invalid in ["", "0", "-1", "1s", "1.5", "2147483648"] {
            assert_eq!(interval(invalid), Duration::from_secs(60), "{invalid:?}");
        }

        let temporality =
            |v| on(&[("OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE", v)]).temporality;
        assert_eq!(temporality(" Delta "), TemporalityPreference::Delta);
        assert_eq!(temporality("LOWMEMORY"), TemporalityPreference::LowMemory);
        assert_eq!(temporality("cumulative"), TemporalityPreference::Cumulative);
        for invalid in ["", "deltas", "delta,cumulative"] {
            assert_eq!(
                temporality(invalid),
                TemporalityPreference::Cumulative,
                "{invalid:?}"
            );
        }

        let aggregation = |v| {
            on(&[(
                "OTEL_EXPORTER_OTLP_METRICS_DEFAULT_HISTOGRAM_AGGREGATION",
                v,
            )])
            .aggregation
        };
        assert_eq!(
            aggregation(" Base2_Exponential_Bucket_Histogram "),
            HistogramAggregation::Base2Exponential
        );
        for explicit in ["", "explicit_bucket_histogram", "exponential", "base2"] {
            assert_eq!(
                aggregation(explicit),
                HistogramAggregation::ExplicitBuckets,
                "{explicit:?}"
            );
        }
    }

    #[test]
    fn an_invalid_metric_setting_is_logged_with_its_variable() {
        let logged = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
        let writer = logged.clone();
        let subscriber = tracing_subscriber::fmt()
            .with_writer(move || Writer(writer.clone()))
            .with_ansi(false)
            .finish();
        tracing::subscriber::with_default(subscriber, || {
            metrics(&[
                ("OTEL_METRICS_EXPORTER", "otlp,prometheus,none"),
                ("OTEL_METRIC_EXPORT_INTERVAL", "0"),
                (
                    "OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE",
                    "deltas",
                ),
                (
                    "OTEL_EXPORTER_OTLP_METRICS_DEFAULT_HISTOGRAM_AGGREGATION",
                    "exponential",
                ),
                ("OTEL_EXPORTER_OTLP_METRICS_PROTOCOL", "thrift"),
            ]);
        });
        let out = String::from_utf8(logged.lock().unwrap().clone()).unwrap();
        for line in [
            "env=\"OTEL_METRICS_EXPORTER\" value=prometheus",
            "env=\"OTEL_METRIC_EXPORT_INTERVAL\" value=0",
            "env=\"OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE\" value=deltas",
            "env=\"OTEL_EXPORTER_OTLP_METRICS_DEFAULT_HISTOGRAM_AGGREGATION\" value=exponential",
            "env=\"OTEL_EXPORTER_OTLP_METRICS_PROTOCOL\" value=thrift",
        ] {
            assert!(out.contains(line), "{line} not in: {out}");
        }
        assert_eq!(out.matches(" WARN ").count(), 5, "{out}");
    }

    #[test]
    fn unset_variables_give_the_defaults_of_the_transport() {
        assert_eq!(
            resolve(&[]),
            ExportSettings {
                transport: Transport::Grpc,
                url: "http://localhost:4317".into(),
                timeout: Duration::from_secs(10),
                headers: Vec::new(),
            }
        );
        let http = resolve(&[("OTEL_EXPORTER_OTLP_PROTOCOL", "http/protobuf")]);
        assert_eq!(http.transport, Transport::Http);
        assert_eq!(http.url, "http://localhost:4318/v1/traces");
    }

    #[test]
    fn an_empty_or_blank_value_counts_as_unset() {
        for blank in ["", "  ", "\n"] {
            let s = resolve(&[
                ("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", blank),
                ("OTEL_EXPORTER_OTLP_PROTOCOL", "http/protobuf"),
                ("OTEL_EXPORTER_OTLP_TRACES_ENDPOINT", blank),
                ("OTEL_EXPORTER_OTLP_ENDPOINT", blank),
                ("OTEL_EXPORTER_OTLP_TRACES_TIMEOUT", blank),
                ("OTEL_EXPORTER_OTLP_TIMEOUT", blank),
            ]);
            assert_eq!(s.transport, Transport::Http, "{blank:?}");
            assert_eq!(s.url, "http://localhost:4318/v1/traces", "{blank:?}");
            assert_eq!(s.timeout, Duration::from_secs(10), "{blank:?}");
            let grpc = resolve(&[("OTEL_EXPORTER_OTLP_ENDPOINT", blank)]);
            assert_eq!(grpc.url, "http://localhost:4317", "{blank:?}");
        }
    }

    #[test]
    fn the_traces_variables_are_read_before_the_general_ones() {
        let s = resolve(&[
            ("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", "http/protobuf"),
            ("OTEL_EXPORTER_OTLP_PROTOCOL", "grpc"),
            (
                "OTEL_EXPORTER_OTLP_TRACES_ENDPOINT",
                "https://otlp.example.com/in",
            ),
            ("OTEL_EXPORTER_OTLP_ENDPOINT", "http://collector:4318"),
            ("OTEL_EXPORTER_OTLP_TRACES_TIMEOUT", "2500"),
            ("OTEL_EXPORTER_OTLP_TIMEOUT", "7000"),
        ]);
        assert_eq!(s.transport, Transport::Http);
        assert_eq!(
            s.url, "https://otlp.example.com/in",
            "the URL for traces is used as is, with no path added"
        );
        assert_eq!(s.timeout, Duration::from_millis(2500));
        let grpc = resolve(&[("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", "grpc")]);
        assert_eq!(grpc.transport, Transport::Grpc);
    }

    #[test]
    fn the_protocol_is_matched_in_any_case_and_around_spaces() {
        for v in ["HTTP/PROTOBUF", " http/protobuf ", "Http/Protobuf"] {
            let s = resolve(&[("OTEL_EXPORTER_OTLP_PROTOCOL", v)]);
            assert_eq!(s.transport, Transport::Http, "{v:?}");
        }
        let s = resolve(&[
            ("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", "GRPC"),
            ("OTEL_EXPORTER_OTLP_PROTOCOL", "http/protobuf"),
        ]);
        assert_eq!(s.transport, Transport::Grpc);
    }

    #[test]
    fn an_unknown_protocol_is_skipped_and_http_json_sends_protobuf() {
        let s = resolve(&[
            ("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", "thrift"),
            ("OTEL_EXPORTER_OTLP_PROTOCOL", "http/protobuf"),
        ]);
        assert_eq!(s.transport, Transport::Http);
        let s = resolve(&[("OTEL_EXPORTER_OTLP_PROTOCOL", "http")]);
        assert_eq!(s.transport, Transport::Grpc);
        let s = resolve(&[
            ("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", "http/json"),
            ("OTEL_EXPORTER_OTLP_PROTOCOL", "grpc"),
        ]);
        assert_eq!(s.transport, Transport::Http);
        assert_eq!(s.url, "http://localhost:4318/v1/traces");
    }

    #[test]
    fn the_signal_path_goes_into_the_path_of_the_base_url() {
        for (base, url) in [
            ("http://localhost:4318", "http://localhost:4318/v1/traces"),
            ("http://localhost:4318/", "http://localhost:4318/v1/traces"),
            (
                "https://otlp.example.com/otlp",
                "https://otlp.example.com/otlp/v1/traces",
            ),
            (
                "https://otlp.example.com/otlp/",
                "https://otlp.example.com/otlp/v1/traces",
            ),
            (
                "https://otlp.example.com/otlp?token=a/b",
                "https://otlp.example.com/otlp/v1/traces?token=a/b",
            ),
            (
                "https://otlp.example.com?token=a",
                "https://otlp.example.com/v1/traces?token=a",
            ),
        ] {
            assert_eq!(http_signal_url(base, Signal::Traces), url, "base {base}");
            assert_eq!(
                http_signal_url(base, Signal::Metrics),
                url.replace("v1/traces", "v1/metrics"),
                "base {base}"
            );
        }
    }

    #[test]
    fn a_zero_timeout_is_no_limit_and_an_invalid_one_is_skipped() {
        let timeout = |vars: &[(&str, &str)]| resolve(vars).timeout;
        assert_eq!(timeout(&[("OTEL_EXPORTER_OTLP_TIMEOUT", "0")]), NO_LIMIT);
        assert_eq!(NO_LIMIT.as_millis(), 2_147_483_647);
        assert_eq!(
            timeout(&[("OTEL_EXPORTER_OTLP_TIMEOUT", " 5000 ")]),
            Duration::from_millis(5000)
        );
        assert_eq!(
            timeout(&[("OTEL_EXPORTER_OTLP_TIMEOUT", "2147483647")]),
            NO_LIMIT
        );
        for invalid in ["10s", "-1", "1.5", "2147483648", "18446744073709551616"] {
            assert_eq!(
                timeout(&[("OTEL_EXPORTER_OTLP_TIMEOUT", invalid)]),
                Duration::from_secs(10),
                "{invalid:?}"
            );
            assert_eq!(
                timeout(&[
                    ("OTEL_EXPORTER_OTLP_TRACES_TIMEOUT", invalid),
                    ("OTEL_EXPORTER_OTLP_TIMEOUT", "3000"),
                ]),
                Duration::from_millis(3000),
                "{invalid:?} in the variable for traces is skipped"
            );
        }
    }

    #[test]
    fn an_invalid_value_is_logged_with_its_variable() {
        let logged = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
        let writer = logged.clone();
        let subscriber = tracing_subscriber::fmt()
            .with_writer(move || Writer(writer.clone()))
            .with_ansi(false)
            .finish();
        tracing::subscriber::with_default(subscriber, || {
            resolve(&[
                ("OTEL_EXPORTER_OTLP_TRACES_PROTOCOL", "thrift"),
                ("OTEL_EXPORTER_OTLP_PROTOCOL", "http/json"),
                ("OTEL_EXPORTER_OTLP_TIMEOUT", "10s"),
            ]);
        });
        let out = String::from_utf8(logged.lock().unwrap().clone()).unwrap();
        for line in [
            "env=\"OTEL_EXPORTER_OTLP_TRACES_PROTOCOL\" value=thrift",
            "env=\"OTEL_EXPORTER_OTLP_PROTOCOL\" value=http/json",
            "env=\"OTEL_EXPORTER_OTLP_TIMEOUT\" value=10s",
        ] {
            assert!(out.contains(line), "{line} not in: {out}");
        }
        assert_eq!(out.matches(" WARN ").count(), 3, "{out}");
    }

    #[cfg(unix)]
    #[test]
    fn a_value_that_is_not_unicode_is_logged_and_skipped() {
        use std::os::unix::ffi::OsStrExt;
        let logged = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
        let writer = logged.clone();
        let subscriber = tracing_subscriber::fmt()
            .with_writer(move || Writer(writer.clone()))
            .with_ansi(false)
            .finish();
        let vars = [
            (
                "OTEL_EXPORTER_OTLP_TRACES_PROTOCOL",
                Some(std::ffi::OsStr::from_bytes(b"http/\xff")),
            ),
            (
                "OTEL_EXPORTER_OTLP_PROTOCOL",
                Some(std::ffi::OsStr::new("http/protobuf")),
            ),
        ];
        let settings = crate::config::test_env::with_env_os(&vars, || {
            tracing::subscriber::with_default(subscriber, || {
                ExportSettings::from_env(Signal::Traces)
            })
        });

        assert_eq!(settings.transport, Transport::Http);
        let out = String::from_utf8(logged.lock().unwrap().clone()).unwrap();
        assert!(
            out.contains("env=\"OTEL_EXPORTER_OTLP_TRACES_PROTOCOL\"") && out.contains("Unicode"),
            "{out}"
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

    #[test]
    fn a_grpc_endpoint_without_a_scheme_takes_one_from_insecure() {
        let grpc = |vars: &[(&str, &str)]| {
            let mut all = vec![("OTEL_EXPORTER_OTLP_PROTOCOL", "grpc")];
            all.extend_from_slice(vars);
            resolve(&all).url
        };
        let endpoint = |url| ("OTEL_EXPORTER_OTLP_ENDPOINT", url);
        let insecure = |v| ("OTEL_EXPORTER_OTLP_INSECURE", v);
        let traces_insecure = |v| ("OTEL_EXPORTER_OTLP_TRACES_INSECURE", v);

        assert_eq!(grpc(&[endpoint("c:4317")]), "https://c:4317");
        assert_eq!(
            grpc(&[endpoint("c:4317"), insecure(" TRUE ")]),
            "http://c:4317"
        );
        assert_eq!(
            grpc(&[endpoint("c:4317"), insecure("false")]),
            "https://c:4317"
        );
        assert_eq!(
            grpc(&[
                endpoint("c:4317"),
                traces_insecure("true"),
                insecure("false")
            ]),
            "http://c:4317"
        );
        assert_eq!(
            grpc(&[endpoint("c:4317"), traces_insecure(" "), insecure("true")]),
            "http://c:4317"
        );
        assert_eq!(
            grpc(&[
                ("OTEL_EXPORTER_OTLP_TRACES_ENDPOINT", "c:4317"),
                insecure("true")
            ]),
            "http://c:4317"
        );
        // A scheme of its own wins, and `://` after the path does not count.
        assert_eq!(
            grpc(&[endpoint("https://c:4317"), insecure("true")]),
            "https://c:4317"
        );
        assert_eq!(grpc(&[endpoint("http://c:4317")]), "http://c:4317");
        assert_eq!(
            grpc(&[endpoint("c:4317/p://q"), insecure("true")]),
            "http://c:4317/p://q"
        );
        // A unix socket path is left for the channel to refuse.
        assert_eq!(
            grpc(&[endpoint("unix:/run/collector.sock")]),
            "unix:/run/collector.sock"
        );
        // Over http/protobuf the endpoint is taken as written.
        assert_eq!(
            resolve(&[
                ("OTEL_EXPORTER_OTLP_PROTOCOL", "http/protobuf"),
                endpoint("c:4318"),
                insecure("true"),
            ])
            .url,
            "c:4318/v1/traces"
        );
    }

    #[test]
    fn an_insecure_value_other_than_true_or_false_is_logged_and_read_as_false() {
        let logged = std::sync::Arc::new(std::sync::Mutex::new(Vec::new()));
        let writer = logged.clone();
        let subscriber = tracing_subscriber::fmt()
            .with_writer(move || Writer(writer.clone()))
            .with_ansi(false)
            .finish();
        let settings = tracing::subscriber::with_default(subscriber, || {
            resolve(&[
                ("OTEL_EXPORTER_OTLP_ENDPOINT", "c:4317"),
                ("OTEL_EXPORTER_OTLP_TRACES_INSECURE", "yes"),
                ("OTEL_EXPORTER_OTLP_INSECURE", "true"),
            ])
        });

        assert_eq!(settings.url, "https://c:4317");
        let out = String::from_utf8(logged.lock().unwrap().clone()).unwrap();
        assert!(
            out.contains("env=\"OTEL_EXPORTER_OTLP_TRACES_INSECURE\"") && out.contains("value=yes"),
            "{out}"
        );
    }

    #[test]
    fn headers_come_from_the_traces_variable_unless_it_is_blank() {
        let headers = |vars: &[(&str, &str)]| resolve(vars).headers;
        let general = (
            "OTEL_EXPORTER_OTLP_HEADERS",
            " api-key = k%3Dv , x=1,=y,z=,%zz=%zz,w= %zz",
        );
        let expected: Vec<(String, String)> = [
            ("api-key", "k=v"),
            ("x", "1"),
            ("%zz", "%zz"),
            ("w", " %zz"),
        ]
        .iter()
        .map(|(n, v)| (n.to_string(), v.to_string()))
        .collect();
        assert_eq!(headers(&[general]), expected);
        for blank in ["", "  "] {
            assert_eq!(
                headers(&[("OTEL_EXPORTER_OTLP_TRACES_HEADERS", blank), general]),
                expected,
                "{blank:?}"
            );
        }
        assert_eq!(
            headers(&[("OTEL_EXPORTER_OTLP_TRACES_HEADERS", "t=a%20b"), general]),
            [("t".to_string(), "a b".to_string())]
        );
        assert_eq!(headers(&[]), []);
    }

    /// RFC 3986 section 2.1: a percent sign is followed by exactly two hex
    /// digits; a sign before them is not one.
    #[test]
    fn a_percent_sign_takes_two_hex_digits_and_nothing_else() {
        assert_eq!(percent_decoded("a%2Cb%3d").as_deref(), Some("a,b="));
        assert_eq!(percent_decoded("%C3%A9").as_deref(), Some("é"));
        for malformed in ["%+f", "%-1", "% f", "%f", "%", "%zz", "%C3"] {
            assert_eq!(percent_decoded(malformed), None, "{malformed:?}");
        }
    }
}
