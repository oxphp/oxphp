//! Mock FFI implementations for host testing without PHP.
//! Mirrors the signatures from `ffi.rs` so `call.rs` compiles on all platforms.

#![allow(
    unused_variables,
    dead_code,
    clippy::missing_safety_doc,
    clippy::too_many_arguments
)]

use std::os::raw::{c_char, c_int, c_void};

/// Mirrors `ffi::OXPHP_FIBER_UNWIND` so the suspend-point callers compile on a
/// host without PHP. The mocks never suspend: nothing here returns it unless a
/// test's `mock_pool_park` hook does.
pub const OXPHP_FIBER_UNWIND: c_int = -9;

/// `OXPHP_IN_FIBER_*` from `oxphp_bridge.h`. The real `ffi` leaves out `NO`,
/// which only code built without `php` names; the mock predicate always
/// answers it.
pub const OXPHP_IN_FIBER_NO: c_int = 0;
pub const OXPHP_IN_FIBER_CAN_PARK: c_int = 1;
pub const OXPHP_IN_FIBER_PARK_REFUSED: c_int = 2;

// ── Value reading ──

pub unsafe fn oxphp_val_type(_zv: *mut c_void) -> u8 {
    0 // OXPHP_TYPE_NULL
}
pub unsafe fn oxphp_val_arg_type(_args: *mut c_void, _idx: u32) -> u8 {
    0
}

pub unsafe fn oxphp_arg_long(_args: *mut c_void, _idx: u32) -> i64 {
    0
}
pub unsafe fn oxphp_arg_double(_args: *mut c_void, _idx: u32) -> f64 {
    0.0
}
pub unsafe fn oxphp_arg_bool(_args: *mut c_void, _idx: u32) -> c_int {
    0
}
pub unsafe fn oxphp_arg_str(_args: *mut c_void, _idx: u32, out_len: *mut usize) -> *const u8 {
    unsafe { *out_len = 0 };
    std::ptr::null()
}
pub unsafe fn oxphp_arg_enum_long(_args: *mut c_void, _idx: u32) -> i64 {
    0
}

pub unsafe fn oxphp_arg_array_count(_args: *mut c_void, _idx: u32) -> u32 {
    0
}
pub unsafe fn oxphp_arg_array(_args: *mut c_void, _idx: u32) -> *mut c_void {
    std::ptr::null_mut()
}

pub unsafe fn oxphp_array_foreach(
    _zv_array: *mut c_void,
    _cb: unsafe extern "C" fn(*const u8, usize, i64, *mut c_void, *mut c_void),
    _user_data: *mut c_void,
) {
}

pub unsafe fn oxphp_arg_exception_capture(
    _args: *mut c_void,
    _idx: u32,
    _cb: unsafe extern "C" fn(
        *const c_char,
        usize,
        *const c_char,
        usize,
        *const c_char,
        usize,
        *mut c_void,
    ),
    _user_data: *mut c_void,
) {
}

pub unsafe fn oxphp_val_long(_zv: *mut c_void) -> i64 {
    0
}
pub unsafe fn oxphp_val_double(_zv: *mut c_void) -> f64 {
    0.0
}
pub unsafe fn oxphp_val_bool(_zv: *mut c_void) -> c_int {
    0
}
pub unsafe fn oxphp_val_str(_zv: *mut c_void, out_len: *mut usize) -> *const u8 {
    unsafe { *out_len = 0 };
    std::ptr::null()
}
pub unsafe fn oxphp_val_array_count(_zv: *mut c_void) -> u32 {
    0
}

// ── Value writing ──

pub unsafe fn oxphp_ret_null(_retval: *mut c_void) {}
pub unsafe fn oxphp_ret_bool(_retval: *mut c_void, _val: c_int) {}
pub unsafe fn oxphp_ret_long(_retval: *mut c_void, _val: i64) {}
pub unsafe fn oxphp_ret_double(_retval: *mut c_void, _val: f64) {}
pub unsafe fn oxphp_ret_str(_retval: *mut c_void, _s: *const u8, _len: usize) {}
pub unsafe fn oxphp_ret_array_init(_retval: *mut c_void, _size_hint: u32) {}

pub unsafe fn oxphp_arr_add_null(_arr: *mut c_void, _key: *const c_char, _klen: usize) {}
pub unsafe fn oxphp_arr_add_bool(
    _arr: *mut c_void,
    _key: *const c_char,
    _klen: usize,
    _val: c_int,
) {
}
pub unsafe fn oxphp_arr_add_long(_arr: *mut c_void, _key: *const c_char, _klen: usize, _val: i64) {}
pub unsafe fn oxphp_arr_add_double(
    _arr: *mut c_void,
    _key: *const c_char,
    _klen: usize,
    _val: f64,
) {
}
pub unsafe fn oxphp_arr_add_str(
    _arr: *mut c_void,
    _key: *const c_char,
    _klen: usize,
    _s: *const u8,
    _slen: usize,
) {
}
pub unsafe fn oxphp_arr_add_array(
    _arr: *mut c_void,
    _key: *const c_char,
    _klen: usize,
    _size: u32,
) -> *mut c_void {
    std::ptr::null_mut()
}

pub unsafe fn oxphp_arr_push_null(_arr: *mut c_void) {}
pub unsafe fn oxphp_arr_push_bool(_arr: *mut c_void, _val: c_int) {}
pub unsafe fn oxphp_arr_push_long(_arr: *mut c_void, _val: i64) {}
pub unsafe fn oxphp_arr_push_double(_arr: *mut c_void, _val: f64) {}
pub unsafe fn oxphp_arr_push_str(_arr: *mut c_void, _s: *const u8, _len: usize) {}
pub unsafe fn oxphp_arr_push_array(_arr: *mut c_void, _size: u32) -> *mut c_void {
    std::ptr::null_mut()
}

// ── Dispatch ──

pub unsafe fn oxphp_bridge_set_native_dispatch(
    _f: Option<unsafe extern "C" fn(*const c_char, *mut c_void, u32, *mut c_void) -> c_int>,
) {
}

// ── Decorator system ──

pub unsafe fn oxphp_bridge_set_decorator_registry(_ptr: *const c_void) {}

pub unsafe fn oxphp_bridge_set_decorator_resolve(
    _f: Option<
        unsafe extern "C" fn(
            code: usize,
            scope: usize,
            fn_attr_names: *const *const c_char,
            fn_attr_count: u32,
            class_attr_names: *const *const c_char,
            class_attr_count: u32,
            attr_ctx: *mut c_void,
        ) -> usize,
    >,
) {
}

