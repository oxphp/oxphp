//! Where a request was addressed: the scheme, host and port the client used,
//! as a trusted proxy forwards them, else as they reached this server.
//! `$_SERVER`, the request object and the root span of a trace read them here,
//! so the three agree.

use http::{HeaderValue, Uri, Version};

/// Metadata keys the trusted-proxy handler files a proxy's forwarded values
/// under.
pub mod metadata {
    /// The scheme the client spoke to the proxy, as the proxy wrote it.
    pub const FORWARDED_PROTO: &str = "forwarded_proto";
    /// The host the client asked the proxy for, its port included when it had
    /// one.
    pub const FORWARDED_HOST: &str = "forwarded_host";
    /// The port the proxy took the request on: a number from 1 to 65535, as
    /// `u16::from_str` reads it, so `+80` too.
    pub const FORWARDED_PORT: &str = "forwarded_port";
}

/// What a trusted proxy forwarded about where the client addressed it.
#[derive(Debug, Clone, Copy, Default)]
pub struct Forwarded<'a> {
    pub proto: Option<&'a str>,
    pub host: Option<&'a str>,
    pub port: Option<u16>,
}

impl<'a> Forwarded<'a> {
    /// The forwarded values filed under [`metadata`] keys, `get` reading them.
    pub fn from_metadata(get: impl Fn(&str) -> Option<&'a str>) -> Self {
        Self {
            proto: get(metadata::FORWARDED_PROTO),
            host: get(metadata::FORWARDED_HOST),
            port: get(metadata::FORWARDED_PORT).and_then(|port| port.parse().ok()),
        }
    }
}

/// Where a request was addressed.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Origin<'a> {
    /// Whether the client spoke HTTPS.
    pub secure: bool,
    /// The host's name, an IPv6 literal in its brackets; `None` when the
    /// request named none.
    pub host: Option<&'a str>,
    /// The port: a forwarded one, else the host's, else the scheme's default.
    pub port: u16,
}

impl Origin<'_> {
    pub fn scheme(&self) -> &'static str {
        if self.secure {
            "https"
        } else {
            "http"
        }
    }
}

/// Where a request was addressed: a trusted proxy's word on each part, else
/// `host` and whether the connection is TLS. A forwarded scheme other than
/// `https`, in any case, is plain HTTP.
pub fn resolve<'a>(forwarded: Forwarded<'a>, host: Option<&'a str>, is_tls: bool) -> Origin<'a> {
    let secure = forwarded
        .proto
        .map_or(is_tls, |proto| proto.eq_ignore_ascii_case("https"));
    let (host, port) = forwarded.host.or(host).map_or((None, None), |host| {
        let (name, port) = parse_host(host);
        (Some(name), port)
    });
    Origin {
        secure,
        host,
        port: forwarded
            .port
            .or(port)
            .unwrap_or(if secure { 443 } else { 80 }),
    }
}

/// The host a request names as it reached this server: the authority of its
/// target where that stands in for `Host`, else `Host`. A `Host` that is not
/// text counts as none.
pub fn host<'a>(uri: &'a Uri, version: Version, host: Option<&'a HeaderValue>) -> Option<&'a str> {
    target_authority(uri, version).or_else(|| host.and_then(|value| value.to_str().ok()))
}

/// The authority of a request target that takes the place of `Host`, less
/// the userinfo before an `@`: an HTTP/2 `:authority` (RFC 9113 section
/// 8.3.1), or the authority of an HTTP/1.x absolute-form target (RFC 9112
/// section 3.2.2). `None` for any other target.
pub fn target_authority(uri: &Uri, version: Version) -> Option<&str> {
    let authority = uri.authority()?;
    if version != Version::HTTP_2 && uri.scheme().is_none() {
        return None;
    }
    let authority = authority.as_str();
    Some(
        authority
            .rsplit_once('@')
            .map_or(authority, |(_, host)| host),
    )
}

/// Split a host as `Host` carries it into the name and the port, an IPv6
/// literal keeping its brackets (RFC 3986 section 3.2.2). A port that is empty
/// or not a number up to 65535 in digits is `None`, the scheme's default: RFC
/// 9110 section 4.2.3 reads an empty one that way.
pub fn parse_host(host: &str) -> (&str, Option<u16>) {
    let split = if host.starts_with('[') {
        host.find(']')
            .and_then(|end| Some((&host[..=end], host[end + 1..].strip_prefix(':')?)))
    } else {
        host.rsplit_once(':')
    };
    match split {
        Some((name, port)) => {
            // `parse` takes a leading `+`, which RFC 3986 section 3.2.3 does not.
            let digits = port.bytes().all(|b| b.is_ascii_digit());
            (name, port.parse().ok().filter(|_| digits))
        }
        None => (host, None),
    }
}

