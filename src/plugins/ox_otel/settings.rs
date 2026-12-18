//! Where spans are exported to, over which transport, how long an export may
//! take and which headers it carries: the `OTEL_EXPORTER_OTLP_*` variables
//! OxPHP reads itself, resolved as the OTLP exporter specification says, and
//! the sizes of the batch processor's queue and batches. The exporter reads the
//! compression variables on its own.
//!
//! A gRPC endpoint without a scheme gets `https://`, or `http://` when
//! `OTEL_EXPORTER_OTLP_INSECURE` says `true`: OxPHP builds the channel, so the
//! exporter's own rule for it does not apply.
//!
//! For each setting the variable for traces is read first, then the general
//! one. A value that is empty or only spaces counts as unset, and an invalid
//! one is logged at warn level and skipped like an unset one, except that an
//! invalid insecure flag is read as `false`.

use std::time::Duration;

use opentelemetry_sdk::trace::{
    OTEL_BSP_MAX_EXPORT_BATCH_SIZE, OTEL_BSP_MAX_EXPORT_BATCH_SIZE_DEFAULT,
    OTEL_BSP_MAX_QUEUE_SIZE, OTEL_BSP_MAX_QUEUE_SIZE_DEFAULT,
};

/// The transport spans are exported over.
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
    /// The URL spans are sent to: the gRPC endpoint, or the full OTLP/HTTP URL.
    pub(super) url: String,
    pub(super) timeout: Duration,
    /// The headers sent with every export, names and values as the exporter
    /// reads them from the variable. The exporter reads the header variables
    /// again and puts what it finds over these, which is the same headers,
    /// except where it takes a variable for traces that is set but blank as no
    /// headers at all.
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

impl ExportSettings {
    pub(super) fn from_env() -> Self {
        Self::resolve(env_var)
    }

    fn resolve(env: impl Fn(&str) -> Option<String>) -> Self {
        let value = |name: &str| {
            env(name)
                .map(|v| v.trim().to_string())
                .filter(|v| !v.is_empty())
        };
        let transport = transport(&value);
        Self {
            transport,
            url: url(&value, transport),
            timeout: timeout(&value),
            headers: value("OTEL_EXPORTER_OTLP_TRACES_HEADERS")
                .or_else(|| value("OTEL_EXPORTER_OTLP_HEADERS"))
                .map_or_else(Vec::new, |raw| parse_headers(&raw)),
        }
    }
}

