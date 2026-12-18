//! The HTTP methods the root span names as they are. The HTTP semantic
//! conventions have any other method recorded as `_OTHER`, its own spelling
//! kept in `http.request.method_original` and `HTTP` in the span name: a
//! client can send any token as a method, and each would otherwise be a span
//! name and a transaction of its own.

/// The variable that replaces the default list, as the conventions name it.
pub(super) const VARIABLE: &str = "OTEL_INSTRUMENTATION_HTTP_KNOWN_METHODS";

/// The methods of RFC 9110, PATCH and QUERY: the conventions' default.
const DEFAULT: [&str; 10] = [
    "GET", "HEAD", "POST", "PUT", "DELETE", "CONNECT", "OPTIONS", "TRACE", "PATCH", "QUERY",
];

/// The methods a root span names as they are, compared case-sensitively.
#[derive(Debug)]
pub(super) struct KnownMethods(Box<[Box<str>]>);

impl KnownMethods {
    /// The comma-separated list in [`VARIABLE`], which replaces the default
    /// whole, or the default when the variable is unset or blank. Each name is
    /// trimmed, and an empty one dropped.
    pub(super) fn from_env(env: impl Fn(&str) -> Option<String>) -> Self {
        match env(VARIABLE) {
            Some(list) if !list.trim().is_empty() => Self(
                list.split(',')
                    .map(str::trim)
                    .filter(|name| !name.is_empty())
                    .map(Into::into)
                    .collect(),
            ),
            _ => Self(DEFAULT.into_iter().map(Into::into).collect()),
        }
    }

    pub(super) fn contains(&self, method: &str) -> bool {
        self.0.iter().any(|known| **known == *method)
    }

    pub(super) fn names(&self) -> impl Iterator<Item = &str> {
        self.0.iter().map(|name| &**name)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn known(value: Option<&str>) -> KnownMethods {
        KnownMethods::from_env(|name| {
            assert_eq!(name, VARIABLE);
            value.map(str::to_owned)
        })
    }

    #[test]
    fn the_default_is_rfc_9110_with_patch_and_query() {
        for value in [None, Some(""), Some("  ")] {
            let methods = known(value);
            assert_eq!(methods.names().collect::<Vec<_>>(), DEFAULT, "{value:?}");
        }
        let methods = known(None);
        assert!(
            !methods.contains("get"),
            "names are compared case-sensitively"
        );
        assert!(!methods.contains("PROPFIND"));
    }

    #[test]
    fn the_variable_replaces_the_default_whole() {
        let methods = known(Some(" GET , PROPFIND,,"));
        assert_eq!(methods.names().collect::<Vec<_>>(), ["GET", "PROPFIND"]);
        assert!(methods.contains("PROPFIND"));
        assert!(!methods.contains("POST"), "not added to the default");
    }

    #[test]
    fn a_list_of_empty_names_knows_no_method() {
        assert_eq!(known(Some(" , ")).names().count(), 0);
    }
}