/// The HTTP version as the request object's `httpProtocolVersion()` and the
/// OTel attribute `network.protocol.version` give it: `1.1`, `2`.
pub fn protocol_version(version: Version) -> &'static str {
    match version {
        Version::HTTP_09 => "0.9",
        Version::HTTP_10 => "1.0",
        Version::HTTP_2 => "2",
        Version::HTTP_3 => "3",
        _ => "1.1",
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parse_host_ipv6_bare() {
        assert_eq!(parse_host("[::1]"), ("[::1]", None));
    }

    #[test]
    fn parse_host_ipv6_with_port() {
        assert_eq!(parse_host("[::1]:8080"), ("[::1]", Some(8080)));
    }

    #[test]
    fn parse_host_ipv6_full_bare() {
        assert_eq!(parse_host("[2001:db8::1]"), ("[2001:db8::1]", None));
    }

    #[test]
    fn parse_host_ipv6_full_with_port() {
        assert_eq!(
            parse_host("[2001:db8::1]:9000"),
            ("[2001:db8::1]", Some(9000))
        );
    }

    #[test]
    fn parse_host_domain_with_port() {
        assert_eq!(parse_host("example.com:8080"), ("example.com", Some(8080)));
    }

    #[test]
    fn parse_host_domain_without_port() {
        assert_eq!(parse_host("example.com"), ("example.com", None));
    }

    #[test]
    fn parse_host_ipv4_with_port() {
        assert_eq!(parse_host("127.0.0.1:3000"), ("127.0.0.1", Some(3000)));
    }

    #[test]
    fn parse_host_ipv4_without_port() {
        assert_eq!(parse_host("127.0.0.1"), ("127.0.0.1", None));
    }

    #[test]
    fn parse_host_empty_or_non_numeric_port_is_none() {
        assert_eq!(parse_host("a.example:"), ("a.example", None));
        assert_eq!(parse_host("[::1]:"), ("[::1]", None));
        assert_eq!(parse_host("a.example:abc"), ("a.example", None));
        assert_eq!(parse_host("a.example:65536"), ("a.example", None));
        assert_eq!(parse_host("a.example:+80"), ("a.example", None));
        assert_eq!(parse_host(":80"), ("", Some(80)));
    }

    #[test]
    fn each_forwarded_part_wins_over_what_reached_this_server() {
        let forwarded = Forwarded {
            proto: Some("HTTPS"),
            host: Some("shop.example:8443"),
            port: Some(9443),
        };
        let origin = resolve(forwarded, Some("10.0.0.5:8080"), false);
        assert_eq!(
            origin,
            Origin {
                secure: true,
                host: Some("shop.example"),
                port: 9443,
            }
        );
        assert_eq!(origin.scheme(), "https");

        let only_proto = Forwarded {
            proto: Some("http"),
            ..Forwarded::default()
        };
        assert_eq!(
            resolve(only_proto, Some("[::1]:8080"), true),
            Origin {
                secure: false,
                host: Some("[::1]"),
                port: 8080,
            }
        );
    }

    #[test]
    fn without_a_port_the_scheme_default_is_the_port() {
        assert_eq!(
            resolve(Forwarded::default(), Some("a.example"), true).port,
            443
        );
        assert_eq!(
            resolve(Forwarded::default(), Some("a.example"), false).port,
            80
        );
        assert_eq!(
            resolve(Forwarded::default(), None, false),
            Origin {
                secure: false,
                host: None,
                port: 80,
            }
        );
    }

    #[test]
    fn forwarded_values_are_read_from_their_metadata_keys() {
        let entries = [
            (metadata::FORWARDED_PROTO, "https"),
            (metadata::FORWARDED_HOST, "a.example"),
            (metadata::FORWARDED_PORT, "8443"),
        ];
        let get = |key: &str| entries.iter().find(|(k, _)| *k == key).map(|(_, v)| *v);
        let forwarded = Forwarded::from_metadata(get);
        assert_eq!(forwarded.proto, Some("https"));
        assert_eq!(forwarded.host, Some("a.example"));
        assert_eq!(forwarded.port, Some(8443));
    }

    #[test]
    fn the_target_authority_stands_in_for_host_over_http2_and_in_absolute_form() {
        let host = HeaderValue::from_static("from-header.example");
        let origin_form: Uri = "/path".parse().unwrap();
        let absolute: Uri = "http://user@target.example:8080/path".parse().unwrap();
        let authority_form: Uri = "target.example:443".parse().unwrap();

        assert_eq!(
            super::host(&origin_form, Version::HTTP_11, Some(&host)),
            Some("from-header.example")
        );
        assert_eq!(
            super::host(&absolute, Version::HTTP_11, Some(&host)),
            Some("target.example:8080")
        );
        assert_eq!(
            super::host(&authority_form, Version::HTTP_11, Some(&host)),
            Some("from-header.example")
        );
        assert_eq!(
            super::host(&authority_form, Version::HTTP_2, None),
            Some("target.example:443")
        );
        assert_eq!(super::host(&origin_form, Version::HTTP_2, None), None);
    }
}
