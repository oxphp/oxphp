//! W3C Trace Context (Level 1) parser and generator.
//!
//! Implements the `traceparent` and `tracestate` headers per
//! <https://www.w3.org/TR/trace-context/>.
//!
//! Zero external dependencies beyond `getrandom` for random ID generation.

use http::HeaderMap;

/// Hex lookup table for fast byte-to-hex conversion.
const HEX_CHARS: &[u8; 16] = b"0123456789abcdef";

/// A parsed or generated W3C Trace Context.
///
/// All hex arrays store **ASCII hex characters**, not raw bytes.
/// For example, `trace_id[0]` is `b'a'`, not `0x0a`.
#[derive(Clone, Debug)]
pub struct TraceContext {
    /// 32 lowercase hex chars representing the 128-bit trace ID.
    trace_id: [u8; 32],
    /// 16 lowercase hex chars representing the 64-bit span ID (newly generated).
    span_id: [u8; 16],
    /// Incoming span-id that becomes the parent (if parsed from a header).
    parent_span_id: Option<[u8; 16]>,
    /// Only bit 0 (sampled) is used; bits 1-7 are always 0 on outgoing.
    trace_flags: u8,
    /// Passthrough tracestate header value, not parsed.
    tracestate: Option<String>,
    /// Pre-built `traceparent` header value: `"00-{trace_id}-{span_id}-{flags}"`.
    traceparent_cache: [u8; 55],
}

impl TraceContext {
    // ── Parsing ──────────────────────────────────────────────────────

    /// Parse a `traceparent` header value per W3C Trace Context Level 1.
    ///
    /// Returns `None` if the header is malformed.
    pub fn parse(header: &str) -> Option<Self> {
        let bytes = header.as_bytes();

        // Minimum length: "VV-TTTTTTTTTTTTTTTTTTTTTTTTTTTTTTTT-SSSSSSSSSSSSSSSS-FF" = 55
        if bytes.len() < 55 {
            return None;
        }

        // Version field: first 2 chars must be valid lowercase hex.
        let version = parse_hex_byte(bytes[0], bytes[1])?;

        // Version ff is explicitly invalid.
        if version == 0xff {
            return None;
        }

        // For version 00, the header must be exactly 55 chars.
        // For higher versions, we parse from fixed positions (forward-compatible).
        if version == 0x00 && bytes.len() != 55 {
            return None;
        }

        // Check dash positions: 2, 35, 52.
        if bytes[2] != b'-' || bytes[35] != b'-' || bytes[52] != b'-' {
            return None;
        }

        // Parse trace-id (positions 3..35): 32 lowercase hex chars.
        let mut trace_id = [0u8; 32];
        let trace_id_slice = &bytes[3..35];
        if !is_valid_lowercase_hex(trace_id_slice) {
            return None;
        }
        trace_id.copy_from_slice(trace_id_slice);

        // All-zero trace-id is invalid.
        if trace_id_slice.iter().all(|&b| b == b'0') {
            return None;
        }

        // Parse parent-id (positions 36..52): 16 lowercase hex chars.
        let mut parent_span_id = [0u8; 16];
        let parent_id_slice = &bytes[36..52];
        if !is_valid_lowercase_hex(parent_id_slice) {
            return None;
        }
        parent_span_id.copy_from_slice(parent_id_slice);

        // All-zero parent-id is invalid.
        if parent_id_slice.iter().all(|&b| b == b'0') {
            return None;
        }

        // Parse trace-flags (positions 53..55): 2 hex chars.
        let raw_flags = parse_hex_byte(bytes[53], bytes[54])?;

        // A higher version may add fields after the flags, each after a dash
        // (W3C Trace Context, "Versioning of traceparent").
        if bytes.len() > 55 && bytes[55] != b'-' {
            return None;
        }
        // Mask to bit 0 only on outgoing.
        let trace_flags = raw_flags & 0x01;

        // Generate a new span-id for this hop.
        let span_id = generate_span_id();

        // Build the traceparent cache.
        let traceparent_cache = build_traceparent(&trace_id, &span_id, trace_flags);

        Some(TraceContext {
            trace_id,
            span_id,
            parent_span_id: Some(parent_span_id),
            trace_flags,
            tracestate: None,
            traceparent_cache,
        })
    }

    // ── Generation ───────────────────────────────────────────────────

