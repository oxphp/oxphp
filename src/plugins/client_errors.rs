//! What the HTTP clients of the plugins log about an export that failed.

use std::fmt::Write as _;

/// `error` and every error under it, joined with `: `. A client error's own
/// message often says only what failed, such as `error sending request`, and
/// leaves why to the errors under it.
pub(crate) fn error_chain(error: &(dyn std::error::Error + 'static)) -> String {
    let mut out = error.to_string();
    let mut source = error.source();
    while let Some(cause) = source {
        let _ = write!(out, ": {cause}");
        source = cause.source();
    }
    out
}

/// `url` with its user name, password, query and fragment replaced by `***`,
/// for logs and `/config`: the credentials of a collector or receiver can travel
/// in any of them.
/// Everything up to the last `@` counts as user name and password, so one with
/// an unencoded `/`, `?` or `#` in it is hidden too, and so is the start of a
/// path with an `@` in it. When a `?` or `#` comes before that `@`, all of the
/// URL after the scheme is hidden: the `@` may be in the query or fragment.
pub(crate) fn redacted(url: &str) -> String {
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

/// `error` with its URL shown as [`redacted`] shows it: reqwest names the URL
/// in its error, and that is logged. A shown URL that no longer parses,
/// such as one left with no host, becomes the scheme alone.
pub(crate) fn without_credentials(mut error: reqwest::Error) -> reqwest::Error {
    if let Some(url) = error.url_mut() {
        let shown = reqwest::Url::parse(&redacted(url.as_str()))
            .or_else(|_| reqwest::Url::parse(&format!("{}://***", url.scheme())));
        if let Ok(shown) = shown {
            *url = shown;
        }
    }
    error
}

#[cfg(test)]
mod tests {
    use super::*;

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