pub unsafe fn oxphp_bridge_set_decorator_begin(
    _f: Option<
        unsafe extern "C" fn(
            fn_id: usize,
            target: *const c_char,
            class_name: *const c_char,
            object_id: u64,
            timestamp_ns: u64,
            tokens: *mut u64,
            tokens_cap: u32,
            begun: *mut u32,
        ) -> c_int,
    >,
) {
}

pub unsafe fn oxphp_bridge_set_decorator_end(
    _f: Option<
        unsafe extern "C" fn(
            fn_id: usize,
            elapsed_ns: u64,
            success: c_int,
            exception_class: *const c_char,
            exception_class_len: usize,
            exception_message: *const c_char,
            exception_message_len: usize,
            exception_stacktrace: *const c_char,
            exception_stacktrace_len: usize,
            tokens: *const u64,
            begun: u32,
        ),
    >,
) {
}

pub unsafe fn oxphp_bridge_set_decorator_forget(
    _f: Option<extern "C" fn(usize, Option<extern "C" fn(usize)>)>,
) {
}

pub unsafe fn oxphp_bridge_get_decorator_reject_reason(_out_len: *mut usize) -> *const c_char {
    std::ptr::null()
}

pub unsafe fn oxphp_bridge_set_decorator_reject_reason(_reason: *const c_char, _len: usize) {}

pub unsafe fn oxphp_bridge_clear_decorator_reject_reason() {}

pub unsafe fn oxphp_bridge_register_php_decorator(_class_name: *const c_char, _targets: u32) {}

pub unsafe fn oxphp_bridge_set_decorator_register_php(
    _f: Option<unsafe extern "C" fn(*const c_char, u32)>,
) {
}

// ── PHP decorator query callbacks ──
pub unsafe fn oxphp_bridge_set_php_decorator_count(_f: Option<unsafe extern "C" fn(usize) -> u32>) {
}
pub unsafe fn oxphp_bridge_set_php_decorator_class(
    _f: Option<unsafe extern "C" fn(usize, u32) -> *const c_char>,
) {
}
pub unsafe fn oxphp_bridge_set_php_decorator_attr(_f: Option<extern "C" fn(usize, u32) -> u64>) {}
pub unsafe fn oxphp_bridge_set_decorator_class_buf(_s: *const c_char, _len: usize) {}
pub unsafe fn oxphp_bridge_get_decorator_class_buf() -> *const c_char {
    std::ptr::null()
}

// ── Call PHP ──

pub unsafe fn oxphp_call_php_native(
    _name: *const c_char,
    _args: *mut c_void,
    _argc: u32,
    _result: *mut c_void,
) -> c_int {
    -1 // always fails in mock
}

pub unsafe fn oxphp_call_callable_native(
    _callable_zval: *mut c_void,
    _args: *mut c_void,
    _argc: u32,
    _result: *mut c_void,
) -> c_int {
    -1 // host tests have no VM to call into: reads as "not callable"
}

// ── Object construction helpers (mock) ──
//
// Host tests cannot construct PHP objects — these always fail so that
// any handler calling them on the host treats the call as unsupported
// and bails. Property setters are no-ops (return success) so handlers
// that ignore the rc compile-time-clean.

pub unsafe fn oxphp_bridge_make_object(
    _out: *mut c_void,
    _cls_fqn: *const c_char,
    _cls_len: usize,
) -> c_int {
    -1
}

pub unsafe fn oxphp_bridge_object_set_property_long(
    _obj: *mut c_void,
    _name: *const c_char,
    _name_len: usize,
    _val: i64,
) -> c_int {
    0
}

pub unsafe fn oxphp_bridge_object_set_property_zval(
    _obj: *mut c_void,
    _name: *const c_char,
    _name_len: usize,
    _src: *mut c_void,
) -> c_int {
    0
}

pub unsafe fn oxphp_bridge_get_enum_case(
    _out: *mut c_void,
    _cls_fqn: *const c_char,
    _cls_len: usize,
    _case_name: *const c_char,
    _case_len: usize,
) -> c_int {
    -1
}

#[allow(clippy::too_many_arguments)]
pub unsafe fn oxphp_bridge_wrap_result_ok_inplace(
    _retval: *mut c_void,
    _cls_fqn: *const c_char,
    _cls_len: usize,
    _value_prop: *const c_char,
    _value_prop_len: usize,
    _status_prop: *const c_char,
    _status_prop_len: usize,
    _status_val: std::os::raw::c_long,
) -> c_int {
    -1
}

// ── Zval lifecycle ──

pub unsafe fn oxphp_zval_dtor(_zv: *mut c_void) {}
pub unsafe fn oxphp_zval_addref(_zv: *mut c_void) {}
pub unsafe fn oxphp_closure_addref(_closure_zv: *mut c_void) -> *mut c_void {
    std::ptr::null_mut()
}
pub unsafe fn oxphp_closure_release_guarded(_obj_ptr: *mut c_void) -> c_int {
    if MOCK_DEFERRED_BAILOUT.get() {
        return OXPHP_SHARED_INVOKE_BAILOUT;
    }
    0
}
pub unsafe fn oxphp_zval_size() -> usize {
    16
}

pub unsafe fn oxphp_op_array_size() -> usize {
    256 // approximate; only used in non-php builds for compilation
}
pub unsafe fn oxphp_op_array_in_request_memory(_op_array: *const c_void) -> c_int {
    0
}
pub unsafe fn oxphp_op_array_preloaded(_op_array: *const c_void) -> c_int {
    0
}

// ── Async dispatch function pointer registration ──

pub unsafe fn oxphp_bridge_set_async_dispatch(
    _f: Option<
        unsafe extern "C" fn(
            *const c_void,
            *mut c_void,
            *mut c_void,
            u32,
            *mut c_void,
            *mut c_void,
        ) -> i64,
    >,
) {
}

pub unsafe fn oxphp_bridge_set_await_dispatch(
    _f: Option<unsafe extern "C" fn(i64, f64, *mut c_void) -> c_int>,
) {
}

pub unsafe fn oxphp_bridge_set_await_race_dispatch(
    _f: Option<unsafe extern "C" fn(*const i64, u32, f64, *mut i64, *mut c_void) -> c_int>,
) {
}

pub unsafe fn oxphp_bridge_set_await_any_dispatch(
    _f: Option<unsafe extern "C" fn(*const i64, u32, f64, *mut i64, *mut c_void) -> c_int>,
) {
}

// ── Non-blocking await poll ──

pub unsafe fn oxphp_bridge_set_await_poll(_f: Option<unsafe extern "C" fn(i64) -> c_int>) {}