    /// Generate a brand-new trace context with random trace-id and span-id.
    ///
    /// The default trace-flags is `0x00` (not sampled).
    pub fn generate() -> Self {
        let trace_id = generate_trace_id();
        let span_id = generate_span_id();
        let trace_flags = 0x00;
        let traceparent_cache = build_traceparent(&trace_id, &span_id, trace_flags);

        TraceContext {
            trace_id,
            span_id,
            parent_span_id: None,
            trace_flags,
            tracestate: None,
            traceparent_cache,
        }
    }

    // ── From HTTP Headers ────────────────────────────────────────────

    /// Create a `TraceContext` from HTTP request headers.
    ///
    /// - If `traceparent` is absent, generates a new context.
    /// - If `traceparent` is invalid, generates a new context and discards `tracestate`.
    /// - If `tracestate` is present without valid `traceparent`, it is discarded (W3C requirement).
    /// - If `tracestate` is present with valid `traceparent`, it is stored as passthrough,
    ///   cut to the W3C limits by `truncate_tracestate`.
    pub fn from_headers(headers: &HeaderMap) -> Self {
        let traceparent = headers.get("traceparent").and_then(|v| v.to_str().ok());

        let mut ctx = match traceparent {
            Some(tp) => match Self::parse(tp) {
                Some(ctx) => ctx,
                None => return Self::generate(), // invalid → discard tracestate
            },
            None => return Self::generate(), // absent → discard tracestate
        };

        // Only attach tracestate if we have a valid traceparent.
        if let Some(ts) = combined_tracestate(headers) {
            ctx.tracestate = truncate_tracestate(ts);
        }

        ctx
    }

    /// Set the sampled flag (bit 0) of this hop's trace flags, which the
    /// `traceparent` this context hands on carries.
    pub fn set_sampled(&mut self, sampled: bool) {
        self.trace_flags = (self.trace_flags & !0x01) | u8::from(sampled);
        self.traceparent_cache = build_traceparent(&self.trace_id, &self.span_id, self.trace_flags);
    }

    // ── Accessors ────────────────────────────────────────────────────

    /// Returns the full `traceparent` header value (55 chars).
    pub fn traceparent(&self) -> &str {
        // SAFETY: traceparent_cache is always valid ASCII hex + dashes.
        unsafe { std::str::from_utf8_unchecked(&self.traceparent_cache) }
    }

    /// Returns the 32-char lowercase hex trace ID.
    pub fn trace_id(&self) -> &str {
        // SAFETY: trace_id is always valid ASCII hex.
        unsafe { std::str::from_utf8_unchecked(&self.trace_id) }
    }

    /// Returns the 16-char lowercase hex span ID (this hop's span).
    pub fn span_id(&self) -> &str {
        // SAFETY: span_id is always valid ASCII hex.
        unsafe { std::str::from_utf8_unchecked(&self.span_id) }
    }

    /// Returns the parent span ID (incoming span-id) if this context was parsed.
    pub fn parent_span_id(&self) -> Option<&str> {
        self.parent_span_id
            .as_ref()
            // SAFETY: parent_span_id is always valid ASCII hex when Some.
            .map(|id| unsafe { std::str::from_utf8_unchecked(id) })
    }

    /// Returns `true` if the sampled flag (bit 0) is set.
    pub fn sampled(&self) -> bool {
        self.trace_flags & 0x01 != 0
    }

    /// Returns the passthrough tracestate header value, if any.
    pub fn tracestate(&self) -> Option<&str> {
        self.tracestate.as_deref()
    }

    /// Returns the trace-flags as a 2-char hex string (e.g., `"01"` or `"00"`).
    pub fn trace_flags_hex(&self) -> &str {
        // The last 2 bytes of the traceparent cache are the flags hex.
        unsafe { std::str::from_utf8_unchecked(&self.traceparent_cache[53..55]) }
    }

    /// Returns a derived request ID: `{trace_id[0:16]}-{span_id[0:8]}` (25 chars).
    pub fn derived_request_id(&self) -> String {
        let mut s = String::with_capacity(25);
        s.push_str(unsafe { std::str::from_utf8_unchecked(&self.trace_id[0..16]) });
        s.push('-');
        s.push_str(unsafe { std::str::from_utf8_unchecked(&self.span_id[0..8]) });
        s
    }
}

/// Decides whether a request is sampled, once, when its trace context is
/// created. The decision becomes the context's sampled flag, so the
/// `traceparent` handed to PHP, to the response and to downstream services
/// says what was decided.
pub trait HeadSampler: Send + Sync {
    /// `ctx` has not been decided yet: its flags are the incoming parent's
    /// when a valid `traceparent` came in.
    fn sampled(&self, ctx: &TraceContext) -> bool;
}

