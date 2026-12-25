#![allow(non_camel_case_types)]

use std::os::raw::{c_char, c_int, c_long, c_uint, c_void};

// Diverging types live in per-version modules and are re-exported by
// `super` (mod.rs). Importing here keeps the extern blocks below readable
// and gives a single point of failure if the wiring breaks.
#[cfg(any(php_v8_4, php_v8_5, php_v8_6))]
use super::sapi_module_struct;

pub type zend_result = c_int;

#[repr(C)]
pub struct zend_module_entry {
    _opaque: [u8; 0],
}

#[repr(C)]
#[allow(non_camel_case_types)]
pub struct sapi_header_struct {
    pub header: *mut c_char,
    pub header_len: usize,
}

#[repr(C)]
#[allow(non_camel_case_types)]
pub struct sapi_headers_struct {
    // zend_llist headers: 7 pointers/size_t + 1 byte + padding = 56 bytes
    _headers_llist: [u8; 56],
    pub http_response_code: c_int,
}

// ─── zend_file_handle (must match PHP 8.4 layout exactly) ──────────────

#[repr(C)]
#[derive(Copy, Clone)]
#[allow(non_camel_case_types)]
pub struct zend_stream {
    pub handle: *mut c_void,
    pub isatty: c_int,
    pub reader: *mut c_void,
    pub fsizer: *mut c_void,
    pub closer: *mut c_void,
}

#[repr(C)]
#[allow(non_camel_case_types)]
pub union zend_file_handle_union {
    pub fp: *mut c_void, // FILE*
    pub stream: zend_stream,
}

#[repr(C)]
#[allow(non_camel_case_types)]
pub struct zend_file_handle {
    pub handle: zend_file_handle_union,
    pub filename: *mut zend_string,
    pub opened_path: *mut zend_string,
    pub type_: c_int, // zend_stream_type is an enum = int (4 bytes)
    pub primary_script: bool,
    pub in_list: bool,
    // 2 bytes padding auto-inserted by repr(C) for buf alignment
    pub buf: *mut c_char,
    pub len: usize,
}

/// zend_string layout (PHP 8.4, 64-bit):
///   offset 0: zend_refcounted_h gc (8 bytes)
///   offset 8: zend_ulong h (8 bytes)
///   offset 16: size_t len (8 bytes)
///   offset 24: char val[1] (flexible array member)
#[repr(C)]
#[allow(non_camel_case_types)]
pub struct zend_string {
    _gc: [u8; 8],
    _h: usize,
    pub len: usize,
    // val[1] follows — access via as_bytes()
}

impl zend_string {
    /// Read the string's content as a byte slice.
    ///
    /// # Safety
    /// The caller must ensure `self` points to a valid PHP zend_string.
    pub unsafe fn as_bytes(&self) -> &[u8] {
        let val_ptr = (self as *const Self as *const u8).add(std::mem::size_of::<Self>());
        std::slice::from_raw_parts(val_ptr, self.len)
    }

    /// Read the string's content as a UTF-8 string (lossy).
    ///
    /// # Safety
    /// The caller must ensure `self` points to a valid PHP zend_string.
    pub unsafe fn to_str_lossy(&self) -> std::borrow::Cow<'_, str> {
        String::from_utf8_lossy(self.as_bytes())
    }
}

// Global sapi_module variable — set by sapi_startup(), used by PHP internally
extern "C" {
    pub static mut sapi_module: sapi_module_struct;
}

/// PHP 8.4 zend_error_cb signature:
///   void (*)(int type, zend_string *error_filename, uint32_t error_lineno, zend_string *message)
pub type ZendErrorCbT = unsafe extern "C" fn(
    type_: c_int,
    error_filename: *const zend_string,
    error_lineno: c_uint,
    message: *const zend_string,
);

extern "C" {
    pub static mut zend_error_cb: ZendErrorCbT;
}

