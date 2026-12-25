//! OPcache settings that a worker's clock defeats.
//!
//! OPcache reads the time once per PHP request, as the request starts, and
//! measures file times against it (its RINIT, `validate_timestamp_and_record`
//! and `opcache_compile_file` in `ext/opcache/ZendAccelerator.c`, PHP 8.4.29,
//! 8.5.14 and 8.6.1). A worker starts its PHP request once, so for OPcache the
//! time a worker runs at is the time it started.
#![cfg_attr(not(feature = "php"), allow(dead_code))]

/// The OPcache settings that compare file times with that clock, as PHP read
/// them at startup.
#[derive(Clone, Copy, Debug)]
pub(crate) struct Settings {
    pub enabled: bool,
    pub file_cache_only: bool,
    pub validate_timestamps: bool,
    pub revalidate_freq: i64,
    pub file_update_protection: i64,
}

impl Settings {
    /// A check puts the next one `revalidate_freq` seconds past the clock of the
    /// thread that made it, which that thread's clock never reaches: a running
    /// worker checks a script for changes at most once. A negative value puts
    /// it behind the clock of the thread that checked, which checks every time.
    /// The file cache, which `file_cache_only` makes the only one, checks the
    /// time on every load (`zend_file_cache_script_load`).
    pub(crate) fn edits_missed(&self) -> bool {
        self.enabled
            && !self.file_cache_only
            && self.validate_timestamps
            && self.revalidate_freq > 0
    }

    /// OPcache does not cache a script modified later than
    /// `file_update_protection` seconds before its clock, whatever
    /// `validate_timestamps` says. On a worker's clock, which stays at its
    /// start, a negative value too leaves uncached every script modified long
    /// enough after the worker started.
    pub(crate) fn recent_scripts_uncached(&self) -> bool {
        self.enabled && self.file_update_protection != 0
    }
}

/// Reads the settings on the thread that ran `php_module_startup()`. An
/// OPcache that is not loaded has none of these entries and reads as disabled.
#[cfg(feature = "php")]
fn read() -> Settings {
    use crate::php::bindings::{zend_ini_long, zend_ini_parse_bool, zend_ini_str};
    use std::ffi::CStr;

    fn flag(name: &CStr) -> bool {
        // SAFETY: after module startup, on its thread; `name` is NUL-terminated
        // and the length excludes the terminator. The value is the entry's own
        // string, read before anything can change it.
        unsafe {
            let value = zend_ini_str(name.as_ptr(), name.to_bytes().len(), false);
            !value.is_null() && zend_ini_parse_bool(value)
        }
    }
    fn number(name: &CStr) -> i64 {
        // SAFETY: as for `flag`.
        unsafe { zend_ini_long(name.as_ptr(), name.to_bytes().len(), 0) }
    }

    Settings {
        enabled: flag(c"opcache.enable"),
        file_cache_only: flag(c"opcache.file_cache_only"),
        validate_timestamps: flag(c"opcache.validate_timestamps"),
        revalidate_freq: number(c"opcache.revalidate_freq"),
        file_update_protection: number(c"opcache.file_update_protection"),
    }
}

/// Warns, once at startup in worker mode, about each setting the worker's
/// clock defeats. Call after `php_module_startup()`, on its thread.
#[cfg(feature = "php")]
pub(crate) fn warn_for_worker_mode() {
    let settings = read();
    if settings.edits_missed() {
        tracing::warn!(
            revalidate_freq = settings.revalidate_freq,
            "Worker mode: OPcache checks a script for changes at most once in a worker's life while opcache.revalidate_freq is above 0; set it to 0 for a check on every include, or set opcache.validate_timestamps=0 when scripts do not change; a class the worker has already loaded changes only when the worker is replaced"
        );
    }
    if settings.recent_scripts_uncached() {
        tracing::warn!(
            file_update_protection = settings.file_update_protection,
            "Worker mode: OPcache does not cache a script modified after the worker that compiles it started, or less than opcache.file_update_protection seconds before, and the worker compiles it again on every include until a worker started later caches it; set opcache.file_update_protection=0 to have it cached"
        );
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// PHP's defaults.
    fn defaults() -> Settings {
        Settings {
            enabled: true,
            file_cache_only: false,
            validate_timestamps: true,
            revalidate_freq: 2,
            file_update_protection: 2,
        }
    }

    #[test]
    fn php_defaults_are_defeated_both_ways() {
        assert!(defaults().edits_missed());
        assert!(defaults().recent_scripts_uncached());
    }

    #[test]
    fn nothing_is_defeated_without_opcache() {
        let s = Settings {
            enabled: false,
            ..defaults()
        };
        assert!(!s.edits_missed());
        assert!(!s.recent_scripts_uncached());
    }

    #[test]
    fn edits_are_missed_only_with_timestamps_checked_and_a_positive_interval() {
        let file_cache_only = Settings {
            file_cache_only: true,
            ..defaults()
        };
        assert!(!file_cache_only.edits_missed());
        let unchecked = Settings {
            validate_timestamps: false,
            ..defaults()
        };
        assert!(!unchecked.edits_missed());
        for freq in [0, -1] {
            let s = Settings {
                revalidate_freq: freq,
                ..defaults()
            };
            assert!(!s.edits_missed(), "revalidate_freq={freq}");
        }
    }

    #[test]
    fn recent_scripts_go_uncached_with_any_protection_but_0_whatever_the_timestamps_check() {
        let unchecked = Settings {
            validate_timestamps: false,
            revalidate_freq: 0,
            ..defaults()
        };
        assert!(unchecked.recent_scripts_uncached());
        // The file cache compiles through the same check.
        let file_cache_only = Settings {
            file_cache_only: true,
            ..defaults()
        };
        assert!(file_cache_only.recent_scripts_uncached());
        let off = Settings {
            file_update_protection: 0,
            ..defaults()
        };
        assert!(!off.recent_scripts_uncached());
        let negative = Settings {
            file_update_protection: -1,
            ..defaults()
        };
        assert!(negative.recent_scripts_uncached());
    }
}