/// Keys of the request metadata entries the trace context handler writes,
/// with trace context on.
pub mod metadata {
    /// The `traceparent` this hop hands on, sampled flag included.
    pub const TRACEPARENT: &str = "traceparent";
    pub const TRACE_ID: &str = "trace_id";
    /// This hop's span ID.
    pub const SPAN_ID: &str = "span_id";
    /// The incoming parent's span ID; empty for a new trace.
    pub const PARENT_SPAN_ID: &str = "parent_span_id";
    /// This hop's trace flags as two hex digits.
    pub const TRACE_FLAGS: &str = "trace_flags";
    /// Present only when a `tracestate` came in with a valid `traceparent`.
    pub const TRACESTATE: &str = "tracestate";
}

/// Whether trace flags written as two hex digits, as under
/// [`metadata::TRACE_FLAGS`] or at the end of a `traceparent`, have the
/// sampled bit set. `None` when they are not two hex digits.
pub fn flags_sampled(flags: &str) -> Option<bool> {
    match flags.as_bytes() {
        [hi, lo] => parse_hex_byte(*hi, *lo).map(|flags| flags & 0x01 != 0),
        _ => None,
    }
}

/// Whether the flags at the end of a `traceparent` the server built have the
/// sampled bit set; false for an empty one, as with trace context off.
pub fn traceparent_sampled(traceparent: &str) -> bool {
    traceparent
        .rsplit('-')
        .next()
        .and_then(flags_sampled)
        .unwrap_or(false)
}

// ── Helper Functions ─────────────────────────────────────────────────

/// Every `tracestate` field line combined into one list, in the order they
/// arrived (W3C Trace Context §3.3.1.1). `None` when none came in, or when
/// one is not text: the others alone are not the list that was sent.
fn combined_tracestate(headers: &HeaderMap) -> Option<String> {
    let mut combined: Option<String> = None;
    for line in headers.get_all("tracestate") {
        let line = line.to_str().ok()?.trim();
        if line.is_empty() {
            continue;
        }
        match &mut combined {
            Some(list) => {
                list.push(',');
                list.push_str(line);
            }
            None => combined = Some(line.to_string()),
        }
    }
    combined
}

/// Generate a 128-bit random trace ID as 32 lowercase hex chars.
fn generate_trace_id() -> [u8; 32] {
    let mut raw = [0u8; 16];
    getrandom::fill(&mut raw).expect("getrandom failed");
    hex_encode_16(&raw)
}

/// Generate a 64-bit random span ID as 16 lowercase hex chars.
fn generate_span_id() -> [u8; 16] {
    let mut raw = [0u8; 8];
    getrandom::fill(&mut raw).expect("getrandom failed");
    hex_encode_8(&raw)
}

/// Encode 16 raw bytes into 32 lowercase hex ASCII bytes.
fn hex_encode_16(raw: &[u8; 16]) -> [u8; 32] {
    let mut out = [0u8; 32];
    for (i, &byte) in raw.iter().enumerate() {
        out[i * 2] = HEX_CHARS[(byte >> 4) as usize];
        out[i * 2 + 1] = HEX_CHARS[(byte & 0x0f) as usize];
    }
    out
}

/// Encode 8 raw bytes into 16 lowercase hex ASCII bytes.
fn hex_encode_8(raw: &[u8; 8]) -> [u8; 16] {
    let mut out = [0u8; 16];
    for (i, &byte) in raw.iter().enumerate() {
        out[i * 2] = HEX_CHARS[(byte >> 4) as usize];
        out[i * 2 + 1] = HEX_CHARS[(byte & 0x0f) as usize];
    }
    out
}

/// Build the 55-byte traceparent cache: `"00-{trace_id}-{span_id}-{flags}"`.
fn build_traceparent(trace_id: &[u8; 32], span_id: &[u8; 16], flags: u8) -> [u8; 55] {
    let mut buf = [0u8; 55];
    // Version "00"
    buf[0] = b'0';
    buf[1] = b'0';
    buf[2] = b'-';
    // Trace ID (32 chars)
    buf[3..35].copy_from_slice(trace_id);
    buf[35] = b'-';
    // Span ID (16 chars)
    buf[36..52].copy_from_slice(span_id);
    buf[52] = b'-';
    // Flags (2 hex chars)
    buf[53] = HEX_CHARS[(flags >> 4) as usize];
    buf[54] = HEX_CHARS[(flags & 0x0f) as usize];
    buf
}

