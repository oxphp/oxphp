//! The resource every span and metric this process exports carries.

use std::fmt::Write as _;

use opentelemetry::KeyValue;
use opentelemetry_sdk::resource::TelemetryResourceDetector;
use opentelemetry_sdk::Resource;

use super::settings::percent_decoded;

/// The resource of the spans and metric this process exports, read from `env`. Each
/// layer goes over the one before: the SDK's `telemetry.sdk.*`; then
/// `service.name` `oxphp`, a `service.instance.id` drawn for this process and
/// the PHP runtime, `php_version` when known; then `OTEL_RESOURCE_ATTRIBUTES`;
/// then `OTEL_SERVICE_NAME` and `OTEL_SERVICE_VERSION` when not empty.
///
/// Built from an empty resource: `Resource::builder()` adds the SDK's own
/// reading of `OTEL_RESOURCE_ATTRIBUTES`, which decodes nothing and skips a
/// pair without `=` while keeping the rest of the list (`opentelemetry_sdk`
/// 0.33, `resource/env.rs`).
pub(super) fn build(env: impl Fn(&str) -> Option<String>, php_version: Option<&str>) -> Resource {
    let mut builder = Resource::builder_empty()
        .with_detector(Box::new(TelemetryResourceDetector))
        .with_attributes([
            KeyValue::new("service.name", "oxphp"),
            KeyValue::new("service.instance.id", random_uuid()),
            KeyValue::new("process.runtime.name", "php"),
        ]);
    if let Some(version) = php_version {
        builder =
            builder.with_attribute(KeyValue::new("process.runtime.version", version.to_owned()));
    }
    if let Some(list) = env("OTEL_RESOURCE_ATTRIBUTES") {
        match parse_attributes(&list) {
            Ok(attributes) => builder = builder.with_attributes(attributes),
            Err(reason) => tracing::error!(
                plugin = "otel",
                env = "OTEL_RESOURCE_ATTRIBUTES",
                reason,
                "resource attributes are not key=value pairs with percent-encoded keys and values; all of them ignored"
            ),
        }
    }
    for (name, key) in [
        ("OTEL_SERVICE_NAME", "service.name"),
        ("OTEL_SERVICE_VERSION", "service.version"),
    ] {
        if let Some(value) = env(name).filter(|v| !v.is_empty()) {
            builder = builder.with_attribute(KeyValue::new(key, value));
        }
    }
    builder.build()
}

/// `OTEL_RESOURCE_ATTRIBUTES` as the OTel resource SDK specification reads
/// it: `key=value` pairs separated by commas, keys and values trimmed and
/// percent-decoded. A blank pair is skipped; any other error fails the whole
/// list, as the specification asks. A value may hold an `=` as it is, which a
/// base64 value ends in.
fn parse_attributes(list: &str) -> Result<Vec<KeyValue>, &'static str> {
    let mut attributes = Vec::new();
    for pair in list.split(',').map(str::trim).filter(|p| !p.is_empty()) {
        let (key, value) = pair.split_once('=').ok_or("a pair without '='")?;
        let key = percent_decoded(key.trim()).ok_or("a key that does not decode")?;
        if key.is_empty() {
            return Err("a pair without a key");
        }
        let value = percent_decoded(value.trim()).ok_or("a value that does not decode")?;
        attributes.push(KeyValue::new(key, value));
    }
    Ok(attributes)
}

/// A random UUID, version 4 and variant `10` (RFC 9562), as the semantic
/// conventions recommend for `service.instance.id`.
fn random_uuid() -> String {
    let mut bytes = [0u8; 16];
    getrandom::fill(&mut bytes).expect("getrandom failed");
    bytes[6] = (bytes[6] & 0x0f) | 0x40;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
    let mut id = String::with_capacity(36);
    for (at, byte) in bytes.iter().enumerate() {
        if matches!(at, 4 | 6 | 8 | 10) {
            id.push('-');
        }
        let _ = write!(id, "{byte:02x}");
    }
    id
}