extern "C" {
    // zend_error — PHP's error handler (php_error is a macro: #define php_error zend_error)
    // Used as sapi_error callback — MUST be set to avoid NULL dereference.
    pub fn zend_error(type_: c_int, fmt: *const c_char, ...);

    // TSRM — PHP wrapper (must be called before sapi_startup() for ZTS builds)
    pub fn php_tsrm_startup() -> bool;
    pub fn tsrm_shutdown();

    // Thread-local storage init (each worker thread must call this)
    pub fn ts_resource_ex(id: c_int, th_id: *mut c_void) -> *mut c_void;
    // Release the calling thread's TSRM resources (each worker thread must
    // call this before it ends)
    pub fn ts_free_thread();

    // SAPI lifecycle
    pub fn sapi_startup(module: *mut sapi_module_struct);
    pub fn sapi_shutdown();

    // Module lifecycle (PHP 8.4: 2 arguments, not 3)
    pub fn php_module_startup(
        module: *mut sapi_module_struct,
        additional_module: *mut c_void,
    ) -> zend_result;
    pub fn php_module_shutdown();

    /// `PHP_VERSION` of the loaded libphp.
    pub fn php_version() -> *const c_char;

    // Request lifecycle
    pub fn php_request_startup() -> zend_result;
    pub fn php_request_shutdown(dummy: *mut c_void);

    /// The current value of an INI entry as a `zend_long`; 0 when there is no
    /// such entry. `name_length` excludes the terminator.
    pub fn zend_ini_long(name: *const c_char, name_length: usize, orig: c_int) -> i64;
    /// The current value of an INI entry; NULL when there is no such entry.
    pub fn zend_ini_str(name: *const c_char, name_length: usize, orig: bool) -> *mut zend_string;
    /// An INI value read as a boolean, as PHP's `OnUpdateBool` reads it.
    pub fn zend_ini_parse_bool(value: *const zend_string) -> bool;

    // Script execution
    pub fn php_execute_script(primary_file: *mut zend_file_handle) -> zend_result;

    // File handle
    pub fn zend_stream_init_filename(handle: *mut zend_file_handle, filename: *const c_char);
    pub fn zend_destroy_file_handle(handle: *mut zend_file_handle);

    // ─── Plugin function bridge ─────────────────────────────

    pub fn oxphp_bridge_register_plugin_fn(name: *const c_char, required: c_int, total: c_int);

    // ─── Native bridge dispatch ─────────────────────────────

    pub fn oxphp_bridge_set_native_dispatch(
        f: Option<unsafe extern "C" fn(*const c_char, *mut c_void, u32, *mut c_void) -> c_int>,
    );

    pub fn oxphp_call_php_native(
        name: *const c_char,
        args: *mut c_void,
        argc: u32,
        result: *mut c_void,
    ) -> c_int;

    // ─── Bridge context ─────────────────────────────────

    pub fn oxphp_bridge_tsrm_update();
    pub fn oxphp_bridge_init_ctx();
    pub fn oxphp_bridge_set_request_id(id: *const c_char);
    pub fn oxphp_bridge_set_worker_id(id: i32);
    pub fn oxphp_bridge_set_request_time(time: f64);
    pub fn oxphp_bridge_get_request_time() -> f64;
    pub fn oxphp_bridge_is_finished() -> bool;
    /// Whether `oxphp_finish_request()` has begun: up for every flush it
    /// makes, those of the output buffers it closes included.
    pub fn oxphp_bridge_is_finishing() -> bool;
    pub fn oxphp_bridge_set_finished(finished: bool);
    pub fn oxphp_bridge_is_streaming() -> bool;
    pub fn oxphp_bridge_set_stream_mode(mode: bool);
    pub fn oxphp_bridge_set_headers_sent(sent: bool);
    pub fn oxphp_bridge_get_headers_sent() -> bool;

    // ── Sub-design A: cancellation reason API ──
    pub fn oxphp_bridge_set_cancel_ptr(ptr: *const std::sync::atomic::AtomicU8);
    pub fn oxphp_bridge_get_cancel_reason() -> u8;
    pub fn oxphp_bridge_set_cancel_reason(reason: u8) -> bool;
    pub fn oxphp_bridge_clear_cancel_reason(reason: u8) -> bool;
    // Process-global graceful-shutdown drain latch, read by the stream-flush
    // path to self-cancel a stream when the server is draining.
    pub fn oxphp_bridge_is_draining() -> bool;
    pub fn oxphp_bridge_vm_interrupt_addr() -> *mut u8;
    pub fn oxphp_bridge_set_vm_interrupt_addr(addr: *mut std::os::raw::c_void);
    pub fn oxphp_bridge_request_interrupt();
    pub fn oxphp_bridge_request_interrupt_at(addr: *mut std::os::raw::c_void);
    pub fn oxphp_capture_vm_interrupt();
    pub fn oxphp_bridge_get_worker_id() -> std::os::raw::c_int;

    // Tick counter pointer published per worker on first request.
    // The C-side observer increments through this pointer on every
    // PHP function call.
    pub fn oxphp_bridge_set_tick_ptr(ptr: *const std::sync::atomic::AtomicU64);

    // Request-fiber census pointer, published once per worker at thread boot.
    // The worker's serve loop stores its scheduler's fiber count through this
    // pointer on every turn; see the bridge header for why the loop and not
    // request completion is the place that writes it.
    pub fn oxphp_bridge_set_request_fibers_ptr(ptr: *const std::sync::atomic::AtomicU64);

    // ─── Profiler observer ──────────────
    // Defined in ext/bridge/oxphp_bridge.c. Safe Rust wrappers
    // live in src/profiling/flush.rs.
    pub fn oxphp_bridge_set_profiling_mode(mode: u8);
    pub fn oxphp_bridge_get_profiling_mode() -> u8;
    pub fn oxphp_bridge_snapshot_open_stack(dst: *mut u32, max_depth: u8) -> u8;
    pub fn oxphp_bridge_profiler_rshutdown_flush();
    pub fn oxphp_bridge_profiler_was_truncated() -> u8;
    pub fn oxphp_bridge_profiler_depth_skipped() -> u32;
    pub fn oxphp_bridge_set_profiling_paused(paused: u8);
    pub fn oxphp_bridge_is_profiling_paused() -> u8;
    pub fn oxphp_bridge_get_memory_usage_bytes() -> i64;

    /// Parameter name of the `arg_idx`-th constructor argument (the
    /// `name:` in `#[Attr(name: value)]`), copied into `out`
    /// (NUL-terminated, truncated to `out_cap`). Returns the bytes
    /// written, or 0 for a positional argument (no name) / absent arg.
    pub fn oxphp_bridge_read_attr_arg_name(
        ctx: *mut c_void,
        is_class_scope: i32,
        attr_name: *const c_char,
        attr_idx: u32,
        arg_idx: u32,
        out: *mut c_char,
        out_cap: usize,
    ) -> usize;
    /// Number of constructor arguments of the `attr_idx`-th occurrence of
    /// `attr_name` in the given scope, or `-1` if the attribute is absent.
    pub fn oxphp_bridge_attr_arg_count(
        ctx: *mut c_void,
        is_class_scope: i32,
        attr_name: *const c_char,
        attr_idx: u32,
    ) -> i32;
    /// Read one attribute argument as a tagged value. Returns the type tag
    /// (1=long, 2=double, 3=string, 4=bool, 5=null, 0=error). For strings,
    /// the value is copied into `out` (NUL-terminated, truncated to `out_cap`).
    pub fn oxphp_bridge_read_attr_arg_variant(
        ctx: *mut c_void,
        is_class_scope: i32,
        attr_name: *const c_char,
        attr_idx: u32,
        arg_idx: u32,
        out_long: *mut i64,
        out_double: *mut f64,
        out_bool: *mut i32,
        out: *mut c_char,
        out_cap: usize,
    ) -> i32;

    /// Process-wide span cap for the profiler observer. 0 = unlimited.
    /// Set once at plugin init from `ProfilerConfig.max_spans`.
    pub fn oxphp_bridge_set_profiler_max_spans(cap: u32);
    pub fn oxphp_bridge_set_profiler_capture(mem: u8, cpu: u8);
    pub fn oxphp_bridge_set_profiler_enabled(enabled: bool);

    pub fn oxphp_execute_script_safe(file_handle: *mut c_void) -> c_int;

    /// Initialise a primary script's `zend_file_handle` from an open file
    /// descriptor, which a PHP stream owned by the handle takes over. Returns 0,
    /// or -1 when no stream could be made — the descriptor is then still the
    /// caller's to close. `path` is the checked, symlink-resolved location of the
    /// open file; it becomes both the handle's `filename` and its `opened_path`
    /// (see the C definition for why).
    pub fn oxphp_file_handle_init_fd(
        file_handle: *mut c_void,
        fd: c_int,
        path: *const c_char,
    ) -> c_int;

    /// Apply `open_basedir` to a script handed over by
    /// `oxphp_file_handle_init_fd` when it is compiled — where the engine applies
    /// it to a script it opens by name — in front of OPcache. Once, after
    /// `php_module_startup`, before any worker thread runs.
    pub fn oxphp_script_guard_install();

    /// Wrap `zend_compile_file`, in front of OPcache, and `zend_compile_string`,
    /// so a class name a compile numbers on this thread alone gives its
    /// class-lookup slot up. Once, after `php_module_startup`, before any
    /// worker thread runs.
    pub fn oxphp_compile_slots_install();

    /// Build the engine's opcode handler table, which storing a script in
    /// OPcache's file cache otherwise builds on first use, unlocked, on
    /// whichever threads get there together. Once, after
    /// `php_module_startup`, before any other thread runs PHP.
    pub fn oxphp_opcode_handlers_table_build();

    /// Let the extension put its hooks over those that are installed as late as
    /// `php_module_startup` ends, as OPcache's are. Once, after it, before any
    /// other thread runs PHP.
    pub fn oxphp_bridge_after_startup();

    /// Close the calling thread's persistent resources (pooled DB connections,
    /// persistent streams). Must be the last PHP call before `ts_free_thread()`.
    pub fn oxphp_bridge_destroy_persistent_list();

    /// Delete the calling thread's `max_execution_time` timer if it still has
    /// one, as a thread whose last request failed to start does. Just before
    /// `oxphp_bridge_destroy_persistent_list()`.
    pub fn oxphp_bridge_delete_execution_timer();

    /// Catch a bailout inside any module's RSHUTDOWN and record it for the
    /// thread. Once, after `php_module_startup`, before any other thread runs
    /// PHP. Returns how many modules were left unguarded, and the first one's
    /// name in `first_unguarded`.
    pub fn oxphp_bridge_guard_request_shutdown(first_unguarded: *mut *const c_char) -> c_int;

    /// The module whose RSHUTDOWN a bailout cut short on this thread since the
    /// last call, or null; clears it. The name is the module entry's own.
    pub fn oxphp_bridge_take_interrupted_request_shutdown() -> *const c_char;

    pub fn oxphp_bridge_set_sapi_callbacks(
        ub_write: Option<unsafe extern "C" fn(*const c_char, usize) -> usize>,
        flush: Option<unsafe extern "C" fn(*mut c_void, c_int, *mut c_int) -> c_int>,
        client_gone: Option<unsafe extern "C" fn() -> c_int>,
    );

    // ─── Superglobals configuration ─────────────────────
    pub fn oxphp_bridge_set_superglobals_enabled(enabled: bool);
    pub fn oxphp_bridge_get_superglobals_enabled() -> bool;
    pub fn oxphp_bridge_set_env(
        keys: *const *const c_char,
        vals: *const *const c_char,
        val_lens: *const usize,
        count: usize,
    );
    pub fn oxphp_bridge_register_env(track_vars_array: *mut c_void, more: usize);
    pub fn oxphp_bridge_register_server_var(
        track_vars_array: *mut c_void,
        name: *const c_char,
        name_len: usize,
        val: *const c_char,
        val_len: usize,
    );

    // ─── Async pool ─────────────────────────────────────
    /// Whether an async pool will run. Call before `php_module_startup()`.
    pub fn oxphp_bridge_set_async_pool(enabled: bool);

    // ─── Input limits ───────────────────────────────────
    /// PHP's `max_input_vars` as the engine parsed it. Call after
    /// `php_module_startup()`, on the thread that ran it.
    pub fn oxphp_bridge_max_input_vars() -> usize;

    // ─── HTTP Request data accessors ─────────────────────
    #[allow(clippy::too_many_arguments)]
    pub fn oxphp_bridge_set_request_accessors(
        method_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        path_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        full_uri_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        scheme_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        host_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        port_fn: Option<unsafe extern "C" fn() -> u16>,
        query_string_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        header_fn: Option<unsafe extern "C" fn(*const c_char, usize, *mut usize) -> *const c_char>,
        cookie_fn: Option<unsafe extern "C" fn(*const c_char, usize, *mut usize) -> *const c_char>,
        ip_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        protocol_version_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        start_time_fn: Option<unsafe extern "C" fn() -> f64>,
        is_secure_fn: Option<unsafe extern "C" fn() -> c_int>,
        content_type_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        headers_all_fn: Option<
            unsafe extern "C" fn(
                unsafe extern "C" fn(*const c_char, usize, *const c_char, usize, *mut c_void),
                *mut c_void,
            ),
        >,
        cookies_all_fn: Option<
            unsafe extern "C" fn(
                unsafe extern "C" fn(*const c_char, usize, *const c_char, usize, *mut c_void),
                *mut c_void,
            ),
        >,
        body_fn: Option<unsafe extern "C" fn(*mut usize) -> *const u8>,
        seq_fn: Option<unsafe extern "C" fn() -> u64>,
        script_name_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        script_filename_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        path_info_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        remote_port_fn: Option<unsafe extern "C" fn() -> u16>,
        denied_pattern_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        trace_id_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        span_id_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        parent_span_id_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
        traceparent_fn: Option<unsafe extern "C" fn(*mut usize) -> *const c_char>,
    );
    /// Copies `len` bytes at `root`; call once, before PHP threads start.
    pub fn oxphp_bridge_set_document_root(root: *const c_char, len: usize);

    // ─── Worker mode ────────────────────────────────────

    pub fn oxphp_bridge_set_worker_callbacks(
        wait_fn: Option<unsafe extern "C" fn() -> c_int>,
        send_fn: Option<unsafe extern "C" fn() -> c_int>,
        idle_fn: Option<unsafe extern "C" fn()>,
        loop_end_fn: Option<unsafe extern "C" fn()>,
    );
    pub fn oxphp_bridge_set_worker_mode(max_memory_mib: u64);
    pub fn oxphp_bridge_schedule_exit();
    pub fn oxphp_bridge_is_exit_scheduled() -> bool;
    pub fn oxphp_bridge_set_worker_start_time(time: f64);
    pub fn oxphp_bridge_get_worker_start_time() -> f64;
    pub fn oxphp_bridge_is_worker_mode() -> bool;
    pub fn oxphp_bridge_reset_request_ctx();
    pub fn oxphp_bridge_worker_wait() -> c_int;
    pub fn oxphp_bridge_worker_send_response() -> c_int;

    // ─── Worker mode metrics ─────────────────────────────
    pub fn oxphp_bridge_get_exit_reason() -> u8;
    pub fn oxphp_bridge_get_requests_done() -> u64;
    pub fn oxphp_bridge_increment_requests_done() -> u64;
    pub fn oxphp_bridge_get_rss_bytes() -> u64;
    pub fn oxphp_bridge_get_max_memory_bytes() -> u64;
    pub fn oxphp_bridge_get_exit_memory_bytes() -> u64;

    // ─── Worker unhandled-exception capture ─────────────
    pub fn oxphp_bridge_pop_unhandled_class(out_len: *mut usize) -> *mut c_char;
    pub fn oxphp_bridge_pop_unhandled_message(out_len: *mut usize) -> *mut c_char;
    pub fn oxphp_bridge_pop_unhandled_trace(out_len: *mut usize) -> *mut c_char;
    pub fn oxphp_bridge_pop_unhandled_file(out_len: *mut usize) -> *mut c_char;
    pub fn oxphp_bridge_get_unhandled_line() -> u32;
    /// Whether a capture is set and not yet popped.
    pub fn oxphp_bridge_has_unhandled() -> bool;
    /// Clear the thread-active unhandled-exception slot (freeing any un-popped
    /// fields). Called at worker request teardown so a request that never popped
    /// (e.g. an early-sent `finish_request()` request that later threw) cannot
    /// leave its capture for the next request on the thread to pick up.
    pub fn oxphp_bridge_clear_unhandled();

    // ─── Traditional-path structural class snapshot ─────
    /// Install the `zend_throw_exception_hook` that records each thrown
    /// exception's class. Call once after `php_module_startup()`.
    pub fn oxphp_bridge_install_throw_hook();
    /// Borrow the most-recently thrown exception's class (length-delimited via
    /// `out_len`, NUL-inclusive for anonymous classes). Returns null if nothing
    /// has been thrown. The pointer is valid only until the next throw — copy it
    /// synchronously.
    pub fn oxphp_bridge_peek_thrown_class(out_len: *mut usize) -> *const c_char;
    /// Drop the thrown-class snapshot (consume-once). Called by the error callback
    /// right after copying the class of an Uncaught `E_ERROR` fatal.
    pub fn oxphp_bridge_clear_thrown_class();

    /// Whether PHP's own error callback, with the state it reads now, goes on
    /// to display or log this error: within `error_reporting`, not a warning
    /// `EH_THROW` turns into an exception, not a repeat `ignore_repeated_errors`
    /// silences. `file` and `message` are the error callback's. Call it before
    /// that callback runs, which overwrites the state it reads.
    pub fn oxphp_bridge_php_logs_error(
        type_: c_int,
        file: *const zend_string,
        lineno: u32,
        message: *const zend_string,
    ) -> c_int;
    /// `PG(log_errors)`: whether PHP's error callback writes a line for an
    /// error it reports, once the engine has started.
    pub fn oxphp_bridge_log_errors() -> c_int;
    /// The backtrace of the fatal being reported, on PHP 8.5+, as PHP logs it
    /// after "Stack trace:": at most `cap` bytes copied into `buf`, the whole
    /// length returned; 0 when there is none and on PHP 8.4.
    pub fn oxphp_bridge_fatal_backtrace(buf: *mut c_char, cap: usize) -> usize;

    /// Set the callback that marks the request on the calling thread as failed.
    /// Call once, before any PHP thread runs.
    pub fn oxphp_bridge_set_request_failed_callback(f: Option<unsafe extern "C" fn()>);
    /// Set the callback that gives the request on the calling thread back the
    /// status and failure it had before the fatal reported last on it. Call
    /// once, before any PHP thread runs.
    pub fn oxphp_bridge_set_fatal_converted_callback(f: Option<unsafe extern "C" fn()>);
    /// Set the callback told that the worker script on the calling thread has
    /// entered its serve loop. Call once, before any PHP thread runs.
    pub fn oxphp_bridge_set_serve_loop_entered_callback(f: Option<unsafe extern "C" fn()>);
    /// End, as failed, the decorated calls a bailout left open on the context
    /// this thread is running, a fiber's or its main one. Call before
    /// `php_request_shutdown()`.
    pub fn oxphp_bridge_decorator_abandon();
    /// Wrap the handler set with `set_exception_handler()`, if there is one, so
    /// that an exception it takes from here to the request's end marks the
    /// request failed too. Call on the request's thread once its script has
    /// ended, before `php_request_shutdown()`, from no PHP call: a bailout out
    /// of it ends inside, failing the request.
    pub fn oxphp_bridge_wrap_exception_handler();
    /// The same wrap, made by the flush in progress once this side of it has
    /// returned. Call from the flush that opens a stream after the script has
    /// ended.
    pub fn oxphp_bridge_wrap_exception_handler_after_flush();

    // ─── SAPI response code ─────────────────────────────
    pub fn oxphp_bridge_get_response_code() -> c_int;

    // ─── SAPI request_info ──────────────────────────────

    pub fn oxphp_bridge_set_request_info(
        method: *const c_char,
        query_string: *const c_char,
        content_type: *const c_char,
        content_length: c_long,
    );

    // ─── Server SAPI module ─────────────────────────────
    pub fn oxphp_bridge_server_ini_defaults(configuration_hash: *mut c_void);

    // ─── CLI one-shot (oxphp run) ───────────────────────
    pub fn oxphp_bridge_set_cli_args(argc: c_int, argv: *mut *mut c_char);
    pub fn oxphp_bridge_cli_ini_defaults(configuration_hash: *mut c_void);
    pub fn oxphp_bridge_get_exit_status() -> c_int;
    pub fn oxphp_bridge_eval(code: *const c_char) -> c_int;
    pub fn oxphp_bridge_skip_shebang();
    pub fn oxphp_bridge_set_no_chdir();
    pub fn oxphp_bridge_cli_open_script(file_handle: *mut c_void, path: *const c_char) -> c_int;
    pub fn oxphp_bridge_cli_open_stdin(file_handle: *mut c_void) -> c_int;
    pub fn oxphp_bridge_cli_eval_code(code: *const c_char);
    pub fn oxphp_bridge_cli_ub_write(str: *const c_char, str_length: usize) -> usize;
}