// ── Async promise cleanup ──

pub unsafe fn oxphp_bridge_set_cleanup_promises(_f: Option<unsafe extern "C" fn()>) {}
pub unsafe fn oxphp_bridge_cleanup_outstanding_promises() {}
pub unsafe fn oxphp_bridge_set_cleanup_promises_for_fiber(_f: Option<unsafe extern "C" fn(u64)>) {}
pub unsafe fn oxphp_bridge_set_fiber_owns_promises(_f: Option<unsafe extern "C" fn(u64) -> bool>) {}

// ── Deferred promise drain (worker mode) ──
pub unsafe fn oxphp_bridge_set_deferred_drain_callbacks(
    _poll: Option<unsafe extern "C" fn()>,
    _pending: Option<unsafe extern "C" fn() -> c_int>,
) {
}

// ── Current request fiber identity ──

pub unsafe fn oxphp_bridge_current_fiber_id() -> u64 {
    0
}
pub unsafe fn oxphp_bridge_current_task_code_in_request_memory() -> c_int {
    0
}

// ── Async exception details ──

pub unsafe fn oxphp_bridge_set_async_exception(_cls: *const c_char, _msg: *const c_char) {}
pub unsafe fn oxphp_bridge_get_async_exc_class() -> *const c_char {
    std::ptr::null()
}
pub unsafe fn oxphp_bridge_get_async_exc_message() -> *const c_char {
    std::ptr::null()
}
pub unsafe fn oxphp_bridge_clear_async_exception() {}

// ── Aggregate exception API (multi-error) ──

pub unsafe fn oxphp_bridge_aggregate_clear() {}

pub unsafe fn oxphp_bridge_aggregate_push(
    _exception_class: *const c_char,
    _message: *const c_char,
    _promise_id: i64,
) {
}

pub unsafe fn oxphp_bridge_aggregate_throw() -> c_int {
    0
}

pub unsafe fn oxphp_bridge_aggregate_throw_timeout(
    _pending_ids: *const i64,
    _pending_count: u32,
) -> c_int {
    0
}

// === Async promise bridge functions ===

// Freeze/unfreeze
pub unsafe fn oxphp_freeze_zval(
    _zv: *mut c_void,
    _out_orig_refcount: *mut u32,
    _out_orig_gc_flags: *mut u32,
    _out_orig_type_flags: *mut u32,
) -> c_int {
    0
}

pub unsafe fn oxphp_unfreeze_zval(
    _zv: *mut c_void,
    _orig_refcount: u32,
    _orig_gc_flags: u32,
    _orig_type_flags: u32,
) {
}

// Deep copy
pub unsafe fn oxphp_deep_copy_zval(_dst: *mut c_void, _src: *const c_void) {}
pub unsafe fn oxphp_deep_free_zval(_zv: *mut c_void) {}

// Portable cross-thread serialization
pub unsafe fn oxphp_portable_serialize(
    _args: *const c_void,
    _argc: u32,
    _out_buf: *mut *mut u8,
    _out_len: *mut usize,
) -> c_int {
    0
}
pub unsafe fn oxphp_portable_deserialize(
    _buf: *const u8,
    _len: usize,
    _argc: u32,
    _out: *mut c_void,
) -> c_int {
    0
}
pub unsafe fn oxphp_portable_serialize_ht(
    _ht: *mut c_void,
    _out_buf: *mut *mut u8,
    _out_len: *mut usize,
) -> c_int {
    0
}
pub unsafe fn oxphp_portable_serialize_closure_vars(
    _ht: *mut c_void,
    _out_buf: *mut *mut u8,
    _out_len: *mut usize,
) -> c_int {
    0
}
pub unsafe fn oxphp_portable_deserialize_ht(
    _buf: *const u8,
    _len: usize,
    _out_ht: *mut *mut c_void,
) -> c_int {
    0
}
pub unsafe fn oxphp_portable_free(_buf: *mut u8) {}
pub unsafe fn oxphp_portable_free_ht(_ht: *mut c_void) {}

pub unsafe fn oxphp_iter_array_to_portbufs(
    _arr: *const c_void,
    out_concat: *mut *mut u8,
    out_concat_len: *mut usize,
    out_offsets: *mut *mut usize,
    out_n: *mut usize,
) -> c_int {
    unsafe {
        *out_concat = std::ptr::null_mut();
        *out_concat_len = 0;
        *out_offsets = std::ptr::null_mut();
        *out_n = 0;
    }
    -1
}

pub unsafe fn oxphp_arr_push_portbuf(_arr: *mut c_void, _buf: *const u8, _len: usize) -> c_int {
    -1
}

// Closure inspection
pub unsafe fn oxphp_closure_get_op_array(_closure: *mut c_void) -> *const c_void {
    std::ptr::null()
}
pub unsafe fn oxphp_closure_get_static_vars(
    _closure: *mut c_void,
    _out_ht: *mut *mut c_void,
) -> c_int {
    0
}
pub unsafe fn oxphp_closure_has_this(_closure: *mut c_void) -> c_int {
    0
}
pub unsafe fn oxphp_closure_get_this(_closure: *mut c_void) -> *mut c_void {
    std::ptr::null_mut()
}

// Borrow proxy
pub unsafe fn oxphp_create_borrow_proxy(_dst: *mut c_void) {}

// Async worker
pub unsafe fn oxphp_async_reset() {}
pub unsafe fn oxphp_async_drop_execution_timer() {}
pub unsafe fn oxphp_bridge_set_async_worker(_is_async: c_int) {}
pub unsafe fn oxphp_bridge_is_async_worker() -> c_int {
    0
}

// ── Async plugin helpers ──

pub unsafe fn oxphp_ht_has_non_shareable_objects(_ht: *mut c_void) -> c_int {
    0
}
pub unsafe fn oxphp_bridge_fiber_await(
    _promise_id: i64,
    _timeout: f64,
    _retval: *mut c_void,
) -> c_int {
    1 // not in fiber — blocking path
}
thread_local! {
    static MOCK_IN_FIBER: std::cell::Cell<c_int> = const { std::cell::Cell::new(OXPHP_IN_FIBER_NO) };
}

/// Host tests: what `oxphp_bridge_in_fiber` answers on the calling thread.
#[cfg(test)]
pub fn set_mock_in_fiber(state: c_int) {
    MOCK_IN_FIBER.with(|c| c.set(state));
}

pub unsafe fn oxphp_bridge_in_fiber() -> c_int {
    MOCK_IN_FIBER.with(|c| c.get())
}