/// Check if all bytes in the slice are valid lowercase hex (`[0-9a-f]`).
fn is_valid_lowercase_hex(bytes: &[u8]) -> bool {
    bytes
        .iter()
        .all(|&b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
}

/// Parse two hex ASCII chars into a byte. Returns `None` if either char is not
/// valid lowercase hex.
fn parse_hex_byte(hi: u8, lo: u8) -> Option<u8> {
    let high = hex_digit_value(hi)?;
    let low = hex_digit_value(lo)?;
    Some((high << 4) | low)
}

/// Convert a single lowercase hex ASCII char to its numeric value.
fn hex_digit_value(c: u8) -> Option<u8> {
    match c {
        b'0'..=b'9' => Some(c - b'0'),
        b'a'..=b'f' => Some(c - b'a' + 10),
        _ => None,
    }
}

/// Cut a `tracestate` value to what W3C Trace Context lets a vendor hand on:
/// at most 32 list members in at most 512 chars. A value within both is kept
/// as it came. Any other loses its empty members and those over 128 chars,
/// then members from the right until the rest fits; `None` when nothing is
/// left.
///
/// Dropping members from the right until the rest fits keeps the longest
/// prefix that fits, so this stops at the first member that does not: one
/// pass, however many members the header carries.
fn truncate_tracestate(ts: String) -> Option<String> {
    // 31 commas separate 32 members.
    if ts.len() <= 512 && ts.bytes().filter(|&b| b == b',').count() < 32 {
        return Some(ts);
    }

    let mut kept = String::with_capacity(512);
    // Every member before the first that does not fit is kept, so the index
    // counts the kept ones.
    let fitting = ts
        .split(',')
        .map(str::trim)
        .filter(|e| !e.is_empty() && e.len() <= 128);
    for (index, entry) in fitting.take(32).enumerate() {
        let comma = usize::from(index > 0);
        if kept.len() + comma + entry.len() > 512 {
            break;
        }
        if comma == 1 {
            kept.push(',');
        }
        kept.push_str(entry);
    }
    (!kept.is_empty()).then_some(kept)
}

// ── Tests ────────────────────────────────────────────────────────────

#[cfg(test)]
mod tests {
    use super::*;
    use http::HeaderMap;
    use http::HeaderValue;

    const VALID_TRACEPARENT: &str = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";

    #[test]
    fn test_parse_valid_v00() {
        let ctx = TraceContext::parse(VALID_TRACEPARENT).expect("should parse");
        assert_eq!(ctx.trace_id(), "4bf92f3577b34da6a3ce929d0e0e4736");
        assert_eq!(ctx.parent_span_id(), Some("00f067aa0ba902b7"));
        assert!(ctx.sampled());
        assert_eq!(ctx.trace_flags, 0x01);
        // span_id should be newly generated, not equal to the incoming one.
        assert_ne!(ctx.span_id(), "00f067aa0ba902b7");
        assert_eq!(ctx.span_id().len(), 16);
    }

    #[test]
    fn test_parse_rejects_all_zero_trace_id() {
        let header = "00-00000000000000000000000000000000-00f067aa0ba902b7-01";
        assert!(TraceContext::parse(header).is_none());
    }

    #[test]
    fn test_parse_rejects_all_zero_span_id() {
        let header = "00-4bf92f3577b34da6a3ce929d0e0e4736-0000000000000000-01";
        assert!(TraceContext::parse(header).is_none());
    }

    #[test]
    fn test_parse_rejects_uppercase_hex() {
        // Uppercase in trace-id.
        let header = "00-4BF92F3577B34DA6A3CE929D0E0E4736-00f067aa0ba902b7-01";
        assert!(TraceContext::parse(header).is_none());

        // Uppercase in parent-id.
        let header = "00-4bf92f3577b34da6a3ce929d0e0e4736-00F067AA0BA902B7-01";
        assert!(TraceContext::parse(header).is_none());
    }

    #[test]
    fn test_parse_rejects_version_ff() {
        let header = "ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
        assert!(TraceContext::parse(header).is_none());
    }

    #[test]
    fn test_parse_masks_trace_flags() {
        // flags = 0xff → should be masked to 0x01.
        let header = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-ff";
        let ctx = TraceContext::parse(header).expect("should parse");
        assert_eq!(ctx.trace_flags, 0x01);
        assert!(ctx.sampled());
        // Outgoing traceparent should show "01", not "ff".
        assert!(ctx.traceparent().ends_with("-01"));
    }

    #[test]
    fn test_parse_forward_compat_higher_version() {
        // Version 01 with extra trailing data (>55 chars) should be accepted.
        let header = "01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01-some-future-field";
        let ctx = TraceContext::parse(header).expect("should parse future version");
        assert_eq!(ctx.trace_id(), "4bf92f3577b34da6a3ce929d0e0e4736");
        assert!(ctx.sampled());
    }

    /// W3C Trace Context, "Versioning of traceparent": in a higher version
    /// the flags end the header or are followed by a dash.
    #[test]
    fn a_higher_version_with_more_after_its_flags_than_a_field_is_rejected() {
        let header = "01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01x";
        assert!(TraceContext::parse(header).is_none());
    }

    /// The fields of a `traceparent` read as W3C Trace Context reads them,
    /// "Versioning of traceparent" included: trace ID, parent ID and the
    /// sampled bit.
    fn parse_by_the_spec(header: &str) -> Option<(String, String, bool)> {
        let lower_hex = |s: &&str| s.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'));
        let not_zero = |s: &&str| s.bytes().any(|b| b != b'0');
        let field = |from: usize, to: usize| header.get(from..to).filter(lower_hex);
        let dash_at = |at: usize| header.get(at..at + 1) == Some("-");

        if header.len() < 55 || !dash_at(2) {
            return None;
        }
        let version = field(0, 2)?;
        if version == "ff" || (version == "00" && header.len() != 55) {
            return None;
        }
        let trace_id = field(3, 35).filter(not_zero)?;
        let parent_id = field(36, 52).filter(not_zero)?;
        let flags = u8::from_str_radix(field(53, 55)?, 16).ok()?;
        if !dash_at(35) || !dash_at(52) || (header.len() > 55 && !dash_at(55)) {
            return None;
        }
        Some((trace_id.to_owned(), parent_id.to_owned(), flags & 1 == 1))
    }

    /// `len` hex digits: lowercase, uppercase, all zero, or one short.
    fn hex_field(len: usize) -> impl proptest::strategy::Strategy<Value = String> {
        use proptest::prelude::*;
        let digits = move |n: usize, upper: bool| {
            proptest::collection::vec(0u8..16, n).prop_map(move |d| {
                let s: String = d.iter().map(|&v| HEX_CHARS[v as usize] as char).collect();
                if upper {
                    s.to_ascii_uppercase()
                } else {
                    s
                }
            })
        };
        prop_oneof![
            4 => digits(len, false),
            1 => digits(len, true),
            1 => Just("0".repeat(len)),
            1 => digits(len - 1, false),
        ]
    }

    /// A `traceparent` built from its grammar, with the deviations a header
    /// can carry around each field.
    fn traceparent_header() -> impl proptest::strategy::Strategy<Value = String> {
        use proptest::prelude::*;
        let version = prop_oneof![
            Just("00"),
            Just("01"),
            Just("fe"),
            Just("ff"),
            Just("0A"),
            Just("g0")
        ];
        let dash = || prop_oneof![8 => Just("-"), 1 => Just("_")];
        let tail = prop_oneof![
            Just(""),
            Just("-"),
            Just("-x"),
            Just("x"),
            Just("-future-field")
        ];
        (
            version,
            dash(),
            hex_field(32),
            dash(),
            hex_field(16),
            dash(),
            hex_field(2),
            tail,
        )
            .prop_map(|(v, d1, trace, d2, parent, d3, flags, tail)| {
                format!("{v}{d1}{trace}{d2}{parent}{d3}{flags}{tail}")
            })
    }

    proptest::proptest! {
        #[test]
        fn prop_a_traceparent_is_read_as_the_spec_reads_it(header in traceparent_header()) {
            let ours = TraceContext::parse(&header).map(|ctx| {
                (
                    ctx.trace_id().to_owned(),
                    ctx.parent_span_id().unwrap().to_owned(),
                    ctx.sampled(),
                )
            });
            proptest::prop_assert_eq!(ours, parse_by_the_spec(&header));
        }
    }

    #[test]
    fn test_parse_rejects_short_header() {
        assert!(TraceContext::parse("00-abcd-ef01-00").is_none());
        assert!(TraceContext::parse("").is_none());
        assert!(TraceContext::parse("00").is_none());
    }

    #[test]
    fn test_parse_unsampled() {
        let header = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-00";
        let ctx = TraceContext::parse(header).expect("should parse");
        assert!(!ctx.sampled());
        assert_eq!(ctx.trace_flags_hex(), "00");
    }

    #[test]
    fn test_generate_produces_valid_context() {
        let ctx = TraceContext::generate();
        assert_eq!(ctx.trace_id().len(), 32);
        assert_eq!(ctx.span_id().len(), 16);
        assert!(ctx.parent_span_id().is_none());
        assert!(!ctx.sampled());
        assert_eq!(ctx.trace_flags_hex(), "00");
        assert!(ctx.tracestate().is_none());

        // Verify all chars are valid lowercase hex.
        assert!(ctx
            .trace_id()
            .chars()
            .all(|c| c.is_ascii_hexdigit() && !c.is_ascii_uppercase()));
        assert!(ctx
            .span_id()
            .chars()
            .all(|c| c.is_ascii_hexdigit() && !c.is_ascii_uppercase()));
    }

    #[test]
    fn test_generate_unique_ids() {
        let a = TraceContext::generate();
        let b = TraceContext::generate();
        assert_ne!(a.trace_id(), b.trace_id());
        assert_ne!(a.span_id(), b.span_id());
    }

    #[test]
    fn test_traceparent_format() {
        let ctx = TraceContext::parse(VALID_TRACEPARENT).expect("should parse");
        let tp = ctx.traceparent();
        assert_eq!(tp.len(), 55);
        assert!(tp.starts_with("00-"));
        // trace-id should be carried forward.
        assert!(tp.contains("4bf92f3577b34da6a3ce929d0e0e4736"));
        // Should end with the masked flags.
        assert!(tp.ends_with("-01"));

        // Verify the format: "VV-TTTT...TTTT-SSSS...SSSS-FF"
        let parts: Vec<&str> = tp.split('-').collect();
        assert_eq!(parts.len(), 4);
        assert_eq!(parts[0].len(), 2); // version
        assert_eq!(parts[1].len(), 32); // trace-id
        assert_eq!(parts[2].len(), 16); // span-id
        assert_eq!(parts[3].len(), 2); // flags
    }

    #[test]
    fn test_derived_request_id_format() {
        let ctx = TraceContext::parse(VALID_TRACEPARENT).expect("should parse");
        let rid = ctx.derived_request_id();
        assert_eq!(rid.len(), 25);
        // First 16 chars of trace-id + "-" + first 8 chars of span-id.
        assert!(rid.starts_with("4bf92f3577b34da6"));
        assert_eq!(rid.chars().nth(16), Some('-'));
    }

    #[test]
    fn test_from_headers_no_traceparent() {
        let headers = HeaderMap::new();
        let ctx = TraceContext::from_headers(&headers);
        // Should generate a new context.
        assert_eq!(ctx.trace_id().len(), 32);
        assert!(ctx.parent_span_id().is_none());
        assert!(ctx.tracestate().is_none());
    }

    #[test]
    fn test_from_headers_with_traceparent() {
        let mut headers = HeaderMap::new();
        headers.insert("traceparent", HeaderValue::from_static(VALID_TRACEPARENT));
        let ctx = TraceContext::from_headers(&headers);
        assert_eq!(ctx.trace_id(), "4bf92f3577b34da6a3ce929d0e0e4736");
        assert_eq!(ctx.parent_span_id(), Some("00f067aa0ba902b7"));
        assert!(ctx.sampled());
    }

    #[test]
    fn test_from_headers_with_tracestate() {
        let mut headers = HeaderMap::new();
        headers.insert("traceparent", HeaderValue::from_static(VALID_TRACEPARENT));
        headers.insert(
            "tracestate",
            HeaderValue::from_static("vendor1=value1,vendor2=value2"),
        );
        let ctx = TraceContext::from_headers(&headers);
        assert_eq!(ctx.tracestate(), Some("vendor1=value1,vendor2=value2"));
    }

    /// W3C Trace Context §3.3.1.1: several `tracestate` header fields are
    /// combined into one, in the order they arrived.
    #[test]
    fn tracestate_on_several_lines_is_one_list_in_their_order() {
        let mut headers = HeaderMap::new();
        headers.insert("traceparent", HeaderValue::from_static(VALID_TRACEPARENT));
        headers.append("tracestate", HeaderValue::from_static("a=1"));
        headers.append("tracestate", HeaderValue::from_static(""));
        headers.append("tracestate", HeaderValue::from_static("b=2,c=3"));
        let ctx = TraceContext::from_headers(&headers);
        assert_eq!(ctx.tracestate(), Some("a=1,b=2,c=3"));
    }

    /// A line that is not text cannot be combined, and passing the others on
    /// alone would pass on a list that is not the one that arrived.
    #[test]
    fn a_tracestate_line_that_is_not_text_drops_the_whole_list() {
        let mut headers = HeaderMap::new();
        headers.insert("traceparent", HeaderValue::from_static(VALID_TRACEPARENT));
        headers.append("tracestate", HeaderValue::from_static("a=1"));
        headers.append("tracestate", HeaderValue::from_bytes(b"b=\xff").unwrap());
        let ctx = TraceContext::from_headers(&headers);
        assert_eq!(ctx.tracestate(), None);
    }

    #[test]
    fn setting_the_sampled_flag_changes_the_traceparent_handed_on() {
        let mut ctx = TraceContext::parse(VALID_TRACEPARENT).unwrap();
        let span_id = ctx.span_id().to_string();

        ctx.set_sampled(false);
        assert!(!ctx.sampled());
        assert_eq!(ctx.trace_flags_hex(), "00");
        assert_eq!(
            ctx.traceparent(),
            format!("00-4bf92f3577b34da6a3ce929d0e0e4736-{span_id}-00")
        );

        ctx.set_sampled(true);
        assert!(ctx.sampled());
        assert_eq!(
            ctx.traceparent(),
            format!("00-4bf92f3577b34da6a3ce929d0e0e4736-{span_id}-01")
        );
    }

    #[test]
    fn flags_sampled_reads_bit_zero_of_two_hex_digits() {
        assert_eq!(flags_sampled("01"), Some(true));
        assert_eq!(flags_sampled("03"), Some(true));
        assert_eq!(flags_sampled("00"), Some(false));
        assert_eq!(flags_sampled("02"), Some(false));
        assert_eq!(flags_sampled("1"), None);
        assert_eq!(flags_sampled("0g"), None);
        assert_eq!(flags_sampled(""), None);
    }

    #[test]
    fn traceparent_sampled_reads_the_flags_at_its_end() {
        assert!(traceparent_sampled(VALID_TRACEPARENT));
        assert!(!traceparent_sampled(
            "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-00"
        ));
        assert!(!traceparent_sampled(""));
        assert!(!traceparent_sampled(
            "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-1"
        ));
    }

    #[test]
    fn test_from_headers_tracestate_without_traceparent_discarded() {
        let mut headers = HeaderMap::new();
        headers.insert("tracestate", HeaderValue::from_static("vendor1=value1"));
        let ctx = TraceContext::from_headers(&headers);
        // tracestate without traceparent should be discarded.
        assert!(ctx.tracestate().is_none());
        assert!(ctx.parent_span_id().is_none());
    }

    #[test]
    fn test_from_headers_invalid_traceparent_discards_tracestate() {
        let mut headers = HeaderMap::new();
        headers.insert("traceparent", HeaderValue::from_static("invalid-header"));
        headers.insert("tracestate", HeaderValue::from_static("vendor1=value1"));
        let ctx = TraceContext::from_headers(&headers);
        // Invalid traceparent → generate new context, discard tracestate.
        assert!(ctx.tracestate().is_none());
        assert!(ctx.parent_span_id().is_none());
    }

    #[test]
    fn test_tracestate_truncation() {
        // Create a tracestate > 512 chars with multiple entries.
        let long_entry = format!("vendor1={}", "x".repeat(200));
        let entries: Vec<String> = (0..5)
            .map(|i| format!("v{}={}", i, "a".repeat(100)))
            .collect();
        let ts = format!("{},{}", long_entry, entries.join(","));
        assert!(ts.len() > 512);

        let result = truncate_tracestate(ts).unwrap();
        assert!(result.len() <= 512);
    }

    #[test]
    fn test_tracestate_removes_long_entries_first() {
        // Entry > 128 chars should be removed first.
        let long_entry = format!("long={}", "x".repeat(200));
        let short_entries: Vec<String> = (0..3).map(|i| format!("v{}=val{}", i, i)).collect();
        let ts = format!("{},{}", long_entry, short_entries.join(","));

        if ts.len() > 512 {
            let result = truncate_tracestate(ts).unwrap();
            // The long entry should not be in the result.
            assert!(!result.contains("long="));
        }
    }

    /// The rule the one-pass truncation must agree with, as its doc states it:
    /// a list of at most 32 members and 512 chars is kept as it came; any
    /// other loses its empty members and those over 128 chars, then members
    /// from the right until at most 32 are left and they fit in 512 chars.
    fn truncate_by_popping(ts: &str) -> Option<String> {
        if ts.len() <= 512 && ts.matches(',').count() < 32 {
            return Some(ts.to_owned());
        }
        let mut kept: Vec<&str> = ts
            .split(',')
            .map(str::trim)
            .filter(|e| !e.is_empty() && e.len() <= 128)
            .collect();
        while kept.len() > 32
            || (!kept.is_empty()
                && kept.iter().map(|e| e.len()).sum::<usize>() + kept.len() - 1 > 512)
        {
            kept.pop();
        }
        (!kept.is_empty()).then(|| kept.join(","))
    }

    /// One `tracestate` list member, sized around the limits: empty, short,
    /// either side of 128 chars and over 512, with whitespace around it.
    fn tracestate_member() -> impl proptest::strategy::Strategy<Value = String> {
        use proptest::prelude::*;
        (
            prop_oneof![Just(0usize), 1usize..20, 120usize..=136, 300usize..=520],
            prop_oneof![Just(""), Just(" "), Just("\t ")],
            prop_oneof![Just(""), Just(" ")],
        )
            .prop_map(|(len, before, after)| {
                let member = match len {
                    0 => String::new(),
                    1 => "k".to_owned(),
                    n => format!("k={}", "v".repeat(n - 2)),
                };
                format!("{before}{member}{after}")
            })
    }

    proptest::proptest! {
        #[test]
        fn prop_truncation_keeps_what_dropping_from_the_right_keeps(
            members in proptest::collection::vec(tracestate_member(), 0..80),
        ) {
            let ts = members.join(",");
            proptest::prop_assert_eq!(truncate_tracestate(ts.clone()), truncate_by_popping(&ts));
        }
    }

    /// A value that fits is kept as it came, a member over 128 chars included.
    #[test]
    fn a_tracestate_of_exactly_512_chars_is_kept_whole() {
        let ts = format!("long={},b=1", "x".repeat(503));
        assert_eq!(ts.len(), 512);
        assert_eq!(truncate_tracestate(ts.clone()), Some(ts));
    }

    /// A list of a few hundred thousand empty members, as one HTTP/1 header
    /// line can carry, is read in one pass and leaves nothing to hand on.
    #[test]
    fn a_tracestate_of_400k_empty_members_is_dropped() {
        assert_eq!(tracestate_handed_on(&",".repeat(400_000)), None);
    }

    /// The `tracestate` a request that came with `value` hands on.
    fn tracestate_handed_on(value: &str) -> Option<String> {
        let mut headers = HeaderMap::new();
        headers.insert("traceparent", HeaderValue::from_static(VALID_TRACEPARENT));
        headers.insert("tracestate", HeaderValue::from_str(value).unwrap());
        TraceContext::from_headers(&headers)
            .tracestate()
            .map(str::to_owned)
    }

    /// W3C Trace Context, "tracestate Header Field Values": a list has at
    /// most 32 members; the ones past the 32nd are dropped from the right.
    #[test]
    fn a_tracestate_of_more_than_32_members_keeps_the_first_32() {
        let members: Vec<String> = (0..40).map(|i| format!("k{i}=v")).collect();
        for count in [33, 40] {
            assert_eq!(
                tracestate_handed_on(&members[..count].join(",")),
                Some(members[..32].join(",")),
                "{count} members"
            );
        }
        assert_eq!(
            tracestate_handed_on(&members[..32].join(",")),
            Some(members[..32].join(","))
        );
    }

    /// Empty members count among the 32 a list may have, and carry nothing,
    /// so a list cut down loses them first.
    #[test]
    fn a_list_cut_down_loses_its_empty_members() {
        let value = format!("a=1,{}b=2", ",".repeat(40));
        assert_eq!(tracestate_handed_on(&value), Some("a=1,b=2".to_owned()));
    }

    #[test]
    fn test_parse_rejects_missing_dashes() {
        let header = "00X4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
        assert!(TraceContext::parse(header).is_none());
    }

    #[test]
    fn test_parse_v00_rejects_extra_chars() {
        // Version 00 must be exactly 55 chars.
        let header = "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01-extra";
        assert!(TraceContext::parse(header).is_none());
    }

    #[test]
    fn test_clone() {
        let mut headers = HeaderMap::new();
        headers.insert("traceparent", HeaderValue::from_static(VALID_TRACEPARENT));
        headers.insert("tracestate", HeaderValue::from_static("vendor1=value1"));
        let ctx = TraceContext::from_headers(&headers);
        let cloned = ctx.clone();
        assert_eq!(ctx.trace_id(), cloned.trace_id());
        assert_eq!(ctx.span_id(), cloned.span_id());
        assert_eq!(ctx.tracestate(), cloned.tracestate());
    }
}