fn transport(value: &impl Fn(&str) -> Option<String>) -> Transport {
    for name in [
        "OTEL_EXPORTER_OTLP_TRACES_PROTOCOL",
        "OTEL_EXPORTER_OTLP_PROTOCOL",
    ] {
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

fn url(value: &impl Fn(&str) -> Option<String>, transport: Transport) -> String {
    let traces = value("OTEL_EXPORTER_OTLP_TRACES_ENDPOINT");
    let base = value("OTEL_EXPORTER_OTLP_ENDPOINT");
    match transport {
        Transport::Grpc => {
            let url = traces
                .or(base)
                .unwrap_or_else(|| "http://localhost:4317".into());
            // The channel refuses a unix socket path, which has no `://`.
            if has_scheme(&url) || url.starts_with("unix:") {
                url
            } else if insecure(value) {
                format!("http://{url}")
            } else {
                format!("https://{url}")
            }
        }
        Transport::Http => traces
            .unwrap_or_else(|| http_traces_url(base.as_deref().unwrap_or("http://localhost:4318"))),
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
fn insecure(value: &impl Fn(&str) -> Option<String>) -> bool {
    for name in [
        "OTEL_EXPORTER_OTLP_TRACES_INSECURE",
        "OTEL_EXPORTER_OTLP_INSECURE",
    ] {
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

/// The URL the HTTP exporter posts traces to, given the base URL of
/// `OTEL_EXPORTER_OTLP_ENDPOINT`: the specification sends traces to
/// `v1/traces` under it. The path goes after a slash the base's path already
/// ends in, or after one added when it does not, and before its query.
fn http_traces_url(base: &str) -> String {
    let (path, query) = base.split_at(base.find(['?', '#']).unwrap_or(base.len()));
    let slash = if path.ends_with('/') { "" } else { "/" };
    format!("{path}{slash}v1/traces{query}")
}

fn timeout(value: &impl Fn(&str) -> Option<String>) -> Duration {
    for name in [
        "OTEL_EXPORTER_OTLP_TRACES_TIMEOUT",
        "OTEL_EXPORTER_OTLP_TIMEOUT",
    ] {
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

/// The number of spans the batch processor's queue holds,
/// `OTEL_BSP_MAX_QUEUE_SIZE`, read like the other variables here: trimmed, and
/// a value that is not a whole number logged and ignored. The processor is
/// given this number over its own reading, which does not trim, so that the
/// spans that do not fit are counted against the size it uses.
pub(super) fn queue_size(env: impl Fn(&str) -> Option<String>) -> usize {
    span_count(
        &env,
        OTEL_BSP_MAX_QUEUE_SIZE,
        OTEL_BSP_MAX_QUEUE_SIZE_DEFAULT,
    )
}

/// The most spans one export carries, `OTEL_BSP_MAX_EXPORT_BATCH_SIZE`, read
/// as [`queue_size`]. The processor cuts it to its queue size when it reads
/// the variables, so it is given this one too: cut to its own reading of the
/// queue size, a batch could end up smaller than the queue it is given allows.
pub(super) fn batch_size(env: impl Fn(&str) -> Option<String>) -> usize {
    span_count(
        &env,
        OTEL_BSP_MAX_EXPORT_BATCH_SIZE,
        OTEL_BSP_MAX_EXPORT_BATCH_SIZE_DEFAULT,
    )
}

fn span_count(env: &impl Fn(&str) -> Option<String>, name: &str, default: usize) -> usize {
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
            "invalid OTel batch processor size, expected a whole number of spans; ignored"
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

/// `url` with its user name, password, query and fragment replaced by `***`,
/// for logs and `/config`: a collector's credentials can travel in any of them.
/// Everything up to the last `@` counts as user name and password, so one with
/// an unencoded `/`, `?` or `#` in it is hidden too, and so is the start of a
/// path with an `@` in it. When a `?` or `#` comes before that `@`, all of the
/// URL after the scheme is hidden: the `@` may be in the query or fragment.
pub(super) fn redacted(url: &str) -> String {
    let scheme = url
        .find("://")
        .filter(|&i| !url[..i].contains(['/', '?', '#', '@']))
        .map_or(0, |i| i + 3);
    let mut out = url[..scheme].to_string();
    let mut rest = &url[scheme..];
    if let Some(at) = rest.rfind('@') {
        out.push_str("***");
        if rest[..at].contains(['?', '#']) {
            return out;
        }
        rest = &rest[at..];
    }
    match rest.find(['?', '#']) {
        Some(i) => {
            out.push_str(&rest[..=i]);
            out.push_str("***");
        }
        None => out.push_str(rest),
    }
    out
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

    fn resolve(vars: &[(&str, &str)]) -> ExportSettings {
        ExportSettings::resolve(|name| {
            vars.iter()
                .find(|(n, _)| *n == name)
                .map(|(_, v)| v.to_string())
        })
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
    fn the_traces_path_goes_into_the_path_of_the_base_url() {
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
            assert_eq!(http_traces_url(base), url, "base {base}");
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
            tracing::subscriber::with_default(subscriber, ExportSettings::from_env)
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

    #[test]
    fn credentials_in_a_url_are_redacted() {
        for (url, shown) in [
            ("http://localhost:4317", "http://localhost:4317"),
            (
                "https://otlp.example.com/v1/traces",
                "https://otlp.example.com/v1/traces",
            ),
            (
                "https://user:secret@otlp.example.com/v1/traces",
                "https://***@otlp.example.com/v1/traces",
            ),
            (
                "https://otlp.example.com/otlp/v1/traces?token=secret&x=1",
                "https://otlp.example.com/otlp/v1/traces?***",
            ),
            (
                "https://u:p@otlp.example.com?token=secret",
                "https://***@otlp.example.com?***",
            ),
            ("user:secret@collector:4317", "***@collector:4317"),
            // A password with an unencoded `/`, `?` or `#` in it.
            (
                "https://user:pa/ss@collector:4318",
                "https://***@collector:4318",
            ),
            ("https://user:pa?ss@collector:4318/v1/traces", "https://***"),
            ("https://user:pa#ss@collector:4318", "https://***"),
            // An `@` in the query or fragment.
            (
                "https://collector.example.com/otlp/v1/traces?user=ops@example.com&api_key=s3cr3t",
                "https://***",
            ),
            ("https://h/p#tok@en", "https://***"),
            // No scheme, and a `://` in the query.
            (
                "user:pw@collector:4317/?u=http://x",
                "***@collector:4317/?***",
            ),
            (
                "https://otlp.example.com/v1/traces#secret",
                "https://otlp.example.com/v1/traces#***",
            ),
            // An `@` in the path hides what comes before it too.
            (
                "http://collector:4318/a@b/v1/traces",
                "http://***@b/v1/traces",
            ),
        ] {
            assert_eq!(redacted(url), shown, "{url}");
        }
    }
}
