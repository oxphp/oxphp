#[cfg(feature = "php")]
pub mod bindings;
#[cfg(feature = "php")]
pub mod bootstrap;
pub mod fiber;
pub mod header_match;
pub mod heartbeat;
pub mod opcache_clock;
pub mod opcache_restart;
pub mod php_log;
pub mod request_buffers;
pub mod request_decode;
pub mod response_spool;
#[cfg(feature = "php")]
pub mod sapi;
pub mod stream_wait;
pub mod supervisor;
#[cfg(feature = "php")]
pub mod thread;
pub mod unhandled_exception;
pub mod worker_registry;

/// The version of the libphp this process runs, `8.4.29` for instance.
#[cfg(feature = "php")]
pub fn version() -> Option<&'static str> {
    // SAFETY: `php_version()` returns `PHP_VERSION`, a string literal compiled
    // into libphp (`main/main.c` of the PHP-8.4, PHP-8.5 and PHP-8.6 branches):
    // static, NUL-terminated and readable before any startup.
    let version = unsafe { std::ffi::CStr::from_ptr(bindings::php_version()) };
    version.to_str().ok()
}