thread_local! {
    static MOCK_REQUEST_END_PENDING: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

/// Host tests: what `oxphp_bridge_request_end_pending` answers on the calling
/// thread. Per-thread, so a test's waiter thread cannot leak it into another test.
#[cfg(test)]
pub fn set_mock_request_end_pending(pending: bool) {
    MOCK_REQUEST_END_PENDING.with(|c| c.set(pending));
}

pub unsafe fn oxphp_bridge_request_end_pending() -> c_int {
    MOCK_REQUEST_END_PENDING.with(|c| c.get()) as c_int
}

thread_local! {
    static MOCK_TASK_TRACE: std::cell::Cell<*const c_void> = const { std::cell::Cell::new(std::ptr::null()) };
}

/// Host tests: what `oxphp_bridge_current_task_trace` answers on the calling
/// thread.
#[cfg(test)]
pub fn set_mock_task_trace(trace: *const c_void) {
    MOCK_TASK_TRACE.with(|c| c.set(trace));
}

pub unsafe fn oxphp_bridge_current_task_trace() -> *const c_void {
    MOCK_TASK_TRACE.with(|c| c.get())
}
pub unsafe fn oxphp_bridge_fiber_yield() -> c_int {
    0 // not in fiber — blocking path on host
}
pub unsafe fn oxphp_is_shareable(_z: *const c_void) -> c_int {
    0 // no CE registered in host tests
}
pub unsafe fn oxphp_bridge_set_borrow_proxy_ce(_ce: *mut c_void) {}
pub unsafe fn oxphp_arr_add_zval(_arr: *mut c_void, _key: *const c_char, _val: *mut c_void) {}
pub unsafe fn oxphp_arr_add_index_zval(_arr: *mut c_void, _idx: u64, _val: *mut c_void) {}

// ── Async direct dispatch ──

pub unsafe fn oxphp_bridge_async_dispatch(
    _op_array: *const c_void,
    _static_vars: *mut c_void,
    _this_ptr: *mut c_void,
    _argc: u32,
    _args: *mut c_void,
    _closure_zval: *mut c_void,
) -> i64 {
    -1
}
pub unsafe fn oxphp_bridge_await_dispatch(
    _promise_id: i64,
    _timeout: f64,
    _retval: *mut c_void,
) -> c_int {
    -1
}
pub unsafe fn oxphp_bridge_await_race_dispatch(
    _promise_ids: *const i64,
    _count: u32,
    _timeout: f64,
    _out_winner_id: *mut i64,
    _retval: *mut c_void,
) -> c_int {
    -1
}
pub unsafe fn oxphp_bridge_await_any_dispatch(
    _promise_ids: *const i64,
    _count: u32,
    _timeout: f64,
    _out_winner_id: *mut i64,
    _retval: *mut c_void,
) -> c_int {
    -1
}

// ── Synthetic promise bridge setters ──

pub unsafe fn oxphp_bridge_set_async_synth_alloc(_f: extern "C" fn() -> i64) {}
pub unsafe fn oxphp_bridge_set_async_synth_resolve(
    _f: extern "C" fn(i64, *const u8, usize) -> c_int,
) {
}
pub unsafe fn oxphp_bridge_set_async_synth_reject(
    _f: extern "C" fn(i64, *const c_char, *const c_char) -> c_int,
) {
}
pub unsafe fn oxphp_bridge_set_async_synth_cancel(_f: extern "C" fn(i64) -> c_int) {}

// ── Async-task fiber scheduler (Rust-driven) ──

pub unsafe fn oxphp_bridge_async_spawn(
    _op_array: *const c_void,
    _static_vars: *mut c_void,
    _bind_this: c_int,
    _argc: u32,
    _args: *mut c_void,
    _cancel_cell: *mut c_void,
    _code_in_request_memory: c_int,
    _task_trace: *const c_void,
) -> i64 {
    -1
}
pub unsafe fn oxphp_bridge_async_tick() -> c_int {
    -1
}
pub unsafe fn oxphp_bridge_async_poll_completed(
    out_retval: *mut *mut c_void,
    out_exc_class: *mut *const c_char,
    out_exc_message: *mut *const c_char,
) -> i64 {
    if !out_retval.is_null() {
        *out_retval = std::ptr::null_mut();
    }
    if !out_exc_class.is_null() {
        *out_exc_class = std::ptr::null();
    }
    if !out_exc_message.is_null() {
        *out_exc_message = std::ptr::null();
    }
    -1
}
pub unsafe fn oxphp_bridge_async_release(_fiber_id: i64) {}
pub unsafe fn oxphp_bridge_async_cancel(_fiber_id: i64) -> c_int {
    0
}
pub unsafe fn oxphp_bridge_async_drain_output() -> u64 {
    0
}

// Async fatal error capture
pub unsafe fn oxphp_bridge_capture_fatal(_msg: *const c_char, _len: usize) {}
pub unsafe fn oxphp_bridge_pop_fatal() -> *mut c_char {
    std::ptr::null_mut()
}

// ── Fiber timer service ──
pub unsafe fn oxphp_bridge_set_timer_callbacks(
    _register_fn: Option<unsafe extern "C" fn(u64) -> u64>,
    _poll_fn: Option<unsafe extern "C" fn(*mut u64, u32) -> u32>,
    _remove_fn: Option<unsafe extern "C" fn(u64)>,
) {
}

/// No extension present, so nothing is ever parked on a descriptor.
pub unsafe fn oxphp_bridge_async_io_backoff(_ns: u64) -> std::os::raw::c_int {
    0
}

/// No extension present, so no task scheduler is holding a deadline.
pub unsafe fn oxphp_bridge_async_next_deadline_ns() -> u64 {
    0
}

// ── Fiber TLS context callbacks ──
pub unsafe fn oxphp_bridge_set_fiber_ctx_callbacks(
    _save_fn: Option<unsafe extern "C" fn(u64)>,
    _restore_fn: Option<unsafe extern "C" fn(u64)>,
    _drop_fn: Option<unsafe extern "C" fn(u64)>,
) {
}

// ── Fiber scheduler callbacks ──
pub unsafe fn oxphp_bridge_set_fiber_callbacks(
    _try_recv_fn: Option<unsafe extern "C" fn() -> std::os::raw::c_int>,
    _prepare_fn: Option<unsafe extern "C" fn() -> std::os::raw::c_int>,
) {
}

// ─── Plugin Class Registry ──────────────────────────────────

pub unsafe fn oxphp_bridge_register_class(
    _fqn: *const c_char,
    _parent_fqn: *const c_char,
    _flags: u32,
) -> c_int {
    0
}
pub unsafe fn oxphp_bridge_class_implements(_class_handle: c_int, _interface_fqn: *const c_char) {}
pub unsafe fn oxphp_bridge_class_add_property(
    _class_handle: c_int,
    _name: *const c_char,
    _visibility: u32,
    _modifiers: u32,
    _type_info: c_int,
    _default_value: *const c_char,
) {
}
pub unsafe fn oxphp_bridge_class_add_constant(
    _class_handle: c_int,
    _name: *const c_char,
    _visibility: u32,
    _value: *const c_char,
) {
}
pub unsafe fn oxphp_bridge_class_add_method(
    _class_handle: c_int,
    _name: *const c_char,
    _visibility: u32,
    _flags: u32,
    _required_params: c_int,
    _total_params: c_int,
    _is_variadic: c_int,
    _return_type: c_int,
    _return_nullable: c_int,
    _param_names: *const *const c_char,
    _param_types: *const c_int,
    _param_optional: *const c_int,
    _param_defaults: *const *const c_char,
) {
}
pub unsafe fn oxphp_bridge_get_class_method_param_name(
    _class_index: c_int,
    _method_index: c_int,
    _param_index: c_int,
) -> *const c_char {
    std::ptr::null()
}
pub unsafe fn oxphp_bridge_get_class_method_param_type(
    _class_index: c_int,
    _method_index: c_int,
    _param_index: c_int,
) -> c_int {
    0
}
pub unsafe fn oxphp_bridge_get_class_method_param_optional(
    _class_index: c_int,
    _method_index: c_int,
    _param_index: c_int,
) -> c_int {
    0
}
pub unsafe fn oxphp_bridge_class_enable_custom_object(_class_handle: c_int) {}

// ─── Plugin Interface Registry ──────────────────────────────

pub unsafe fn oxphp_bridge_register_interface(
    _fqn: *const c_char,
    _parent_fqn: *const c_char,
) -> c_int {
    0
}
pub unsafe fn oxphp_bridge_interface_add_method(
    _iface_handle: c_int,
    _name: *const c_char,
    _flags: u32,
    _required_params: c_int,
    _total_params: c_int,
    _is_variadic: c_int,
    _return_type: c_int,
    _return_nullable: c_int,
    _param_names: *const *const c_char,
    _param_types: *const c_int,
    _param_optional: *const c_int,
    _param_defaults: *const *const c_char,
) {
}
pub unsafe fn oxphp_bridge_get_interface_method_param_name(
    _iface_index: c_int,
    _method_index: c_int,
    _param_index: c_int,
) -> *const c_char {
    std::ptr::null()
}
pub unsafe fn oxphp_bridge_get_interface_method_param_type(
    _iface_index: c_int,
    _method_index: c_int,
    _param_index: c_int,
) -> c_int {
    0
}
pub unsafe fn oxphp_bridge_get_interface_method_param_optional(
    _iface_index: c_int,
    _method_index: c_int,
    _param_index: c_int,
) -> c_int {
    0
}
pub unsafe fn oxphp_bridge_interface_add_constant(
    _iface_handle: c_int,
    _name: *const c_char,
    _visibility: u32,
    _value: *const c_char,
) {
}

// ─── Plugin Enum Registry ───────────────────────────────────

pub unsafe fn oxphp_bridge_register_enum(_fqn: *const c_char, _backing_type: c_int) -> c_int {
    0
}
pub unsafe fn oxphp_bridge_enum_implements(_enum_handle: c_int, _interface_fqn: *const c_char) {}
pub unsafe fn oxphp_bridge_enum_add_case(
    _enum_handle: c_int,
    _name: *const c_char,
    _value: *const c_char,
) {
}
pub unsafe fn oxphp_bridge_enum_add_method(
    _enum_handle: c_int,
    _name: *const c_char,
    _flags: u32,
    _required_params: c_int,
    _total_params: c_int,
    _is_variadic: c_int,
    _return_type: c_int,
    _return_nullable: c_int,
    _param_names: *const *const c_char,
    _param_types: *const c_int,
    _param_optional: *const c_int,
    _param_defaults: *const *const c_char,
) {
}
pub unsafe fn oxphp_bridge_get_enum_method_param_name(
    _enum_index: c_int,
    _method_index: c_int,
    _param_index: c_int,
) -> *const c_char {
    std::ptr::null()
}
pub unsafe fn oxphp_bridge_get_enum_method_param_type(
    _enum_index: c_int,
    _method_index: c_int,
    _param_index: c_int,
) -> c_int {
    0
}
pub unsafe fn oxphp_bridge_get_enum_method_param_optional(
    _enum_index: c_int,
    _method_index: c_int,
    _param_index: c_int,
) -> c_int {
    0
}

// ─── Plugin Attribute Registry ──────────────────────────────

pub unsafe fn oxphp_bridge_register_attribute(
    _fqn: *const c_char,
    _targets: u32,
    _is_repeatable: c_int,
) -> c_int {
    0
}
pub unsafe fn oxphp_bridge_attribute_add_param(
    _attr_handle: c_int,
    _name: *const c_char,
    _type_info: c_int,
    _is_required: c_int,
    _default_value: *const c_char,
) {
}
pub unsafe fn oxphp_bridge_attribute_add_property(
    _attr_handle: c_int,
    _name: *const c_char,
    _type_info: c_int,
    _visibility: u32,
) {
}

// ─── Plugin Function Registry (new builder-based) ───────────

pub unsafe fn oxphp_bridge_register_plugin_function(
    _fqn: *const c_char,
    _required_params: c_int,
    _total_params: c_int,
    _is_variadic: c_int,
    _return_type: c_int,
    _return_nullable: c_int,
    _param_names: *const *const c_char,
    _param_types: *const c_int,
    _param_optional: *const c_int,
    _param_defaults: *const *const c_char,
) -> c_int {
    0
}
pub unsafe fn oxphp_bridge_get_plugin_function_param_name(
    _index: c_int,
    _param_index: c_int,
) -> *const c_char {
    std::ptr::null()
}
pub unsafe fn oxphp_bridge_get_plugin_function_param_type(
    _index: c_int,
    _param_index: c_int,
) -> c_int {
    0
}
pub unsafe fn oxphp_bridge_get_plugin_function_param_optional(
    _index: c_int,
    _param_index: c_int,
) -> c_int {
    0
}

// ─── Method Dispatch ────────────────────────────────────────

pub unsafe fn oxphp_bridge_set_method_dispatch(
    _dispatch: Option<
        unsafe extern "C" fn(
            class_index: u32,
            method_name: *const c_char,
            args: *mut c_void,
            argc: u32,
            retval: *mut c_void,
            rust_data: *mut c_void,
            this_zval: *mut c_void,
        ) -> c_int,
    >,
) {
}

// ─── Object property access ─────────────────────────────────

pub unsafe fn oxphp_object_read_property(
    _object_zval: *mut c_void,
    _property_name: *const c_char,
) -> *mut c_void {
    std::ptr::null_mut()
}

pub unsafe fn oxphp_zval_is_null_or_unset(_zval_ptr: *const c_void) -> c_int {
    1
}

pub unsafe fn oxphp_zval_copy_to_retval(_src_zval: *const c_void, _dst_zval: *mut c_void) {}

// ─── Storage Callbacks ──────────────────────────────────────

pub unsafe fn oxphp_bridge_set_storage_callbacks(
    _create_fn: Option<unsafe extern "C" fn(class_index: u32) -> *mut c_void>,
    _drop_fn: Option<unsafe extern "C" fn(class_index: u32, rust_data: *mut c_void)>,
    _clone_fn: Option<
        unsafe extern "C" fn(class_index: u32, rust_data: *mut c_void) -> *mut c_void,
    >,
) {
}

// ─── Exception Bridge ───────────────────────────────────────

pub unsafe fn oxphp_throw_exception(
    _class_fqn: *const c_char,
    _message: *const c_char,
    _code: i64,
) {
}
pub unsafe fn oxphp_exception_pending() -> c_int {
    0
}
pub unsafe fn oxphp_throw_arg_count_error(_min_args: u32, _max_args: u32) {}
pub unsafe fn oxphp_throw_arg_type_error(_args: *mut c_void, _idx: u32, _expected: u32) {}
pub unsafe fn oxphp_exception_get(
    _class_out: *mut *const c_char,
    _message_out: *mut *const c_char,
    _code_out: *mut i64,
) {
}
pub unsafe fn oxphp_exception_clear() {}

// ── Shared\* synchronous invoke shims ──────────────

#[allow(clippy::missing_safety_doc)]
pub unsafe fn oxphp_shared_invoke_0_portbuf(
    _callable: *mut c_void,
    _out_ret_buf: *mut *mut u8,
    _out_ret_len: *mut usize,
    _out_retained_entry: *mut *const c_void,
) -> c_int {
    -1
}

#[allow(clippy::missing_safety_doc)]
pub unsafe fn oxphp_shared_invoke_byref_1_portbuf(
    _callable: *mut c_void,
    _state_buf: *const u8,
    _state_len: usize,
    _new_state_buf: *mut *mut u8,
    _new_state_len: *mut usize,
    _out_ret_buf: *mut *mut u8,
    _out_ret_len: *mut usize,
    _did_mutate: *mut c_int,
    _out_retained_state: *mut *mut c_void,
    _out_retained_ret: *mut *mut c_void,
) -> c_int {
    -1
}

#[allow(clippy::missing_safety_doc)]
pub unsafe fn oxphp_shared_free_zval_guarded(_p: *mut c_void) -> c_int {
    // host mock: no zval ever materialised, so nothing to free.
    if MOCK_DEFERRED_BAILOUT.get() {
        return OXPHP_SHARED_INVOKE_BAILOUT;
    }
    0
}

#[allow(clippy::missing_safety_doc)]
pub unsafe fn oxphp_shared_invoke_2_ret_stop(
    _callable: *mut c_void,
    _key_kind: c_int,
    _key_int: i64,
    _key_ptr: *const u8,
    _key_len: usize,
    _val_buf: *const u8,
    _val_len: usize,
) -> c_int {
    0 // host stub: continue iteration
}

#[allow(clippy::missing_safety_doc)]
pub unsafe fn oxphp_shared_map_cursor_alloc(
    _out_zv: *mut c_void,
    _state_ptr: *mut c_void,
) -> c_int {
    -1 // host cannot construct PHP objects
}

pub const OXPHP_SHARED_INVOKE_OK: c_int = 0;
pub const OXPHP_SHARED_INVOKE_PHP_THREW: c_int = 1;
pub const OXPHP_SHARED_INVOKE_SKIPPED: c_int = 2;
pub const OXPHP_SHARED_INVOKE_BAD_CALLABLE: c_int = -1;
pub const OXPHP_SHARED_INVOKE_BAD_RETURN: c_int = -2;
pub const OXPHP_SHARED_INVOKE_BAILOUT: c_int = -4;

// ── Shared\Pool bridge (host mock) ───────────────────────
// Host tests cannot invoke PHP, so every factory/body path fails
// immediately unless a test hands the factory a slot to return, and
// `$destroy` does nothing unless a test hands it a hook. Tests that need
// a callable to actually run must live under feature=php (docker).
type MockPoolDestroy = Box<dyn FnMut(*mut c_void) -> c_int>;
type MockPoolPark = Box<dyn FnMut(u64) -> c_int>;

thread_local! {
    static MOCK_POOL_HEAP_CALLS: std::cell::Cell<u64> = const { std::cell::Cell::new(0) };
    static MOCK_POOL_FACTORY_SLOT: std::cell::Cell<usize> = const { std::cell::Cell::new(0) };
    static MOCK_POOL_DESTROY: std::cell::RefCell<Option<MockPoolDestroy>> =
        const { std::cell::RefCell::new(None) };
    static MOCK_POOL_PARK: std::cell::RefCell<Option<MockPoolPark>> =
        const { std::cell::RefCell::new(None) };
    static MOCK_DEFERRED_BAILOUT: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
    static MOCK_OUT_OF_MEMORY: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
    static MOCK_POOL_DESTROY_FCC: std::cell::Cell<usize> = const { std::cell::Cell::new(0) };
}

/// Host tests: the engine's note that the calling thread ran out of memory,
/// which a destroy hook sets to stand for running out in `$destroy`.
#[cfg(test)]
pub fn mock_set_out_of_memory(on: bool) {
    MOCK_OUT_OF_MEMORY.set(on);
}

/// Host tests: the `$destroy` handle the calling thread's last guarded
/// destroy was given; null means the slot was freed without one.
#[cfg(test)]
pub fn mock_pool_last_destroy_fcc() -> *mut c_void {
    MOCK_POOL_DESTROY_FCC.with(|f| f.get()) as *mut c_void
}

/// Host tests: run `hook` as the fiber park of a saturated acquire on the
/// calling thread, given the microseconds asked for. What it returns is what
/// the guarded park returns, and `OXPHP_SHARED_INVOKE_BAILOUT` stands for a
/// bailout that ended the park. `None` restores the default: nothing to park,
/// so the acquire waits on the thread.
#[cfg(test)]
pub fn mock_pool_park(hook: Option<MockPoolPark>) {
    MOCK_POOL_PARK.with(|h| *h.borrow_mut() = hook);
}

/// Host tests: run `hook` as the calling thread's `$destroy`, given the
/// slot being destroyed. What it returns is what the guarded destroy helper
/// returns, and `OXPHP_SHARED_INVOKE_BAILOUT` stands for a bailout that
/// ended `$destroy`. `None` restores the default.
#[cfg(test)]
pub fn mock_pool_destroy(hook: Option<MockPoolDestroy>) {
    MOCK_POOL_DESTROY.with(|h| *h.borrow_mut() = hook);
}

fn run_mock_pool_destroy(slot: *mut c_void) -> c_int {
    // Out of the cell while it runs, so a hook that gets a slot destroyed
    // itself does not find the cell borrowed: that one runs as the default.
    let Some(mut hook) = MOCK_POOL_DESTROY.with(|h| h.borrow_mut().take()) else {
        return 0;
    };
    let rc = hook(slot);
    MOCK_POOL_DESTROY.with(|h| {
        h.borrow_mut().get_or_insert(hook);
    });
    rc
}

/// Host tests: make the calling thread's factory calls succeed with
/// `slot`; null restores the failure.
#[cfg(test)]
pub fn mock_pool_factory_mints(slot: *mut c_void) {
    MOCK_POOL_FACTORY_SLOT.with(|s| s.set(slot as usize));
}

/// Host tests: how many pool bridge calls that would touch the PHP heap
/// (`fcc_free_guarded`, `slot_free`, `destroy_invoke`) the calling thread made.
#[cfg(test)]
pub fn mock_pool_heap_calls() -> u64 {
    MOCK_POOL_HEAP_CALLS.with(|c| c.get())
}

fn count_pool_heap_call() {
    MOCK_POOL_HEAP_CALLS.with(|c| c.set(c.get() + 1));
}

pub unsafe fn oxphp_pool_fcc_new(
    _callable_zval: *mut c_void,
    _out_fcc_heap: *mut *mut c_void,
) -> c_int {
    -1
}
/// As under OXPHP_SHARED_RUN_GUARDED: refused while a bailout is held back.
pub unsafe fn oxphp_pool_fcc_free_guarded(_fcc_heap: *mut c_void) -> c_int {
    if MOCK_DEFERRED_BAILOUT.get() {
        return OXPHP_SHARED_INVOKE_BAILOUT;
    }
    count_pool_heap_call();
    0
}
pub unsafe fn oxphp_pool_factory_invoke(
    _fcc_heap: *mut c_void,
    out_slot_zv_heap: *mut *mut c_void,
) -> c_int {
    let slot = MOCK_POOL_FACTORY_SLOT.with(|s| s.get());
    if slot == 0 {
        return -1;
    }
    unsafe { *out_slot_zv_heap = slot as *mut c_void };
    0
}
pub unsafe fn oxphp_pool_body_invoke(
    _body_callable_zv: *mut c_void,
    _slot_zv_heap: *mut c_void,
    _user_out_zv: *mut c_void,
) -> c_int {
    -1
}
pub unsafe fn oxphp_pool_slot_to_user(_slot_zv_heap: *mut c_void, _user_out_zv: *mut c_void) {}
pub unsafe fn oxphp_pool_slot_free(_slot_zv_heap: *mut c_void) {
    count_pool_heap_call();
}
/// As under OXPHP_SHARED_RUN_GUARDED: a bailout the hook stands for is held
/// back, and while one is, the call is refused without running anything.
/// Running out of memory holds none back, and a slot after it is freed
/// without `$destroy`.
pub unsafe fn oxphp_pool_destroy_invoke_guarded(
    destroy_fcc_heap: *mut c_void,
    slot_zv_heap: *mut c_void,
) -> c_int {
    if MOCK_DEFERRED_BAILOUT.get() {
        return OXPHP_SHARED_INVOKE_BAILOUT;
    }
    MOCK_POOL_DESTROY_FCC.with(|f| f.set(destroy_fcc_heap as usize));
    count_pool_heap_call();
    if MOCK_OUT_OF_MEMORY.get() {
        return OXPHP_SHARED_INVOKE_SKIPPED;
    }
    let rc = run_mock_pool_destroy(slot_zv_heap);
    if rc == OXPHP_SHARED_INVOKE_BAILOUT && !MOCK_OUT_OF_MEMORY.get() {
        MOCK_DEFERRED_BAILOUT.set(true);
    }
    rc
}

/// As under OXPHP_SHARED_RUN_GUARDED, like the guarded destroy helper above.
pub unsafe fn oxphp_pool_park_guarded(duration_us: u64) -> c_int {
    if MOCK_DEFERRED_BAILOUT.get() {
        return OXPHP_SHARED_INVOKE_BAILOUT;
    }
    let Some(mut hook) = MOCK_POOL_PARK.with(|h| h.borrow_mut().take()) else {
        return 0;
    };
    let rc = hook(duration_us);
    MOCK_POOL_PARK.with(|h| {
        h.borrow_mut().get_or_insert(hook);
    });
    if rc == OXPHP_SHARED_INVOKE_BAILOUT {
        MOCK_DEFERRED_BAILOUT.set(true);
    }
    rc
}

pub unsafe fn oxphp_bridge_out_of_memory() -> c_int {
    c_int::from(MOCK_OUT_OF_MEMORY.get())
}

pub unsafe fn oxphp_bridge_deferred_bailout_pending() -> c_int {
    c_int::from(MOCK_DEFERRED_BAILOUT.get())
}

/// Host tests: take the bailout the guarded destroy helper is holding back
/// on this thread, as the code that raises it again or recovers from it
/// would. Returns whether one was held back.
#[cfg(test)]
pub fn mock_take_deferred_bailout() -> bool {
    MOCK_DEFERRED_BAILOUT.replace(false)
}

/// Host tests: hold a bailout back on this thread, as a guarded helper that
/// caught one does.
#[cfg(test)]
pub fn mock_hold_deferred_bailout() {
    MOCK_DEFERRED_BAILOUT.set(true);
}

pub unsafe fn oxphp_shared_pool_handle_alloc(
    _out_zv: *mut c_void,
    _pool_id: u64,
    _owner_tid: u64,
    _slot_zv_heap: *mut c_void,
) -> c_int {
    -1
}

// ── Worker class accessors (mock state) ──
//
// Mirror the C accessors declared in `src/php/bindings/common.rs`. These are
// real `extern "C"` exports (gated to host builds only — see
// `src/bridge/mod.rs`) so tests can call them through the FFI boundary if
// desired and so the symbols satisfy any host code that links against them.

use std::cell::Cell;

thread_local! {
    static WORKER_START_TIME: Cell<f64> = const { Cell::new(0.0) };
    static REQUESTS_DONE: Cell<u64> = const { Cell::new(0) };
}

#[no_mangle]
pub unsafe extern "C" fn oxphp_bridge_set_worker_start_time(t: f64) {
    WORKER_START_TIME.with(|c| c.set(t));
}

#[no_mangle]
pub unsafe extern "C" fn oxphp_bridge_get_worker_start_time() -> f64 {
    WORKER_START_TIME.with(|c| c.get())
}

#[no_mangle]
pub unsafe extern "C" fn oxphp_bridge_increment_requests_done() -> u64 {
    REQUESTS_DONE.with(|c| {
        let v = c.get() + 1;
        c.set(v);
        v
    })
}

#[no_mangle]
pub unsafe extern "C" fn oxphp_bridge_get_requests_done() -> u64 {
    REQUESTS_DONE.with(|c| c.get())
}

#[no_mangle]
pub unsafe extern "C" fn oxphp_bridge_get_rss_bytes() -> u64 {
    /* Mock returns a plausible non-zero value for tests that just assert > 0.
     * Tests that check exact bytes must run under Docker against the real
     * accessor. */
    1024 * 1024
}

#[no_mangle]
pub unsafe extern "C" fn oxphp_bridge_get_max_memory_bytes() -> u64 {
    0
}

// Cancellation reason API (mock).

use std::sync::atomic::{AtomicBool, AtomicPtr, AtomicU8, Ordering};

static MOCK_CANCEL_PTR: AtomicPtr<AtomicU8> = AtomicPtr::new(std::ptr::null_mut());
static MOCK_VM_INTERRUPT: AtomicU8 = AtomicU8::new(0);

#[allow(clippy::missing_safety_doc)]
pub unsafe extern "C" fn oxphp_bridge_set_cancel_ptr(ptr: *const AtomicU8) {
    MOCK_CANCEL_PTR.store(ptr as *mut AtomicU8, Ordering::Relaxed);
}

#[allow(clippy::missing_safety_doc)]
pub unsafe extern "C" fn oxphp_bridge_get_cancel_reason() -> u8 {
    let p = MOCK_CANCEL_PTR.load(Ordering::Relaxed);
    if p.is_null() {
        0
    } else {
        (*p).load(Ordering::Relaxed)
    }
}

#[allow(clippy::missing_safety_doc)]
pub unsafe extern "C" fn oxphp_bridge_set_cancel_reason(reason: u8) -> bool {
    let p = MOCK_CANCEL_PTR.load(Ordering::Relaxed);
    if p.is_null() || reason == 0 {
        return false;
    }
    let expected = 0u8;
    (*p).compare_exchange(expected, reason, Ordering::Relaxed, Ordering::Relaxed)
        .is_ok()
}

#[allow(clippy::missing_safety_doc)]
pub unsafe extern "C" fn oxphp_bridge_vm_interrupt_addr() -> *mut u8 {
    &MOCK_VM_INTERRUPT as *const _ as *mut u8
}

#[allow(clippy::missing_safety_doc)]
pub unsafe extern "C" fn oxphp_bridge_set_vm_interrupt_addr(_addr: *mut std::os::raw::c_void) {}

#[allow(clippy::missing_safety_doc)]
pub unsafe extern "C" fn oxphp_bridge_request_interrupt() {
    MOCK_VM_INTERRUPT.store(1, Ordering::Relaxed);
}

#[allow(clippy::missing_safety_doc)]
pub unsafe extern "C" fn oxphp_bridge_request_interrupt_at(_addr: *mut std::os::raw::c_void) {
    MOCK_VM_INTERRUPT.store(1, Ordering::Relaxed);
}

static MOCK_DRAINING: AtomicBool = AtomicBool::new(false);
static MOCK_DRAIN_HARD: AtomicBool = AtomicBool::new(false);

#[allow(clippy::missing_safety_doc)]
pub unsafe extern "C" fn oxphp_bridge_set_draining() {
    MOCK_DRAINING.store(true, Ordering::Relaxed);
}

#[allow(clippy::missing_safety_doc)]
pub unsafe extern "C" fn oxphp_bridge_is_draining() -> bool {
    MOCK_DRAINING.load(Ordering::Relaxed)
}

#[allow(clippy::missing_safety_doc)]
pub unsafe extern "C" fn oxphp_bridge_set_drain_hard() {
    MOCK_DRAIN_HARD.store(true, Ordering::Relaxed);
}

#[allow(clippy::missing_safety_doc)]
pub unsafe extern "C" fn oxphp_capture_vm_interrupt() {}

#[allow(clippy::missing_safety_doc)]
pub unsafe extern "C" fn oxphp_bridge_get_worker_id() -> std::os::raw::c_int {
    0
}

#[allow(clippy::missing_safety_doc)]
pub unsafe extern "C" fn oxphp_bridge_set_tick_ptr(_ptr: *const std::sync::atomic::AtomicU64) {}

/// Mirrors `ffi::oxphp_bridge_get_runtime_hooks`. A host build has no PHP and
/// therefore installs no hooks, so the honest answer is the empty list.
pub unsafe fn oxphp_bridge_get_runtime_hooks() -> *const c_char {
    c"".as_ptr()
}

#[cfg(test)]
mod worker_class_mock_tests {
    use super::*;

    #[test]
    fn worker_start_time_round_trip() {
        unsafe {
            oxphp_bridge_set_worker_start_time(123.456);
        }
        let v = unsafe { oxphp_bridge_get_worker_start_time() };
        assert!((v - 123.456).abs() < 1e-9);
    }

    #[test]
    fn increment_requests_done_is_monotonic() {
        REQUESTS_DONE.with(|c| c.set(0));
        unsafe {
            oxphp_bridge_increment_requests_done();
            oxphp_bridge_increment_requests_done();
            oxphp_bridge_increment_requests_done();
        }
        assert_eq!(unsafe { oxphp_bridge_get_requests_done() }, 3);
    }

    #[test]
    fn get_rss_bytes_is_nonzero() {
        assert!(unsafe { oxphp_bridge_get_rss_bytes() } > 0);
    }
}
