#ifndef OXPHP_BRIDGE_H
#define OXPHP_BRIDGE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ─── Return Type Constants ─────────────────────────────────────
 * Bridge-level type tags for method/function return types.
 * These are OxPHP constants, NOT PHP's IS_* — the C SAPI maps them
 * to the correct Zend type codes at registration time.
 * 0 means "no return type declared". */
#define OXPHP_RT_NONE     0
#define OXPHP_RT_NULL     1
#define OXPHP_RT_BOOL     2
#define OXPHP_RT_INT      3
#define OXPHP_RT_FLOAT    4
#define OXPHP_RT_STRING   5
#define OXPHP_RT_ARRAY    6
#define OXPHP_RT_OBJECT   7
#define OXPHP_RT_MIXED    8
#define OXPHP_RT_VOID     9
#define OXPHP_RT_CALLABLE 10
#define OXPHP_RT_ITERABLE 11
#define OXPHP_RT_NEVER    12
#define OXPHP_RT_FALSE    13
#define OXPHP_RT_TRUE     14
#define OXPHP_RT_SELF     15
#define OXPHP_RT_STATIC   16
#define OXPHP_RT_PARENT   17

/**
 * OxPHP Bridge Library
 *
 * Shared C library with __thread TLS that both Rust and PHP link against.
 * This is the ONLY way to share per-request state between Rust and the
 * PHP extension — direct __thread vars in Rust are invisible to dlopen'd
 * PHP extensions.
 */

/** Per-request context stored in __thread TLS.
 *
 * Field ordering is cache-line optimized:
 * - Hot fields (accessed every ub_write, ~per opcode) come first so they
 *   share a single 64-byte cache line.
 * - Warm fields (accessed once per request) follow.
 * - Cold fields (worker-mode config, set once per thread) are last. */
typedef struct {
    /* ── Hot: accessed every ub_write (~per PHP opcode) ───── */

    _Atomic(uint8_t)* cancel_ptr;    /* into Arc<CancellationState>; NULL outside request */
    void* vm_interrupt_addr;         /* &EG(vm_interrupt); NULL until first php_request_startup */

    /* ── Warm: accessed once per request ─────────────────── */

    /** Request start time (Unix epoch, microseconds). */
    double request_time;

    /** Whether streaming mode is active. */
    bool stream_mode;

    /** Whether headers have been sent (streaming mode). */
    bool headers_sent;

    /** Whether oxphp_finish_request() was called. */
    bool finished;

    /** Whether oxphp_finish_request() has begun and no fatal has ended it
     *  before `finished`. Set before it closes the output buffers, which
     *  flush the response under ob_implicit_flush(), so it is up for every
     *  flush the call makes; `finished` is up only for its last. */
    bool finishing;

    /** Hex request ID (64 chars + null). */
    char request_id[65];

    /** Worker thread index. */
    int32_t worker_id;

    /* ── Cold: worker mode config (set once per thread) ──── */

    /** Whether this thread is in worker mode (persistent PHP worker). */
    int worker_mode;

    /** Number of requests completed by this worker (worker mode). */
    uint64_t requests_done;

    /** Max memory in bytes before worker recycle (0 = unlimited).
     *  Pre-computed from MB to avoid per-request multiplication. */
    uint64_t max_memory_bytes;

    /** Exit reason for worker mode (0=shutdown, 1=scheduled, 2=max_memory, 3=error),
     *  written by the serve loop as it leaves. 0 after a fatal that took the loop
     *  with it. */
    uint8_t exit_reason;

    /** PHP memory usage the serve loop measured when it found the worker past
     *  max_memory_bytes. Meaningful only alongside exit_reason 2. */
    uint64_t exit_memory_bytes;

    /** Whether an exit has been scheduled for this worker, by
     *  Worker::scheduleExit() or by the runtime. Once true, the worker takes no
     *  new request; exit_planned says when its loop leaves. */
    bool exit_scheduled;

    /** Whether every exit scheduled so far was the application's own
     *  (Worker::scheduleExit()), which lets the requests in flight finish. One the
     *  runtime schedules clears it: the thread's state is broken, and what is
     *  parked on it is ended at once. */
    bool exit_planned;

    /** Whether the current handler invocation failed (bailout/fatal error). */
    bool handler_failed;

    /** Consecutive handler errors (bailout). Resets on success, worker exits at threshold. */
    uint32_t consecutive_errors;

    /** Whether this thread is an async worker (not a request worker). */
    int is_async_worker;

    /** OS thread spawn time as unix seconds (float).
     *  Set ONCE per thread by Rust at thread boot via
     *  oxphp_bridge_set_worker_start_time(); preserved across all
     *  per-request resets (oxphp_bridge_reset_request_ctx). Zero before
     *  the setter is called (e.g. CLI without OxPHP host). */
    double worker_start_time;
} oxphp_ctx_t;

/**
 * Initialize the thread-local context with default values.
 * Must be called at the start of each request, BEFORE php_request_startup().
 */
void oxphp_bridge_init_ctx(void);

/**
 * Clear the thread-local context.
 * Must be called after php_request_shutdown().
 */
void oxphp_bridge_clear_ctx(void);

/** Get pointer to the thread-local context (read/write). */
oxphp_ctx_t *oxphp_bridge_get_ctx(void);

/** Set the request ID (copies up to 64 chars). */
void oxphp_bridge_set_request_id(const char *id);

/** Get the request ID (returns pointer into TLS — valid until clear_ctx). */
const char *oxphp_bridge_get_request_id(void);

/** Set the worker ID. */
void oxphp_bridge_set_worker_id(int32_t id);

/** Get the worker ID. */
int32_t oxphp_bridge_get_worker_id(void);

/** Set request start time. */
void oxphp_bridge_set_request_time(double time);

/** Get request start time. */
double oxphp_bridge_get_request_time(void);

/** Set worker thread spawn time. Called once per thread at boot. */
void oxphp_bridge_set_worker_start_time(double time);

/** Get worker thread spawn time. */
double oxphp_bridge_get_worker_start_time(void);

/** Set streaming mode. */
void oxphp_bridge_set_stream_mode(bool mode);

/** Check if streaming mode is active. */
bool oxphp_bridge_is_streaming(void);

/** Mark request as finished (oxphp_finish_request). */
void oxphp_bridge_set_finished(bool finished);

/** Check if request is finished. */
bool oxphp_bridge_is_finished(void);

/** Mark that oxphp_finish_request() has begun; see `finishing`. */
void oxphp_bridge_set_finishing(bool finishing);

/** Whether oxphp_finish_request() has begun. */
bool oxphp_bridge_is_finishing(void);

/** Mark headers as sent (streaming mode). */
void oxphp_bridge_set_headers_sent(bool sent);

/** Check if headers have been sent. */
bool oxphp_bridge_get_headers_sent(void);

/* ─── Plugin Function Registry (global, NOT __thread) ─────────── */

/** Register a plugin function (called by Rust after plugin init). */
void oxphp_bridge_register_plugin_fn(const char* name, int required_params, int total_params);

/** Get number of registered plugin functions. */
int oxphp_bridge_get_plugin_fn_count(void);

/** Get plugin function name by index. */
const char* oxphp_bridge_get_plugin_fn_name(int index);

/** Get plugin function required param count by index. */
int oxphp_bridge_get_plugin_fn_required(int index);

/** Get plugin function total param count by index. */
int oxphp_bridge_get_plugin_fn_total(int index);

/* ─── Plugin Class Registry (global, NOT __thread) ──────────── */

/** Register a class definition. Returns handle (index) for subsequent calls. */
int oxphp_bridge_register_class(const char *fqn, const char *parent_fqn, uint32_t flags);

/** Add an interface implementation to a class. */
void oxphp_bridge_class_implements(int class_handle, const char *interface_fqn);

/** Add a property to a class. default_value may be NULL. */
void oxphp_bridge_class_add_property(int class_handle, const char *name,
    uint32_t visibility, uint32_t modifiers, int type_info, const char *default_value);

/** Add a constant to a class. */
void oxphp_bridge_class_add_constant(int class_handle, const char *name,
    uint32_t visibility, const char *value);

/** Add a method to a class. return_type: OXPHP_RT_* constant (0 = no type info).
 *  param_names/types/optional/defaults are parallel arrays of length total_params. They
 *  may be NULL when total_params == 0. param_defaults[i] is the PHP literal of the
 *  parameter's default value, NULL for a parameter without one. Names and defaults
 *  are strdup'd by the bridge. */
void oxphp_bridge_class_add_method(int class_handle, const char *name,
    uint32_t visibility, uint32_t flags, int required_params, int total_params, int is_variadic,
    int return_type, int return_nullable,
    const char * const *param_names,
    const int *param_types,
    const int *param_optional,
    const char * const *param_defaults);

/** Enable custom object storage for a class. */
void oxphp_bridge_class_enable_custom_object(int class_handle);

/** Get number of registered plugin classes. */
int oxphp_bridge_get_plugin_class_count(void);

/** Get class FQN by index. */
const char *oxphp_bridge_get_class_fqn(int index);

/** Get class parent FQN (NULL if none). */
const char *oxphp_bridge_get_class_parent(int index);

/** Get class flags. */
uint32_t oxphp_bridge_get_class_flags(int index);

/** Get whether class has custom object storage. */
int oxphp_bridge_get_class_has_custom_object(int index);

/** Interface count for a class. */
int oxphp_bridge_get_class_interface_count(int index);

/** Get interface FQN by class + interface index. */
const char *oxphp_bridge_get_class_interface_fqn(int class_index, int iface_index);

/** Property count for a class. */
int oxphp_bridge_get_class_property_count(int index);

/** Get property name by class + property index. */
const char *oxphp_bridge_get_class_property_name(int class_index, int prop_index);

/** Get property visibility. */
uint32_t oxphp_bridge_get_class_property_visibility(int class_index, int prop_index);

/** Get property modifiers. */
uint32_t oxphp_bridge_get_class_property_modifiers(int class_index, int prop_index);

/** Get property default value (NULL if none). */
const char *oxphp_bridge_get_class_property_default(int class_index, int prop_index);

/** Constant count for a class. */
int oxphp_bridge_get_class_constant_count(int index);

/** Get constant name. */
const char *oxphp_bridge_get_class_constant_name(int class_index, int const_index);

/** Get constant visibility. */
uint32_t oxphp_bridge_get_class_constant_visibility(int class_index, int const_index);

/** Get constant value string. */
const char *oxphp_bridge_get_class_constant_value(int class_index, int const_index);

/** Method count for a class. */
int oxphp_bridge_get_class_method_count(int index);

/** Get method name. */
const char *oxphp_bridge_get_class_method_name(int class_index, int method_index);

/** Get method visibility. */
uint32_t oxphp_bridge_get_class_method_visibility(int class_index, int method_index);

/** Get method flags. */
uint32_t oxphp_bridge_get_class_method_flags(int class_index, int method_index);

/** Get method required param count. */
int oxphp_bridge_get_class_method_required(int class_index, int method_index);

/** Get method total param count. */
int oxphp_bridge_get_class_method_total(int class_index, int method_index);

/** Get whether method is variadic. */
int oxphp_bridge_get_class_method_is_variadic(int class_index, int method_index);

/** Get method return type (OXPHP_RT_* constant, 0 = no type). */
int oxphp_bridge_get_class_method_return_type(int class_index, int method_index);

/** Get method return nullable flag. */
int oxphp_bridge_get_class_method_return_nullable(int class_index, int method_index);

/** Get class method parameter name (NULL if none). */
const char *oxphp_bridge_get_class_method_param_name(int class_index, int method_index, int param_index);

/** Get class method parameter type (OXPHP_RT_* constant, 0 = no type). */
int oxphp_bridge_get_class_method_param_type(int class_index, int method_index, int param_index);

/** Get class method parameter optional flag (1 = optional). */
int oxphp_bridge_get_class_method_param_optional(int class_index, int method_index, int param_index);

/** Get class method parameter default as a PHP literal (NULL if none). */
const char *oxphp_bridge_get_class_method_param_default(int class_index, int method_index, int param_index);

/* ─── Plugin Interface Registry (global, NOT __thread) ──────── */

/** Register an interface. Returns handle (index). parent_fqn may be NULL. */
int oxphp_bridge_register_interface(const char *fqn, const char *parent_fqn);

/** Add a method to an interface. return_type: OXPHP_RT_* constant (0 = no type info).
 *  param_names/types/optional/defaults are parallel arrays of length total_params. May be
 *  NULL when total_params == 0. param_defaults[i] is the PHP literal of the parameter's
 *  default value, NULL for a parameter without one. Names and defaults are strdup'd by
 *  the bridge. */
void oxphp_bridge_interface_add_method(int iface_handle, const char *name,
    uint32_t flags, int required_params, int total_params, int is_variadic,
    int return_type, int return_nullable,
    const char * const *param_names,
    const int *param_types,
    const int *param_optional,
    const char * const *param_defaults);

/** Add a constant to an interface. */
void oxphp_bridge_interface_add_constant(int iface_handle, const char *name,
    uint32_t visibility, const char *value);

/** Get interface count. */
int oxphp_bridge_get_plugin_interface_count(void);

/** Get interface FQN. */
const char *oxphp_bridge_get_interface_fqn(int index);

/** Get interface parent FQN (NULL if none). */
const char *oxphp_bridge_get_interface_parent(int index);

/** Method count for an interface. */
int oxphp_bridge_get_interface_method_count(int index);

/** Get interface method name. */
const char *oxphp_bridge_get_interface_method_name(int iface_index, int method_index);

/** Get interface method flags. */
uint32_t oxphp_bridge_get_interface_method_flags(int iface_index, int method_index);

/** Get interface method required params. */
int oxphp_bridge_get_interface_method_required(int iface_index, int method_index);

/** Get interface method total params. */
int oxphp_bridge_get_interface_method_total(int iface_index, int method_index);

/** Get interface method is_variadic. */
int oxphp_bridge_get_interface_method_is_variadic(int iface_index, int method_index);

/** Get interface method return type (OXPHP_RT_* constant, 0 = no type). */
int oxphp_bridge_get_interface_method_return_type(int iface_index, int method_index);

/** Get interface method return nullable flag. */
int oxphp_bridge_get_interface_method_return_nullable(int iface_index, int method_index);

/** Get interface method parameter name (NULL if none). */
const char *oxphp_bridge_get_interface_method_param_name(int iface_index, int method_index, int param_index);

/** Get interface method parameter type (OXPHP_RT_* constant, 0 = no type). */
int oxphp_bridge_get_interface_method_param_type(int iface_index, int method_index, int param_index);

/** Get interface method parameter optional flag (1 = optional). */
int oxphp_bridge_get_interface_method_param_optional(int iface_index, int method_index, int param_index);

/** Get interface method parameter default as a PHP literal (NULL if none). */
const char *oxphp_bridge_get_interface_method_param_default(int iface_index, int method_index, int param_index);

/** Constant count for an interface. */
int oxphp_bridge_get_interface_constant_count(int index);

/** Get interface constant name. */
const char *oxphp_bridge_get_interface_constant_name(int iface_index, int const_index);

/** Get interface constant visibility. */
uint32_t oxphp_bridge_get_interface_constant_visibility(int iface_index, int const_index);

/** Get interface constant value. */
const char *oxphp_bridge_get_interface_constant_value(int iface_index, int const_index);

/* ─── Plugin Enum Registry (global, NOT __thread) ───────────── */

/** Register an enum. backing_type: 0=unit, 4=IS_LONG, 6=IS_STRING. Returns handle. */
int oxphp_bridge_register_enum(const char *fqn, int backing_type);

/** Add an interface implementation to an enum. */
void oxphp_bridge_enum_implements(int enum_handle, const char *interface_fqn);

/** Add a case to an enum. value may be NULL for unit enums. */
void oxphp_bridge_enum_add_case(int enum_handle, const char *name, const char *value);

/** Add a method to an enum. return_type: OXPHP_RT_* constant (0 = no type info).
 *  param_names/types/optional/defaults are parallel arrays of length total_params. May be
 *  NULL when total_params == 0. param_defaults[i] is the PHP literal of the parameter's
 *  default value, NULL for a parameter without one. Names and defaults are strdup'd by
 *  the bridge. */
void oxphp_bridge_enum_add_method(int enum_handle, const char *name,
    uint32_t flags, int required_params, int total_params, int is_variadic,
    int return_type, int return_nullable,
    const char * const *param_names,
    const int *param_types,
    const int *param_optional,
    const char * const *param_defaults);

/** Get enum count. */
int oxphp_bridge_get_plugin_enum_count(void);

/** Get enum FQN. */
const char *oxphp_bridge_get_enum_fqn(int index);

/** Get enum backing type. */
int oxphp_bridge_get_enum_backing_type(int index);

/** Interface count for an enum. */
int oxphp_bridge_get_enum_interface_count(int index);

/** Get enum interface FQN. */
const char *oxphp_bridge_get_enum_interface_fqn(int enum_index, int iface_index);

/** Case count for an enum. */
int oxphp_bridge_get_enum_case_count(int index);

/** Get enum case name. */
const char *oxphp_bridge_get_enum_case_name(int enum_index, int case_index);

/** Get enum case value (NULL for unit enums). */
const char *oxphp_bridge_get_enum_case_value(int enum_index, int case_index);

/** Method count for an enum. */
int oxphp_bridge_get_enum_method_count(int index);

/** Get enum method name. */
const char *oxphp_bridge_get_enum_method_name(int enum_index, int method_index);

/** Get enum method flags. */
uint32_t oxphp_bridge_get_enum_method_flags(int enum_index, int method_index);

/** Get enum method required params. */
int oxphp_bridge_get_enum_method_required(int enum_index, int method_index);

/** Get enum method total params. */
int oxphp_bridge_get_enum_method_total(int enum_index, int method_index);

/** Get enum method is_variadic. */
int oxphp_bridge_get_enum_method_is_variadic(int enum_index, int method_index);

/** Get enum method return type (OXPHP_RT_* constant, 0 = no type). */
int oxphp_bridge_get_enum_method_return_type(int enum_index, int method_index);

/** Get enum method return nullable flag. */
int oxphp_bridge_get_enum_method_return_nullable(int enum_index, int method_index);

/** Get enum method parameter name (NULL if none). */
const char *oxphp_bridge_get_enum_method_param_name(int enum_index, int method_index, int param_index);

/** Get enum method parameter type (OXPHP_RT_* constant, 0 = no type). */
int oxphp_bridge_get_enum_method_param_type(int enum_index, int method_index, int param_index);

/** Get enum method parameter optional flag (1 = optional). */
int oxphp_bridge_get_enum_method_param_optional(int enum_index, int method_index, int param_index);

/** Get enum method parameter default as a PHP literal (NULL if none). */
const char *oxphp_bridge_get_enum_method_param_default(int enum_index, int method_index, int param_index);

/* ─── Plugin Attribute Registry (global, NOT __thread) ──────── */

/** Register an attribute. targets is bitmask of Attribute::TARGET_*. Returns handle. */
int oxphp_bridge_register_attribute(const char *fqn, uint32_t targets, int is_repeatable);

/** Add a parameter to an attribute. */
void oxphp_bridge_attribute_add_param(int attr_handle, const char *name,
    int type_info, int is_required, const char *default_value);

/** Add a property to an attribute (for attributes that are also classes). */
void oxphp_bridge_attribute_add_property(int attr_handle, const char *name,
    int type_info, uint32_t visibility);

/** Get attribute count. */
int oxphp_bridge_get_plugin_attribute_count(void);

/** Get attribute FQN. */
const char *oxphp_bridge_get_attribute_fqn(int index);

/** Get attribute targets bitmask. */
uint32_t oxphp_bridge_get_attribute_targets(int index);

/** Get whether attribute is repeatable. */
int oxphp_bridge_get_attribute_is_repeatable(int index);

/** Param count for an attribute. */
int oxphp_bridge_get_attribute_param_count(int index);

/** Get attribute param name. */
const char *oxphp_bridge_get_attribute_param_name(int attr_index, int param_index);

/** Get attribute param is_required. */
int oxphp_bridge_get_attribute_param_is_required(int attr_index, int param_index);

/** Get attribute param default value (NULL if none). */
const char *oxphp_bridge_get_attribute_param_default(int attr_index, int param_index);

/** Property count for an attribute. */
int oxphp_bridge_get_attribute_property_count(int index);

/** Get attribute property name. */
const char *oxphp_bridge_get_attribute_property_name(int attr_index, int prop_index);

/** Get attribute property visibility. */
uint32_t oxphp_bridge_get_attribute_property_visibility(int attr_index, int prop_index);

/* ─── Plugin Function Registry (new builder-based) ──────────── */

/** Register a plugin function via builder. Returns handle (index).
 *  param_names/types/optional/defaults are parallel arrays of length total_params. May be
 *  NULL when total_params == 0. param_defaults[i] is the PHP literal of the parameter's
 *  default value, NULL for a parameter without one. Names and defaults are strdup'd by
 *  the bridge. */
int oxphp_bridge_register_plugin_function(const char *fqn, int required_params,
    int total_params, int is_variadic, int return_type, int return_nullable,
    const char * const *param_names,
    const int *param_types,
    const int *param_optional,
    const char * const *param_defaults);

/** Get number of registered builder-based functions. */
int oxphp_bridge_get_plugin_function_count(void);

/** Get builder-based function FQN. */
const char *oxphp_bridge_get_plugin_function_fqn(int index);

/** Get builder-based function required params. */
int oxphp_bridge_get_plugin_function_required(int index);

/** Get builder-based function total params. */
int oxphp_bridge_get_plugin_function_total(int index);

/** Get builder-based function is_variadic. */
int oxphp_bridge_get_plugin_function_is_variadic(int index);

/** Get builder-based function return type (OXPHP_RT_* constant, 0 = no type). */
int oxphp_bridge_get_plugin_function_return_type(int index);

/** Get builder-based function return nullable flag. */
int oxphp_bridge_get_plugin_function_return_nullable(int index);

/** Get builder-based function parameter name (NULL if none). */
const char *oxphp_bridge_get_plugin_function_param_name(int index, int param_index);

/** Get builder-based function parameter type (OXPHP_RT_* constant, 0 = no type). */
int oxphp_bridge_get_plugin_function_param_type(int index, int param_index);

/** Get builder-based function parameter optional flag (1 = optional). */
int oxphp_bridge_get_plugin_function_param_optional(int index, int param_index);

/** Get builder-based function parameter default as a PHP literal (NULL if none). */
const char *oxphp_bridge_get_plugin_function_param_default(int index, int param_index);

/* ─── Method Dispatch Callback ──────────────────────────────── */

/** Callback type for dispatching class method calls to Rust.
 * `this_zval` is the zval* of `$this` for instance methods, NULL for
 * static method calls and free functions. The pointer is valid only
 * for the duration of the dispatch call; do not store it. */
typedef int (*oxphp_method_dispatch_fn_t)(
    uint32_t class_index, const char *method_name,
    void *args, uint32_t argc, void *retval, void *rust_data,
    void *this_zval
);

/** Set the method dispatch callback (called once at startup). */
void oxphp_bridge_set_method_dispatch(oxphp_method_dispatch_fn_t fn);

/** Get the method dispatch callback. */
oxphp_method_dispatch_fn_t oxphp_bridge_get_method_dispatch(void);

/* ─── Storage Callbacks ─────────────────────────────────────── */

/** Callback: create rust_data for a class instance. */
typedef void *(*oxphp_storage_create_fn_t)(uint32_t class_index);

/** Callback: drop rust_data. */
typedef void (*oxphp_storage_drop_fn_t)(uint32_t class_index, void *rust_data);

/** Callback: clone rust_data. */
typedef void *(*oxphp_storage_clone_fn_t)(uint32_t class_index, void *rust_data);

/** Set storage lifecycle callbacks (called once at startup). */
void oxphp_bridge_set_storage_callbacks(
    oxphp_storage_create_fn_t create_fn,
    oxphp_storage_drop_fn_t drop_fn,
    oxphp_storage_clone_fn_t clone_fn
);

/** Get storage create callback. */
oxphp_storage_create_fn_t oxphp_bridge_get_storage_create(void);

/** Get storage drop callback. */
oxphp_storage_drop_fn_t oxphp_bridge_get_storage_drop(void);

/** Get storage clone callback. */
oxphp_storage_clone_fn_t oxphp_bridge_get_storage_clone(void);

/* ─── Exception Bridge ──────────────────────────────────────── */

/** Throw a PHP exception from Rust. class_fqn may be NULL for RuntimeException. */
void oxphp_throw_exception(const char *class_fqn, const char *message, int64_t code);

/** Check if a PHP exception is pending. Returns 1 if pending, 0 otherwise. */
int oxphp_exception_pending(void);

/** Throw the ArgumentCountError PHP's parameter parsing throws for the
 *  function being called, which takes min_args to max_args arguments. */
void oxphp_throw_arg_count_error(uint32_t min_args, uint32_t max_args);

/** Throw the TypeError PHP's parameter parsing throws for argument idx
 *  (0-based, at most the count passed less one) of the function being
 *  called, which takes the type `expected` names there: 0 string, 1 ?string,
 *  2 int, 3 ?int, 4 array, 5 ?array. Any other code throws nothing. */
void oxphp_throw_arg_type_error(void *args, uint32_t idx, uint32_t expected);

/** Get the current pending exception details. Strings are temporary. */
void oxphp_exception_get(const char **class_out, const char **message_out, int64_t *code_out);

/** Clear the current pending exception. */
void oxphp_exception_clear(void);

/* ─── Object Property Access ───────────────────────────────── */

/* Read a private or protected property from a zend object zval, where the
 * property has NO __get magic, NO property hooks, and is NOT readonly.
 * Returns a pointer to the zval stored in the object's property table, or
 * NULL if the input zval is not an object, or &EG(uninitialized_zval) if
 * the property is unset.
 *
 * The returned pointer is valid for the duration of the current request.
 *
 * UNSAFE for properties with __get / hooks / asymmetric-readonly: those code
 * paths in zend_std_read_property write into a caller-provided rv buffer,
 * and this helper does not satisfy that contract. property_name is
 * NUL-terminated. */
void *oxphp_object_read_property(void *object_zval, const char *property_name);

/** Returns 1 if the zval pointer is NULL, IS_UNDEF, or IS_NULL; 0 otherwise. */
int oxphp_zval_is_null_or_unset(const void *zval_ptr);

/** Copy zval contents from `src` into `dst` (typically the retval slot).
 *  Increments refcounts as needed (uses ZVAL_COPY semantics). `dst` must
 *  point to an uninitialized or destroyed zval slot. */
void oxphp_zval_copy_to_retval(const void *src_zval, void *dst_zval);

/* ═══════════════════════════════════════════════════════════
 *  Native Bridge API — Zero-Serialization Value Access
 *  Rust reads/writes PHP zvals directly through these C helpers.
 *  All zval pointers passed as void* (Rust doesn't know zval layout).
 * ═══════════════════════════════════════════════════════════ */

/* ── Type constants (stable across PHP versions) ── */
#define OXPHP_TYPE_NULL     0
#define OXPHP_TYPE_FALSE    1
#define OXPHP_TYPE_TRUE     2
#define OXPHP_TYPE_LONG     3
#define OXPHP_TYPE_DOUBLE   4
#define OXPHP_TYPE_STRING   5
#define OXPHP_TYPE_ARRAY    6
#define OXPHP_TYPE_OBJECT   7
#define OXPHP_TYPE_RESOURCE 8

/* ── Type inspection ── */
uint8_t oxphp_val_type(void *zv);
uint8_t oxphp_val_arg_type(void *args, uint32_t idx);

/* ── Scalar reading from args[idx] ── */
int64_t oxphp_arg_long(void *args, uint32_t idx);
double oxphp_arg_double(void *args, uint32_t idx);
int oxphp_arg_bool(void *args, uint32_t idx);
const uint8_t *oxphp_arg_str(void *args, uint32_t idx, size_t *out_len);
/* Read a backed-int enum's value via zend_enum_fetch_case_value. Returns 0
 * if the arg is not a backed-int enum. */
int64_t oxphp_arg_enum_long(void *args, uint32_t idx);

/* ── Array reading from args[idx] ── */
uint32_t oxphp_arg_array_count(void *args, uint32_t idx);
void *oxphp_arg_array(void *args, uint32_t idx);

/* ── Array iteration ── */
typedef void (*oxphp_array_iter_fn)(
    const uint8_t *key, size_t key_len, int64_t idx,
    void *val, void *user_data
);
void oxphp_array_foreach(void *zv_array, oxphp_array_iter_fn cb, void *user_data);

/* ── Exception argument capture ── */
typedef void (*oxphp_exc_capture_cb)(
    const char *exc_class, size_t exc_class_len,
    const char *exc_message, size_t exc_message_len,
    const char *exc_stacktrace, size_t exc_stacktrace_len,
    void *user_data
);
/* If arg `idx` is a Throwable object, extract (class, message, stacktrace) and
 * invoke `cb` once with pointers valid for the callback's duration. No-op if
 * the arg is not a Throwable. */
void oxphp_arg_exception_capture(
    void *args, uint32_t idx, oxphp_exc_capture_cb cb, void *user_data);

/* ── Direct value reading (from zval*, not from args array) ── */
int64_t oxphp_val_long(void *zv);
double  oxphp_val_double(void *zv);
int     oxphp_val_bool(void *zv);
const uint8_t *oxphp_val_str(void *zv, size_t *out_len);
uint32_t oxphp_val_array_count(void *zv);

/* ── Scalar writing (into return_value zval) ── */
void oxphp_ret_null(void *retval);
void oxphp_ret_bool(void *retval, int val);
void oxphp_ret_long(void *retval, int64_t val);
void oxphp_ret_double(void *retval, double val);
void oxphp_ret_str(void *retval, const uint8_t *s, size_t len);

/* ── Array writing ── */
void oxphp_ret_array_init(void *retval, uint32_t size_hint);

/* Keyed (associative) */
void oxphp_arr_add_null(void *arr, const char *key, size_t klen);
void oxphp_arr_add_bool(void *arr, const char *key, size_t klen, int val);
void oxphp_arr_add_long(void *arr, const char *key, size_t klen, int64_t val);
void oxphp_arr_add_double(void *arr, const char *key, size_t klen, double val);
void oxphp_arr_add_str(void *arr, const char *key, size_t klen, const uint8_t *s, size_t slen);
void *oxphp_arr_add_array(void *arr, const char *key, size_t klen, uint32_t size_hint);

/* Indexed (push / append) */
void oxphp_arr_push_null(void *arr);
void oxphp_arr_push_bool(void *arr, int val);
void oxphp_arr_push_long(void *arr, int64_t val);
void oxphp_arr_push_double(void *arr, double val);
void oxphp_arr_push_str(void *arr, const uint8_t *s, size_t len);
void *oxphp_arr_push_array(void *arr, uint32_t size_hint);

/* ── Native dispatch callback (C extension → Rust) ── */
typedef int (*oxphp_native_dispatch_fn_t)(
    const char *name, void *args, uint32_t argc, void *retval
);
void oxphp_bridge_set_native_dispatch(oxphp_native_dispatch_fn_t fn);
oxphp_native_dispatch_fn_t oxphp_bridge_get_native_dispatch(void);

/* ── Decorator system ── */

/* `fn_id` in the callbacks below is the id the resolve callback returned for
 * a function's code (`op_array.opcodes`) and scope, 0 when it has no
 * decorators. The SAPI keeps it in the function's run-time cache, which copies
 * of the function can share (a closure made with `f(...)`, closure objects of
 * one declaration:
 * zend_create_closure_ex); copies that share it have the same code and scope
 * but not the same address. Read from PHP 8.4-8.6. */
typedef uintptr_t (*oxphp_decorator_resolve_fn_t)(
    uintptr_t code,
    uintptr_t scope,
    const char *const *fn_attr_names,
    uint32_t fn_attr_count,
    const char *const *class_attr_names,
    uint32_t class_attr_count,
    void *attr_ctx
);

/* Forgets every id resolve gave this code, freed by the engine, then calls
 * `retired` with each one on the calling thread. */
typedef void (*oxphp_decorator_retired_fn_t)(uintptr_t fn_id);
typedef void (*oxphp_decorator_forget_fn_t)(uintptr_t code, oxphp_decorator_retired_fn_t retired);

/* Rust decorators of one function that take part in a call: begin runs the
 * first ones up to this many. */
#define OXPHP_DECORATOR_RUST_MAX 8

/* Calls on_begin of the Rust decorators of `fn_id` in attribute order, until
 * one rejects the call. Writes what each returned for its on_end into
 * `tokens` (`tokens_cap` long) and how many began into `*begun`, the one that
 * rejected included. Returns 0 to continue, 1 when rejected. */
typedef int (*oxphp_decorator_begin_fn_t)(
    uintptr_t fn_id,
    const char *target,
    const char *class_name,
    uint64_t object_id,
    uint64_t timestamp_ns,
    uint64_t *tokens,
    uint32_t tokens_cap,
    uint32_t *begun
);

/* `exception_class`, `exception_message` and `exception_stacktrace` are all
 * length-delimited (ptr + byte length) because a PHP string is a byte string
 * that may contain embedded NULs or non-UTF-8 bytes — latin1 from a DB, binary
 * payloads, or an anonymous class name's "<parent>@anonymous\0<file>" form; the
 * Rust side decodes them lossily. */
typedef void (*oxphp_decorator_end_fn_t)(
    uintptr_t fn_id,
    uint64_t elapsed_ns,
    int success,
    const char *exception_class, size_t exception_class_len,
    const char *exception_message, size_t exception_message_len,
    const char *exception_stacktrace, size_t exception_stacktrace_len,
    const uint64_t *tokens,
    uint32_t begun
);

/* Extract exception data from a PHP Throwable `ex` (a zend_object*, passed as
 * void* to keep this header Zend-free). `*out_class` / `*out_class_len` is a
 * borrowed interned identifier (the class's own, so valid for the request),
 * length-delimited because an anonymous class name embeds a NUL. `*out_message` and `*out_trace`
 * are both malloc'd copies (of `*out_message_len` / `*out_trace_len` bytes, or
 * NULL/0) that the caller MUST free() — they are length-delimited so embedded
 * NULs are preserved and they carry no borrow into `ex`. An `ex` that is not a
 * Throwable — the engine's UnwindExit or GracefulExit — yields NULL/0 in all six
 * and calls nothing.
 * EG(exception) is always saved, cleared around the getTraceAsString() method
 * call (which Zend refuses with an exception pending, and which is wrapped in a
 * bailout guard), and restored — so a live in-flight exception (the decorator
 * path) is not turned into a fatal. One case releases it: the call ended in an
 * exit, for running out of memory or from an error handler, and that stands in
 * EG(exception) instead on return. `ex` is gone then where the slot held its
 * last reference. */
void oxphp_exception_capture(void *ex,
    const char **out_class, size_t *out_class_len,
    char **out_message, size_t *out_message_len,
    char **out_trace, size_t *out_trace_len);

/* Worker-mode unhandled-exception capture. The fiber catch site stores the
 * failing request's exception (thread-local, one slot); the Rust worker send
 * callback pops the fields to build a synthetic PhpScriptError. Popped buffers
 * are caller-owned (free with free()). oxphp_bridge_clear_unhandled() frees any
 * un-popped fields and is also called from oxphp_bridge_reset_request_ctx(). */
void oxphp_bridge_set_unhandled_exc(
    const char *cls, size_t cls_len,
    const char *msg, size_t msg_len,
    const char *trace, size_t trace_len,
    const char *file, size_t file_len,
    uint32_t line);
char *oxphp_bridge_pop_unhandled_class(size_t *out_len);
char *oxphp_bridge_pop_unhandled_message(size_t *out_len);
char *oxphp_bridge_pop_unhandled_trace(size_t *out_len);
char *oxphp_bridge_pop_unhandled_file(size_t *out_len);
uint32_t oxphp_bridge_get_unhandled_line(void);
/* Whether a capture is set and not yet popped. */
bool oxphp_bridge_has_unhandled(void);
void oxphp_bridge_clear_unhandled(void);

/* Per-fiber save/restore of the active capture. The scheduler parks a suspended
 * request's capture (take) off the thread-active slot and re-installs it on
 * resume (restore), so a suspending shutdown function cannot let another
 * request's reset wipe it and two requests never cross-attribute. take() returns
 * an opaque heap container (NULL if empty); restore() consumes it back into the
 * active slot; free() releases a container that will never be restored (fiber
 * destroyed while suspended). */
void *oxphp_bridge_take_unhandled(void);
void oxphp_bridge_restore_unhandled(void *slot);
void oxphp_bridge_free_unhandled(void *slot);

/* Traditional-path structural class snapshot. A zend_throw_exception_hook records
 * the class of every thrown exception; the Rust error callback reads the latest
 * snapshot when it logs the "Uncaught …" fatal, so exception.type comes from the
 * engine (EG(exception)->ce), never from parsing the fatal text. Install once
 * after php_module_startup(). peek() borrows a length-delimited class name (NULL
 * if none), valid until the next throw — copy it synchronously. note() records a
 * class the caller read off the exception itself, for a report the latest throw on
 * the thread does not answer for. */
void oxphp_bridge_install_throw_hook(void);
void oxphp_bridge_note_thrown_class(const char *name, size_t len);
const char *oxphp_bridge_peek_thrown_class(size_t *out_len);
void oxphp_bridge_clear_thrown_class(void);

/* What the extension puts over hooks that PHP's own parts install as late as the end of
 * php_module_startup(), as OPcache does its compile hook. Set at MINIT; run once, after
 * that startup and before any other thread runs PHP. */
typedef void (*oxphp_after_startup_fn_t)(void);
void oxphp_bridge_set_after_startup_fn(oxphp_after_startup_fn_t fn);
void oxphp_bridge_after_startup(void);

/* Whether PHP's own error callback, with the state it reads now, goes on to
 * display or log this error: within error_reporting, not a warning EH_THROW
 * turns into an exception, not a repeat ignore_repeated_errors silences.
 * file and message are the callback's zend_string pointers. Call it before
 * that callback runs. */
int oxphp_bridge_php_logs_error(int orig_type, const void *file, uint32_t lineno,
                                const void *message);

/* PG(log_errors): whether PHP's error callback writes a line for an error it
 * reports, once the engine has started (main/main.c, PHP 8.4 to 8.6). */
int oxphp_bridge_log_errors(void);

/* The backtrace of the fatal being reported on PHP 8.5+, as PHP logs it after
 * "Stack trace:": at most cap bytes copied into buf, the whole length returned;
 * 0 when there is none and on PHP 8.4. */
size_t oxphp_bridge_fatal_backtrace(char *buf, size_t cap);

/* The syslog level OxPHP's own lines pass to sapi_module.log_message: PHP
 * passes only LOG_EMERG..LOG_DEBUG (0-7) and -1 (error_log() type 4), so the
 * log hook tells these apart from PHP's and keeps them out of the OTLP export. */
#define OXPHP_LOG_SERVER 1000

/* Marks the request on the calling thread as failed, through a callback Rust
 * sets once before any PHP thread runs; a no-op until then. */
typedef void (*oxphp_request_failed_fn_t)(void);
void oxphp_bridge_set_request_failed_callback(oxphp_request_failed_fn_t fn);
void oxphp_bridge_mark_request_failed(void);

/* Gives the request on the calling thread back the status and failure it had
 * before the fatal reported last on it, through a callback Rust sets once
 * before any PHP thread runs: an error callback below the server's turned that
 * fatal into an exception, and no fatal reached PHP. A no-op until then. */
typedef void (*oxphp_fatal_converted_fn_t)(void);
void oxphp_bridge_set_fatal_converted_callback(oxphp_fatal_converted_fn_t fn);
void oxphp_bridge_fatal_converted(void);

/* Tells Rust that the worker script on the calling thread has entered its
 * serve loop, through a callback Rust sets once before any PHP thread runs.
 * A no-op until then. */
typedef void (*oxphp_serve_loop_entered_fn_t)(void);
void oxphp_bridge_set_serve_loop_entered_callback(oxphp_serve_loop_entered_fn_t fn);
void oxphp_bridge_serve_loop_entered(void);

/* Registered by the PHP extension at MINIT: wraps the handler set with
 * set_exception_handler(), if there is one, so that an exception it takes from
 * here to the request's end marks the request failed as well. For a request
 * whose script has ended with a stream open: oxphp_bridge_wrap_exception_handler()
 * at once, from outside PHP; ..._after_flush() from the flush that opens a
 * stream later, which wraps once the flush's Rust side has returned. No-ops
 * while unregistered. */
typedef void (*oxphp_wrap_exception_handler_fn_t)(void);
void oxphp_bridge_set_wrap_exception_handler_fn(oxphp_wrap_exception_handler_fn_t fn);
void oxphp_bridge_wrap_exception_handler(void);
void oxphp_bridge_wrap_exception_handler_after_flush(void);

typedef void (*oxphp_decorator_register_php_fn_t)(
    const char *class_name,
    uint32_t targets
);

void oxphp_bridge_set_decorator_registry(void *ptr);
void *oxphp_bridge_get_decorator_registry(void);

void oxphp_bridge_set_decorator_resolve(oxphp_decorator_resolve_fn_t fn);
oxphp_decorator_resolve_fn_t oxphp_bridge_get_decorator_resolve(void);

void oxphp_bridge_set_decorator_begin(oxphp_decorator_begin_fn_t fn);
oxphp_decorator_begin_fn_t oxphp_bridge_get_decorator_begin(void);

void oxphp_bridge_set_decorator_end(oxphp_decorator_end_fn_t fn);
oxphp_decorator_end_fn_t oxphp_bridge_get_decorator_end(void);

void oxphp_bridge_set_decorator_forget(oxphp_decorator_forget_fn_t fn);
oxphp_decorator_forget_fn_t oxphp_bridge_get_decorator_forget(void);

void oxphp_bridge_set_decorator_register_php(oxphp_decorator_register_php_fn_t fn);
oxphp_decorator_register_php_fn_t oxphp_bridge_get_decorator_register_php(void);

void oxphp_bridge_set_decorator_reject_reason(const char *reason, size_t len);
const char *oxphp_bridge_get_decorator_reject_reason(size_t *out_len);
void oxphp_bridge_clear_decorator_reject_reason(void);

void oxphp_bridge_register_php_decorator(const char *class_name, uint32_t targets);

/* ── PHP decorator query callbacks ── */
typedef uint32_t (*oxphp_php_dec_count_fn_t)(uintptr_t fn_id);
typedef const char * (*oxphp_php_dec_class_fn_t)(uintptr_t fn_id, uint32_t index);
/* The attribute the `index`-th PHP decorator was resolved from: its scope in
 * the high 32 bits (0 the function, 1 its class) and, in the low 32, its
 * occurrence among the attributes of that name in that scope. UINT64_MAX when
 * there is no such decorator. */
typedef uint64_t (*oxphp_php_dec_attr_fn_t)(uintptr_t fn_id, uint32_t index);

void oxphp_bridge_set_php_decorator_count(oxphp_php_dec_count_fn_t fn);
oxphp_php_dec_count_fn_t oxphp_bridge_get_php_decorator_count(void);

void oxphp_bridge_set_php_decorator_class(oxphp_php_dec_class_fn_t fn);
oxphp_php_dec_class_fn_t oxphp_bridge_get_php_decorator_class(void);

void oxphp_bridge_set_php_decorator_attr(oxphp_php_dec_attr_fn_t fn);
oxphp_php_dec_attr_fn_t oxphp_bridge_get_php_decorator_attr(void);

void oxphp_bridge_set_decorator_class_buf(const char *s, size_t len);
const char *oxphp_bridge_get_decorator_class_buf(void);

/* ── Call PHP function from Rust (native, no serialization) ── */
int oxphp_call_php_native(
    const char *func_name, void *args, uint32_t argc, void *result
);

/**
 * Invoke a PHP callable *value* — a Closure, a "func" / "Cls::method" string,
 * an [obj, 'method'] array or an invokable object — without a name lookup and
 * without an intermediate call_user_func() frame. `callable_zval` is the zval
 * holding it, typically an argument of the calling plugin function.
 *
 * Arguments are built the same way as for oxphp_call_php_native and stay owned
 * by the caller. `result` always holds a droppable zval on return — the
 * callee's return value on success, NULL on either failure — and never a
 * reference: a by-ref return is unwrapped, as call_user_func unwraps it.
 *
 * Returns:
 *    0  the callable ran to completion,
 *   -1  the zval is not callable — nothing ran and no exception is pending,
 *   -2  an exception is pending; EG(exception) is left set for the caller to
 *       propagate. Usually the callable threw, but it also covers an exception
 *       raised while *resolving* the callable — a throwing autoloader, or an
 *       error handler that throws on the E_DEPRECATED for a "self::m"-style
 *       callable — in which case the callable itself never ran.
 */
int oxphp_call_callable_native(
    void *callable_zval, void *args, uint32_t argc, void *result
);

/* ── TSRM cache ── */

/**
 * Update the TSRM thread-local cache in this shared library.
 * Must be called on each worker thread after ts_resource_ex()
 * and before any SG()/CG()/EG() macro usage from this library.
 */
void oxphp_bridge_tsrm_update(void);

/* ── SAPI request_info ── */

/**
 * Set SG(request_info) fields BEFORE php_request_startup().
 * PHP uses these to parse $_GET, $_POST, $_FILES, $_COOKIE.
 *
 * method: "GET", "POST", etc.
 * query_string: raw query string (after '?'), or NULL.
 * content_type: "multipart/form-data; boundary=...", etc., or NULL.
 * content_length: value of Content-Length header, or 0 if absent.
 */
void oxphp_bridge_set_request_info(
    const char *method,
    const char *query_string,
    const char *content_type,
    long content_length
);

/* ── SAPI response code ── */

/** Read SG(sapi_headers).http_response_code from the C side (correct TSRM context). */
int oxphp_bridge_get_response_code(void);

/* ── CLI one-shot (oxphp run) ── */

/** Point SG(request_info).argc/argv at a caller-owned argv array so PHP's
 *  php_build_argv() populates $argv/$argc during php_request_startup. The
 *  array and its strings must outlive php_request_startup(). */
void oxphp_bridge_set_cli_args(int argc, char **argv);

/** The CLI module's `ini_defaults` callback: `display_errors=stderr` and the
 *  server's default (see oxphp_bridge_server_ini_defaults), put in the
 *  configuration hash before php.ini is read, so php.ini overrides them as it
 *  overrides php-cli's `display_errors=1`. `configuration_hash` is a
 *  `HashTable *`. */
void oxphp_bridge_cli_ini_defaults(void *configuration_hash);

/** The server module's `ini_defaults` callback: on PHP 8.6
 *  `error_reporting=E_ALL`, as PHP 8.6 starts each Fiber at the directive's
 *  level, 0 when it is unset. Nothing on earlier versions. php.ini overrides
 *  it. `configuration_hash` is a `HashTable *`. */
void oxphp_bridge_server_ini_defaults(void *configuration_hash);

/** Return EG(exit_status) — the script's exit code (set by exit()/die(),
 *  255 after a fatal error, 0 on normal completion). Read it after
 *  php_request_shutdown(), as php-cli does: shutdown functions and destructors
 *  run there and can still set it. */
int oxphp_bridge_get_exit_status(void);

/** Compile + execute a PHP snippet (zend_try-guarded). Used to define the CLI
 *  STDIN/STDOUT/STDERR constants. Returns 1 on success, 0 on bailout. */
int oxphp_bridge_eval(const char *code);

/** Tell the Zend compiler to skip a leading `#!` shebang line when compiling
 *  the next script (php-cli parity; CG(skip_shebang)). Call after
 *  php_request_startup() and before oxphp_execute_script_safe(). */
void oxphp_bridge_skip_shebang(void);

/** Keep the working directory when oxphp_execute_script_safe() runs the
 *  primary script, instead of changing into its directory (php-cli parity;
 *  SAPI_OPTION_NO_CHDIR). Applies to every later script on the calling thread:
 *  the engine never clears SG(options). Call before oxphp_execute_script_safe(). */
void oxphp_bridge_set_no_chdir(void);

/** Initialise a primary script's zend_file_handle from the file at `path`,
 *  opened the way php-cli opens it: from the working directory, without an
 *  include_path lookup or an open_basedir check. The handle holds a FILE*, as
 *  php-cli's does, and shares its two gaps (PHP 8.4.27, 8.5.12):
 *  zend_destroy_file_handle closes the file unless phar has replaced the handle
 *  (a tar, zip or compressed phar), which leaves the FILE* open until the
 *  process exits; and a read error reads as end of file, so the script compiles
 *  from what was read before it. Returns 0, or -1 when the file cannot be
 *  opened (the handle is then untouched). Call inside a request. */
int oxphp_bridge_cli_open_script(void *file_handle, const char *path);

/** Initialise a primary script's zend_file_handle from standard input, named
 *  "Standard input code" as php-cli names it. Reads through a duplicate of fd
 *  0, so destroying the handle leaves fd 0 and the `stdin` FILE* open, also
 *  when the script was never compiled. Returns
 *  0, or -1 when fd 0 cannot be duplicated. Call inside a request. */
int oxphp_bridge_cli_open_stdin(void *file_handle);

/** Execute `code` (no `<?php` tag) as `php -r` does: named "Command line
 *  code", an uncaught exception reported with exit status 255, a bailout
 *  caught. Read the exit code with oxphp_bridge_get_exit_status(). Call inside
 *  a request. */
void oxphp_bridge_cli_eval_code(const char *code);

/** The CLI module's ub_write: writes to fd 1, and returns the bytes written.
 *  When a write fails, the request on this thread is handled as under php-cli:
 *  exit status 255, connection aborted, output off, and a bailout unless
 *  ignore_user_abort is on. On an async pool thread the output is only lost. */
size_t oxphp_bridge_cli_ub_write(const char *str, size_t str_length);

/* ── Zval lifecycle ── */

/** Destroy a zval (decrement refcount, free if needed). */
void oxphp_zval_dtor(void *zv);

/** Increment zval refcount (prevent GC while async task holds op_array pointer). */
void oxphp_zval_addref(void *zv);

/** Addref the closure object and return the zend_object pointer (stable across stack frames). */
void *oxphp_closure_addref(void *closure_zv);

/** Release a closure object reference obtained via oxphp_closure_addref,
 *  guarded: a bailout from a destructor the release runs is held back for the
 *  C code the calling Rust returns to (OXPHP_SHARED_INVOKE_BAILOUT), and the
 *  release is refused while one is. */
int oxphp_closure_release_guarded(void *obj_ptr);

/** Return sizeof(zval) for the running PHP build. */
size_t oxphp_zval_size(void);

/** Return sizeof(zend_op_array) for the running PHP build. */
size_t oxphp_op_array_size(void);

/** Return 1 when the body of this op_array (opcodes, literals, names) lives in
 * a request's memory rather than in OPcache's shared memory, so it can be freed
 * once its last user lets go of it or that request ends; 0 when it lives in
 * OPcache's shared memory. */
int oxphp_op_array_in_request_memory(const void *op_array);

/** Return 1 when this op_array is code opcache.preload loaded, in a class it
 * loaded, a built-in one or none, which an OPcache restart keeps; 0 otherwise. */
int oxphp_op_array_preloaded(const void *op_array);

/** Trigger zend_bailout() — safely abort PHP execution from SAPI callbacks. */
void oxphp_bridge_bailout(void);

/* ── SAPI callback wrappers with cooperative cancellation check ── */

/**
 * Register the Rust-side ub_write and flush implementations.
 * The bridge provides wrapper functions that check the cancellation flag
 * BEFORE calling through to Rust, and call zend_bailout() from C if set.
 * This avoids longjmp crossing Rust FFI boundaries.
 */
typedef size_t (*oxphp_ub_write_fn_t)(const char *str, size_t str_length);
/* `wait_here`: 0 — a stream whose queue has no room keeps the output and
 * returns 1, for the caller to wait for room itself, and stores in `*room_fd`
 * a descriptor that turns readable once there may be room, or -1 when it has
 * none to offer; 1 — wait for room on this thread, until there is some or the
 * request is to stop. Returns 1 when the output was kept for want of room,
 * else 0. */
typedef int    (*oxphp_flush_fn_t)(void *server_context, int wait_here, int *room_fd);
/* Nonzero once nobody is left to take what the running request writes. */
typedef int    (*oxphp_client_gone_fn_t)(void);

void oxphp_bridge_set_sapi_callbacks(oxphp_ub_write_fn_t ub_write, oxphp_flush_fn_t flush,
                                     oxphp_client_gone_fn_t client_gone);

/** Whether the running request has lost its client, asked of the response itself:
 * the cancel cell keeps the first reason given, so one that was cancelled for
 * another reason never gets CLIENT_ABORT in there. */
bool oxphp_bridge_client_gone(void);

/** C wrapper for ub_write — checks cancellation, then calls Rust impl. */
size_t oxphp_bridge_ub_write(const char *str, size_t str_length);

/** C wrapper for flush — checks cancellation, then calls Rust impl. */
void oxphp_bridge_flush(void *server_context);

/* ─── Superglobals Configuration ──────────────────────────── */

/** Set whether superglobals are enabled (called once at startup from Rust). */
void oxphp_bridge_set_superglobals_enabled(bool enabled);

/** Check if superglobals are enabled. */
bool oxphp_bridge_get_superglobals_enabled(void);

/**
 * Hand over the process environment $_SERVER starts from: `count` NUL-ended
 * names and values, which must stay valid and unchanged for the life of the
 * process. Call once, before php_module_startup().
 */
void oxphp_bridge_set_env(const char *const *keys, const char *const *vals,
                          const size_t *val_lens, size_t count);

/**
 * Make each environment variable's name and value a permanent interned
 * string. Call from MINIT: strings interned after module startup are freed
 * with the request.
 */
void oxphp_bridge_env_intern(void);

/**
 * Add the environment to `track_vars_array` (a zval *) as
 * php_register_variable_safe() would, one variable at a time, in order.
 * Without oxphp_bridge_env_intern() it copies each variable through it.
 * `more` is how many variables the caller adds next; room is made for them too.
 */
void oxphp_bridge_register_env(void *track_vars_array, size_t more);

/**
 * Add one variable to `track_vars_array` (a zval *), replacing an earlier one of
 * that name. The name is stored as it is, so it must be one
 * php_register_variable_safe() would not change: not empty, no space, '.', '['
 * or NUL in it, and not a number.
 */
void oxphp_bridge_register_server_var(void *track_vars_array, const char *name, size_t name_len,
                                      const char *val, size_t val_len);

/** Whether an async pool will run (ASYNC_WORKERS above 0): PHP startup registers
 *  the entry check on its threads only then. Call before php_module_startup(). */
void oxphp_bridge_set_async_pool(bool enabled);
bool oxphp_bridge_has_async_pool(void);

/* ─── Input Limits ────────────────────────────────────────── */

/** PHP's max_input_vars as the engine parsed it. Call after php_module_startup(),
 *  on the thread that ran it. */
size_t oxphp_bridge_max_input_vars(void);

/* ─── Runtime Hooks Reporting ─────────────────────────────── */

/** Capacity of the published string, terminator included. Public so the one
 *  caller that builds the value — the extension's MINIT, whose content is a
 *  fixed vocabulary known at compile time — can static-assert against the real
 *  number instead of guessing, and so growing that vocabulary past this bound
 *  fails a build rather than a field. */
#define OXPHP_BRIDGE_RUNTIME_HOOKS_MAX 64

/** Publish the runtime-hook categories this process installed, as a
 *  comma-separated list of category names in a canonical order
 *  ("sleep,streams,net,curl"). Called once from the PHP extension's MINIT, on the
 *  startup thread, before any worker thread exists; the value is a property of
 *  the process rather than of a request, so it is a plain global and not
 *  __thread. Values longer than the buffer are truncated.
 *
 *  What is published is what was installed, not what was asked for: a category
 *  name the build does not know enables nothing and appears nowhere here. */
void oxphp_bridge_set_runtime_hooks(const char *csv);

/** The categories published above — "" when no hook is installed, which is
 *  also what a host that never started PHP reads. Never NULL. The pointer is
 *  to storage that is written once before threads are spawned and not mutated
 *  afterwards, so readers on any thread need no synchronisation. */
const char *oxphp_bridge_get_runtime_hooks(void);

/* ─── HTTP Request Data Accessors (Rust callback pattern) ─── */

/** Rust callback types for lazy request data access.
 *  String accessors return pointer valid until next request or clear.
 *  out_len receives the byte length. NULL means absent/no value. */
typedef const char* (*oxphp_req_str_fn_t)(size_t *out_len);
typedef const char* (*oxphp_req_str_key_fn_t)(const char *key, size_t key_len, size_t *out_len);
typedef double (*oxphp_req_double_fn_t)(void);
typedef int (*oxphp_req_bool_fn_t)(void);
typedef uint16_t (*oxphp_req_u16_fn_t)(void);
typedef uint64_t (*oxphp_req_u64_fn_t)(void);

/** Visitor callback for iterating key-value pairs. */
typedef void (*oxphp_req_pairs_cb_t)(const char *key, size_t klen,
                                      const char *val, size_t vlen,
                                      void *user_data);
typedef void (*oxphp_req_pairs_fn_t)(oxphp_req_pairs_cb_t cb, void *user_data);

/** Body accessor — returns pointer to raw body bytes. */
typedef const uint8_t* (*oxphp_req_body_fn_t)(size_t *out_len);

/** Register all request accessor callbacks (called once at startup from Rust). */
void oxphp_bridge_set_request_accessors(
    oxphp_req_str_fn_t      method_fn,
    oxphp_req_str_fn_t      path_fn,
    oxphp_req_str_fn_t      full_uri_fn,
    oxphp_req_str_fn_t      scheme_fn,
    oxphp_req_str_fn_t      host_fn,
    oxphp_req_u16_fn_t      port_fn,
    oxphp_req_str_fn_t      query_string_fn,
    oxphp_req_str_key_fn_t  header_fn,
    oxphp_req_str_key_fn_t  cookie_fn,
    oxphp_req_str_fn_t      ip_fn,
    oxphp_req_str_fn_t      protocol_version_fn,
    oxphp_req_double_fn_t   start_time_fn,
    oxphp_req_bool_fn_t     is_secure_fn,
    oxphp_req_str_fn_t      content_type_fn,
    oxphp_req_pairs_fn_t    headers_all_fn,
    oxphp_req_pairs_fn_t    cookies_all_fn,
    oxphp_req_body_fn_t     body_fn,
    oxphp_req_u64_fn_t      seq_fn,
    oxphp_req_str_fn_t      script_name_fn,
    oxphp_req_str_fn_t      script_filename_fn,
    oxphp_req_str_fn_t      path_info_fn,
    oxphp_req_u16_fn_t      remote_port_fn,
    oxphp_req_str_fn_t      denied_pattern_fn,
    oxphp_req_str_fn_t      trace_id_fn,
    oxphp_req_str_fn_t      span_id_fn,
    oxphp_req_str_fn_t      parent_span_id_fn,
    oxphp_req_str_fn_t      traceparent_fn
);

/** Convenience getters — call through registered function pointers. */
const char* oxphp_req_method(size_t *out_len);
const char* oxphp_req_path(size_t *out_len);
const char* oxphp_req_full_uri(size_t *out_len);
const char* oxphp_req_scheme(size_t *out_len);
const char* oxphp_req_host(size_t *out_len);
uint16_t    oxphp_req_port(void);
const char* oxphp_req_query_string(size_t *out_len);
const char* oxphp_req_header(const char *name, size_t name_len, size_t *out_len);
const char* oxphp_req_cookie(const char *name, size_t name_len, size_t *out_len);
const char* oxphp_req_ip(size_t *out_len);
const char* oxphp_req_protocol_version(size_t *out_len);
double      oxphp_req_start_time(void);
int         oxphp_req_is_secure(void);
const char* oxphp_req_content_type(size_t *out_len);
void        oxphp_req_headers_all(oxphp_req_pairs_cb_t cb, void *user_data);
void        oxphp_req_cookies_all(oxphp_req_pairs_cb_t cb, void *user_data);
const uint8_t* oxphp_req_body(size_t *out_len);
/** The request the thread is serving, unique in the process; 0 for none. */
uint64_t    oxphp_req_seq(void);
/** SCRIPT_NAME and SCRIPT_FILENAME of the request, whatever SUPERGLOBALS_ENABLED says. */
const char* oxphp_req_script_name(size_t *out_len);
const char* oxphp_req_script_filename(size_t *out_len);
/** PATH_INFO; NULL when the request has none. */
const char* oxphp_req_path_info(size_t *out_len);
uint16_t    oxphp_req_remote_port(void);
/** The PHP_DENY_* pattern that sent the request to the deny fallback script;
 *  NULL on any other request. */
const char* oxphp_req_denied_pattern(size_t *out_len);
/** Trace ids: empty when trace context is off, and the parent also when no
 *  traceparent came in. */
const char* oxphp_req_trace_id(size_t *out_len);
const char* oxphp_req_span_id(size_t *out_len);
const char* oxphp_req_parent_span_id(size_t *out_len);
/** The traceparent this hop hands on, sampled flag included; empty when
 *  trace context is off. */
const char* oxphp_req_traceparent(size_t *out_len);

/** The document root the server serves from, as $_SERVER['DOCUMENT_ROOT']
 *  carries it. Set once by the serve frontend before PHP threads start, never
 *  by `oxphp run`; until then, and in that frontend, the getter returns NULL. */
void        oxphp_bridge_set_document_root(const char *root, size_t len);
const char* oxphp_bridge_get_document_root(size_t *out_len);

/* ─── Worker Mode ─────────────────────────────────────────── */

/** Rust callback: blocks until the next request arrives or a plugin wakes the
 * thread. Returns 0 (request ready), 1 (woken, no request), 2 (woken, and the
 * worker's exit scheduled for an OPcache restart) or -1 (shutdown). */
typedef int (*oxphp_worker_wait_fn_t)(void);

/** Rust callback: sends current response back to HTTP layer, returns 0 on success. */
typedef int (*oxphp_worker_send_fn_t)(void);

/** Rust callback: raises the plugins' thread_idle event on this thread. Can
 * call into PHP, and returns with any bailout in that held back (see
 * oxphp_bridge_take_deferred_bailout). */
typedef void (*oxphp_worker_idle_fn_t)(void);

/** Rust callback: the serve loop has ended and takes no more requests. Runs
 * no PHP. */
typedef void (*oxphp_worker_loop_end_fn_t)(void);

/** Register Rust worker callbacks (called once at init). */
void oxphp_bridge_set_worker_callbacks(oxphp_worker_wait_fn_t wait_fn,
                                       oxphp_worker_send_fn_t send_fn,
                                       oxphp_worker_idle_fn_t idle_fn,
                                       oxphp_worker_loop_end_fn_t loop_end_fn);

/** Set worker mode TLS flags for this thread. */
void oxphp_bridge_set_worker_mode(uint64_t max_memory_mib);

/** Check if this thread is in worker mode. */
bool oxphp_bridge_is_worker_mode(void);

/**
 * Reset per-request TLS fields between worker mode requests.
 * Clears: request_id, request_time, cancel_ptr,
 *         stream_mode, headers_sent, finished.
 * Increments: requests_done.
 */
void oxphp_bridge_reset_request_ctx(void);

/** Call Rust worker_wait callback. Returns 0 (request ready), 1 (woken with
 * no request: call oxphp_bridge_thread_idle), 2 (as 1, with the worker's exit
 * scheduled for an OPcache restart) or -1 (shutdown). */
int oxphp_bridge_worker_wait(void);

/** Call Rust worker_idle callback, from the serve loop with no request in
 * flight, after oxphp_bridge_worker_wait returned 1 or 2. */
void oxphp_bridge_thread_idle(void);

/** Call Rust worker_loop_end callback, once the serve loop has left its loop
 * and before it ends the requests still parked on it. */
void oxphp_bridge_worker_loop_ended(void);

/** Call Rust worker_send callback. Returns 0 on success. */
int oxphp_bridge_worker_send_response(void);

/* ─── Fiber Scheduler Callbacks ────────────────────────── */

/** Rust callback: non-blocking receive. Returns 0=ready, 1=empty, -1=shutdown. */
typedef int (*oxphp_worker_try_recv_fn_t)(void);

/** Rust callback: set up TLS for a request received via try_recv. Returns 1=ok, 0=no pending. */
typedef int (*oxphp_prepare_request_fn_t)(void);

/** Register Rust fiber scheduler callbacks. */
void oxphp_bridge_set_fiber_callbacks(
    oxphp_worker_try_recv_fn_t try_recv_fn,
    oxphp_prepare_request_fn_t prepare_fn
);

/** Non-blocking receive: returns 0=ready, 1=empty, -1=shutdown. */
int oxphp_bridge_worker_try_recv(void);

/** Prepare TLS for pending request. Returns 1=ok, 0=nothing pending. */
int oxphp_bridge_prepare_request(void);

/* ── Cancellation reason (sub-design A) ──
 *
 * Pointer-based replacement for the legacy bool cancelled flag.
 * Pointer references a Rust-owned Arc<CancellationState> whose
 * lifetime exceeds the request.
 */
typedef enum {
    OXPHP_CANCEL_NONE         = 0,
    OXPHP_CANCEL_CLIENT_ABORT = 1,
    OXPHP_CANCEL_TIMEOUT      = 2,
    OXPHP_CANCEL_SHUTDOWN     = 3,
    OXPHP_CANCEL_STUCK        = 4,
    OXPHP_CANCEL_USER         = 5,
} oxphp_cancel_reason_t;

void oxphp_bridge_set_cancel_ptr(_Atomic(uint8_t)* ptr);
/* Current thread's request cancel cell, as last set by set_cancel_ptr. The
 * fiber scheduler captures this per fiber and re-installs it on resume. */
_Atomic(uint8_t)* oxphp_bridge_get_cancel_ptr(void);
oxphp_cancel_reason_t oxphp_bridge_get_cancel_reason(void);
bool oxphp_bridge_set_cancel_reason(oxphp_cancel_reason_t reason);
/* Take `reason` back off the current request's cell, if the cell still holds
 * it: for a cancellation that did not end the request after all. */
bool oxphp_bridge_clear_cancel_reason(oxphp_cancel_reason_t reason);

/* CAS a specific request's cancel cell to `reason` (first-writer-wins). Used by
 * the fiber scheduler's drain sweep to mark each suspended fiber's own cell. */
bool oxphp_bridge_set_cancel_reason_at(_Atomic(uint8_t)* ptr, oxphp_cancel_reason_t reason);

/* Register the SAPI's say on a cancellation found on the write path.
 *
 * The write and flush wrappers below read the cancel cell themselves, and when
 * they end a request they do it with a bare zend_bailout(), which at the catch
 * site is indistinguishable from a fatal — and three of those in a row retire a
 * worker. Only the SAPI can tell them apart, and only it knows whether the
 * request should be ended at all (ignore_user_abort(true), a worker-mode request
 * that is not streaming, the hard phase of a drain): all of it lives on its
 * per-fiber and PHP state, which the bridge has no way to reach. So it is
 * called with the reason that was read, marks the request if it is to be ended,
 * and answers nonzero to end it — the wrapper then bails out — or zero to let
 * the script carry on. Set once at MINIT, before any worker thread exists;
 * while unregistered (unit tests, bare CLI without the extension) the wrappers
 * end the request unmarked. */
typedef int (*oxphp_cancel_mark_fn_t)(oxphp_cancel_reason_t reason);
void oxphp_bridge_set_cancel_mark_fn(oxphp_cancel_mark_fn_t fn);

/* Process-global graceful-shutdown drain latch (NOT the per-request cancel
 * reason above). Set by the Rust drain path at SIGTERM; read by the fiber
 * scheduler to wake suspended request fibers and by the stream-flush path.
 * One-way: set once, never reset. */
void oxphp_bridge_set_draining(void);
bool oxphp_bridge_is_draining(void);

/* Second drain phase, latched when the drain deadline passes: ordinary
 * in-flight requests were given the whole drain window to finish, now
 * everything still running is cancelled. Read by the interrupt handler to
 * self-cancel the request actually executing when the broadcast vm_interrupt
 * kick lands (the registry can't name it under fiber multiplexing). One-way. */
void oxphp_bridge_set_drain_hard(void);
bool oxphp_bridge_is_drain_hard(void);

/* Returns &EG(vm_interrupt) for this worker; captured after the
 * first php_request_startup. */
void* oxphp_bridge_vm_interrupt_addr(void);

/* Set by the SAPI module right after capturing &EG(vm_interrupt). */
void oxphp_bridge_set_vm_interrupt_addr(void* addr);

/* Sub-design A: capture &EG(vm_interrupt) from the current thread's
 * Zend executor globals and store it in the bridge ctx. Must be called
 * from a thread where TSRM is initialised (i.e. after ts_resource_ex). */
void oxphp_capture_vm_interrupt(void);

/* In-thread helper: request the next opcode boundary to call our
 * registered zend_interrupt_function. Used from the worker thread
 * itself (e.g. streaming send-error). */
void oxphp_bridge_request_interrupt(void);

/* Cross-thread helper: same as oxphp_bridge_request_interrupt() but takes
 * the target thread's &EG(vm_interrupt) as a parameter. Routes the write
 * through zend_atomic_bool_store_ex so we don't C11-strict-aliasing the
 * underlying _Atomic(bool) via uint8_t*. Caller is responsible for keeping
 * the address valid (the target worker thread must still be alive). */
void oxphp_bridge_request_interrupt_at(void* addr);

/* ── Progress tick ──
 *
 * Per-worker counter incremented by the SAPI's zend_interrupt_function
 * handler each time the VM answers an interrupt. The supervisor raises
 * vm_interrupt on a worker whose request is near or past the stuck
 * threshold and uses tick deltas (combined with thread CPU-time deltas)
 * to classify it: cpu_delta>0 + tick_delta==0 means the worker is stuck
 * inside a C extension, etc. A request nobody interrupts never moves it.
 *
 * set_tick_ptr() is called once per worker on the first request
 * (zero-once gate). oxphp_bridge_tick() bumps the per-thread pointer
 * using a relaxed atomic add. */
extern _Thread_local _Atomic(uint64_t)* g_tick_ptr;

void oxphp_bridge_set_tick_ptr(_Atomic(uint64_t)* ptr);

static inline void oxphp_bridge_tick(void) {
    _Atomic(uint64_t)* p = g_tick_ptr;
    if (p) {
        atomic_fetch_add_explicit(p, 1, memory_order_relaxed);
    }
}

/* ── Request-fiber census ──
 *
 * How many request fibers the worker-mode scheduler is carrying right now.
 * The scheduler is a stack local of the serve loop and its count is thread
 * state, so a scraper running on another thread cannot read it: the worker
 * pushes the figure out instead, through a pointer into the per-worker stats
 * slot handed over at thread boot.
 *
 * Published from the serve loop — once per turn, and again for each request the
 * loop admits before it enters that request's handler, since a turn spans the
 * whole event-loop tick and the tick runs the requests it admits. Not at the end
 * of a request: a worker that has stopped completing requests is exactly the
 * state this number exists to describe, and a figure written at completion would
 * stand frozen at its last healthy reading precisely then. Cost is one relaxed
 * store per turn and one per admitted request.
 * The caller keeps the address valid; the slot outlives the worker thread. */
extern _Thread_local _Atomic(uint64_t)* g_request_fibers_ptr;

void oxphp_bridge_set_request_fibers_ptr(_Atomic(uint64_t)* ptr);

static inline void oxphp_bridge_report_request_fibers(uint32_t count) {
    _Atomic(uint64_t)* p = g_request_fibers_ptr;
    if (p) {
        atomic_store_explicit(p, (uint64_t)count, memory_order_relaxed);
    }
}


/** Execute PHP script with zend_try protection. Returns 1 on success, 0 on bailout. */
int oxphp_execute_script_safe(void *file_handle);

/** At the end of a script's own code, before its shutdown functions: a drain's
 *  interrupt still pending ends that code, which the engine would otherwise
 *  first do in the first shutdown function. Call inside the script's
 *  zend_try: it can bail out. */
void oxphp_bridge_settle_drain_interrupt(void);

/** Initialise a primary script's zend_file_handle from an already-open file
 *  descriptor, wrapped in a PHP stream the handle owns. Returns 0, or -1 when no
 *  stream could be made (the descriptor is then still the caller's to close).
 *  `path` is the verified, symlink-resolved location of the open file; it
 *  becomes both the handle's `filename` (OPcache lookup, chdir) and its
 *  `opened_path` (`__FILE__`). Call inside a request. */
int oxphp_file_handle_init_fd(void *file_handle, int fd, const char *path);

/** Make a file PHP reads as source fail to open, as it does for a size of -1,
 *  when the stream it is read from reports any other negative size, which would
 *  otherwise end the process. For a zend_file_handle PHP has opened; one that
 *  is not over a PHP stream is left as it is. */
void oxphp_stream_size_guard(void *file_handle);

/** Do that for every file opened through zend_stream_open_function. Once, at
 *  MINIT: the pointer is the whole process's, and no other thread runs yet. */
void oxphp_stream_size_guard_install(void);

/** Apply open_basedir to a script handed over by oxphp_file_handle_init_fd() at
 *  the point the engine applies it to a script it opens by name: when the file
 *  is compiled, in front of OPcache. A refusal is reported the way the engine
 *  reports a primary script it cannot open. Once, after php_module_startup(),
 *  before any worker thread runs. */
void oxphp_script_guard_install(void);

/** Wraps zend_compile_file, in front of OPcache, and zend_compile_string, so that
 *  a class name a compile numbers on this thread alone gives its class-lookup
 *  slot up where another thread's names can carry the same number. Once, after
 *  php_module_startup(), before any worker thread runs. */
void oxphp_compile_slots_install(void);

/** Build the engine's opcode handler table, which storing a script in OPcache's
 *  file cache otherwise builds on first use, unlocked, on whichever threads get
 *  there together. Once, after php_module_startup(), before any other thread
 *  runs PHP. */
void oxphp_opcode_handlers_table_build(void);

/** Close the calling thread's persistent resources. Last PHP call before ts_free_thread(). */
void oxphp_bridge_destroy_persistent_list(void);

/** Delete the calling thread's max_execution_time timer if it still has one: a
 *  thread whose last request failed to start keeps it. Just before
 *  oxphp_bridge_destroy_persistent_list(). */
void oxphp_bridge_delete_execution_timer(void);

/** Wrap every loaded module's RSHUTDOWN so that a bailout inside it is caught
 *  and recorded for the thread instead of reaching the engine, which from PHP
 *  8.4.28 / 8.5.13 ends the process there. Once, after php_module_startup(),
 *  before any other thread runs PHP. Returns how many modules were left
 *  unwrapped, and the name of the first in *first_unguarded (NULL when none). */
int oxphp_bridge_guard_request_shutdown(const char **first_unguarded);

/** Name of the first module whose RSHUTDOWN a bailout cut short on this thread
 *  since the last call, or NULL; clears it. */
const char *oxphp_bridge_take_interrupted_request_shutdown(void);

/* ─── Worker Mode Metrics Getters ─────────────────────────── */

/** Set the exit flag, for a retire of the runtime's own: the serve loop takes
 *  it at once. Idempotent. The reason is not set here: the serve loop records
 *  'scheduled' (1) when the flag is what it exits on. */
void oxphp_bridge_schedule_exit(void);

/** Set the exit flag for Worker::scheduleExit(): the serve loop stops taking
 *  requests and lets those in flight finish first. Leaves an exit the runtime
 *  scheduled as it is. */
void oxphp_bridge_schedule_planned_exit(void);

/** True once an exit has been scheduled for the current worker. */
bool oxphp_bridge_is_exit_scheduled(void);

/** Get the exit reason for the last worker mode exit
 *  (0=none, 1=scheduled, 2=max_memory, 3=error). */
uint8_t oxphp_bridge_get_exit_reason(void);

/** Get the number of requests completed by this worker. */
uint64_t oxphp_bridge_get_requests_done(void);

/** Increment requests_done by 1 and return the new value. Called from Rust
 *  at the start of each request handling — both traditional mode
 *  (per-request in execute_request) and worker mode (per-handler-dispatch
 *  in scheduler). Thread-local; survives per-request resets. */
uint64_t oxphp_bridge_increment_requests_done(void);

/** Process resident set size (RSS) in bytes.
 *  Linux: the resident page count, the second field of /proc/self/statm,
 *  times the page size, read through a descriptor each thread opens once and
 *  keeps. Where statm cannot be opened or parsed, getrusage() ru_maxrss: the
 *  process's peak RSS, not its current one.
 *  macOS: getrusage() ru_maxrss, the peak as well (bytes on Darwin).
 *  Other systems: 0, logged once. Also 0 when getrusage() fails. */
uint64_t oxphp_bridge_get_rss_bytes(void);

/** Configured per-worker memory cap in bytes (0 = unlimited). */
uint64_t oxphp_bridge_get_max_memory_bytes(void);

/** PHP memory usage that ended this worker for passing its cap, as the serve
 *  loop measured it. Meaningful only when the exit reason is 2, max_memory. */
uint64_t oxphp_bridge_get_exit_memory_bytes(void);

/** Check if the current handler invocation failed (fatal error/bailout). */
bool oxphp_bridge_get_handler_failed(void);

/* ─── Fiber TLS Context Callbacks ──────────────────────── */

/** Rust callback: save current fiber's TLS context. */
typedef void (*oxphp_fiber_save_ctx_fn_t)(uint64_t fiber_id);

/** Rust callback: restore a fiber's TLS context. */
typedef void (*oxphp_fiber_restore_ctx_fn_t)(uint64_t fiber_id);

/** Rust callback: drop a fiber's TLS slot (fiber completed/destroyed). */
typedef void (*oxphp_fiber_drop_ctx_fn_t)(uint64_t fiber_id);

/** Register Rust fiber TLS context callbacks (called once at init). */
void oxphp_bridge_set_fiber_ctx_callbacks(
    oxphp_fiber_save_ctx_fn_t save_fn,
    oxphp_fiber_restore_ctx_fn_t restore_fn,
    oxphp_fiber_drop_ctx_fn_t drop_fn
);

/** Save current fiber's Rust TLS context into per-fiber slot. */
void oxphp_bridge_fiber_save_ctx(uint64_t fiber_id);

/** Restore a fiber's Rust TLS context from per-fiber slot. */
void oxphp_bridge_fiber_restore_ctx(uint64_t fiber_id);

/** Drop a fiber's Rust TLS slot (cleanup on fiber destruction). */
void oxphp_bridge_fiber_drop_ctx(uint64_t fiber_id);

/* ─── Fiber Timer Service ──────────────────────────────── */
typedef uint64_t (*oxphp_timer_register_fn_t)(uint64_t duration_ms);
typedef uint32_t (*oxphp_timer_poll_fn_t)(uint64_t *out_ids, uint32_t max_count);
typedef void     (*oxphp_timer_remove_fn_t)(uint64_t timer_id);

void oxphp_bridge_set_timer_callbacks(oxphp_timer_register_fn_t, oxphp_timer_poll_fn_t, oxphp_timer_remove_fn_t);
uint64_t oxphp_bridge_timer_register(uint64_t duration_ms);
/** Write up to max_count expired timer ids into out_ids; returns how many.
 *  Expired timers beyond max_count stay registered and come out of the
 *  following polls — a full buffer means poll again, not that this was all. */
uint32_t oxphp_bridge_timer_poll(uint64_t *out_ids, uint32_t max_count);
void     oxphp_bridge_timer_remove(uint64_t timer_id);

/* === Async Promise Support === */

/* Async worker state (no PHP types — safe without php.h) */
void oxphp_async_reset(void);
void oxphp_async_drop_execution_timer(void);
void oxphp_bridge_set_async_worker(int is_async);
int oxphp_bridge_is_async_worker(void);

/* Capture last fatal error message (from zend_error_cb) for async exception propagation. */
void oxphp_bridge_capture_fatal(const char *msg, size_t len);
char *oxphp_bridge_pop_fatal(void);

/* ─── Async Dispatch Function Pointers ─────────────────────── */

/**
 * Function pointer types for async dispatch (C extension → Rust).
 * The extension calls these to dispatch closures and await results.
 */
typedef int64_t (*oxphp_async_dispatch_fn_t)(
    void *op_array, void *static_vars, void *this_ptr,
    uint32_t argc, void *args, void *closure_zval
);
typedef int (*oxphp_await_dispatch_fn_t)(
    int64_t promise_id, double timeout, void *retval
);
typedef int (*oxphp_await_race_dispatch_fn_t)(
    const int64_t *promise_ids, uint32_t count, double timeout,
    int64_t *out_winner_id, void *retval
);
/* await_any dispatch (Promise.any-style: first FULFILLED wins).
 *
 * Same signature as await_race_dispatch_fn_t. The Rust implementation
 * accumulates rejections via the aggregate-exception API and only
 * succeeds on first fulfilled promise.
 *
 * Return codes:
 *   0  : success — *out_winner_id and retval populated.
 *   -2 : timeout — TimeoutException already thrown via aggregate API.
 *   -3 : all rejected — AggregateAsyncException already thrown via aggregate API.
 *   -4 : unknown / already-awaited promise id — *out_winner_id holds the bad id.
 *   -1 : other internal error.
 */
typedef int (*oxphp_await_any_dispatch_fn_t)(
    const int64_t *promise_ids, uint32_t count, double timeout,
    int64_t *out_winner_id, void *retval
);

typedef int (*oxphp_fiber_await_fn_t)(int64_t promise_id, double timeout, void *retval);
typedef int (*oxphp_in_fiber_check_fn_t)(void);
typedef int (*oxphp_fiber_yield_fn_t)(void);
typedef int (*oxphp_fiber_sleep_fn_t)(uint64_t duration_us);
typedef int (*oxphp_fiber_fd_wait_fn_t)(int fd, uint64_t timeout_us);

/** Register Rust async dispatch callbacks (called once at init). */
void oxphp_bridge_set_async_dispatch(oxphp_async_dispatch_fn_t fn);
void oxphp_bridge_set_await_dispatch(oxphp_await_dispatch_fn_t fn);
void oxphp_bridge_set_await_race_dispatch(oxphp_await_race_dispatch_fn_t fn);
void oxphp_bridge_set_await_any_dispatch(oxphp_await_any_dispatch_fn_t fn);
void oxphp_bridge_set_fiber_await(oxphp_fiber_await_fn_t fn);
int oxphp_bridge_fiber_await(int64_t promise_id, double timeout, void *retval);

/** Register the SAPI cooperative-yield helper, and call it. Yields the
 *  current task fiber for one scheduler cycle so the fiber-aware
 *  await_race / await_any poll loops do not pin the worker. Returns 1 if it
 *  suspended (in a fiber), 0 if not in a fiber, -3 if cancelled while
 *  yielded. */
void oxphp_bridge_set_fiber_yield(oxphp_fiber_yield_fn_t fn);
int oxphp_bridge_fiber_yield(void);

/** Register the SAPI's fiber sleep — the suspend point behind oxphp_usleep().
 *  Rust reaches it only through oxphp_pool_park_guarded(), which holds back
 *  the bailout a drain kill ends it with. The bridge's flush calls it from C,
 *  to wait for room in a stream's queue. */
void oxphp_bridge_set_fiber_sleep(oxphp_fiber_sleep_fn_t fn);

/** Register the SAPI's wait for a descriptor to turn readable, which parks
 *  the calling fiber as a sleep does, until the descriptor is readable or
 *  `timeout_us` has passed. Returns what the sleep returns: 1 once the wait is
 *  over, either way; 0 where the fiber cannot be parked on it. The bridge's
 *  flush parks on it for room in a stream's queue. */
void oxphp_bridge_set_fiber_fd_wait(oxphp_fiber_fd_wait_fn_t fn);

/** Register the SAPI predicate behind `oxphp_bridge_in_fiber`. The bridge
 *  has no way to tell on its own — `EG(current_fiber_context)` is non-null
 *  on the main thread of every request, and a user-level `Fiber::start()`
 *  installs a context that the oxphp scheduler does not own. The SAPI
 *  keys the predicate off its private `oxphp_current_fiber` __thread
 *  pointer, which is the only authoritative source. */
void oxphp_bridge_set_in_fiber_check(oxphp_in_fiber_check_fn_t fn);

/* What `oxphp_bridge_in_fiber` answers about the calling code. */
/* No fiber the server runs a request or task on is running on this thread, and
 * no scheduler of them is either (a request in traditional mode, no SAPI
 * callback registered: unit tests, bare CLI without the extension), or one such
 * fiber is, with nothing blocked, and the caller is on a context nested in it,
 * such as a userland Fiber. A wait holds the thread. */
#define OXPHP_IN_FIBER_NO 0
/* On such a fiber's own context, with neither fiber switching nor the server's
 * parking blocked: the only place `oxphp_bridge_fiber_await` can suspend. */
#define OXPHP_IN_FIBER_CAN_PARK 1
/* Such a fiber is running, and fiber switching or the server's parking is
 * blocked, on its own context or one nested in it; or none is, while a
 * scheduler of them runs on the thread, so the caller is on that scheduler's own
 * frame, between two slices. A wait holds the thread, and a request or task
 * parked on it cannot run until the wait ends: where that is the other end, it
 * never answers. */
#define OXPHP_IN_FIBER_PARK_REFUSED 2

/* One of OXPHP_IN_FIBER_*. Cheap (single function pointer call). Used by
 * Shared\Channel and the await fan-outs to choose between suspending on a
 * synthetic promise and waiting on the thread. */
int oxphp_bridge_in_fiber(void);

/** Register the SAPI predicate behind `oxphp_bridge_request_end_pending`.
 *  Same reason as the in-fiber check: what it reads (EG(timed_out), the
 *  current fiber's task cancel cell) lives on the SAPI side. */
typedef int (*oxphp_request_end_check_fn_t)(void);
void oxphp_bridge_set_request_end_check(oxphp_request_end_check_fn_t fn);

/* Returns 1 if the request or async task running on this thread has an
 * interrupt pending that the engine will end it with at its next opcode
 * boundary, else 0. For native blocking waits, which are not an opcode
 * boundary: one that polls this can step aside and let the engine act.
 * Returns 0 when no SAPI callback is registered. */
int oxphp_bridge_request_end_pending(void);

/* Ends, as failed, the decorated calls a bailout left open on the context the
 * calling thread is running, a fiber's or its main one. Call before
 * php_request_shutdown(), so that what its shutdown functions call is not taken
 * for part of those calls. */
void oxphp_bridge_decorator_abandon(void);
void oxphp_bridge_set_decorator_abandon(void (*fn)(void));

/** Register the SAPI getter behind `oxphp_bridge_current_task_trace`: the
 *  task fiber running on the thread is the SAPI's to know, as for the
 *  in-fiber check. */
typedef const void *(*oxphp_task_trace_fn_t)(void);
void oxphp_bridge_set_task_trace_getter(oxphp_task_trace_fn_t fn);

/* The trace context the async task running on this thread was spawned with
 * (the `task_trace` of oxphp_bridge_async_spawn, borrowed), or NULL when no
 * task fiber runs here or no SAPI getter is registered. */
const void *oxphp_bridge_current_task_trace(void);

/* A bailout that ended a call into PHP made from Rust code — a Shared\*
 * handler, the idle-timeout eviction, the teardown of a Shared\Pool — held
 * back so the Rust frames could return. Pending: 1 while held, else 0 —
 * for the Rust code, which must neither throw nor log on its way out, nor
 * call into PHP again. Take: the same answer, and the flag is cleared — for
 * the C code the Rust code returns to, which raises it again: the dispatch
 * stubs, the serve loop's idle point, oxphp_plugin_free_object() and the
 * scheduler's promise release. */
int oxphp_bridge_deferred_bailout_pending(void);
int oxphp_bridge_take_deferred_bailout(void);

/* 1 from the moment the calling thread goes past memory_limit until the script
 * that did is ended: the engine calls no callback and no destructor meanwhile. */
int oxphp_bridge_out_of_memory(void);

/** Call Rust async dispatch. Returns promise_id (>= 0) or -1 on error. */
int64_t oxphp_bridge_async_dispatch(
    void *op_array, void *static_vars, void *this_ptr,
    uint32_t argc, void *args, void *closure_zval
);

/** Call Rust await dispatch. Returns 0 (success), -1 (error), -2 (timeout). */
int oxphp_bridge_await_dispatch(int64_t promise_id, double timeout, void *retval);

/** Call Rust await_race dispatch. Races multiple promises, returns the first to complete.
 *  On success: *out_winner_id is the winning promise ID, retval has the result.
 *  Returns 0 (success), -1 (error), -2 (timeout). */
int oxphp_bridge_await_race_dispatch(
    const int64_t *promise_ids, uint32_t count, double timeout,
    int64_t *out_winner_id, void *retval
);

/** Call Rust await_any dispatch. First FULFILLED promise wins; rejections accumulate.
 *  On success: *out_winner_id is the winning promise ID, retval has the result.
 *  Returns 0 (success), -1 (error), -2 (timeout), -3 (all rejected). */
int oxphp_bridge_await_any_dispatch(
    const int64_t *promise_ids, uint32_t count, double timeout,
    int64_t *out_winner_id, void *retval
);

/* ─── Non-Blocking Await Poll ──────────────────────────────── */
typedef int (*oxphp_await_poll_fn_t)(int64_t promise_id);
void oxphp_bridge_set_await_poll(oxphp_await_poll_fn_t fn);
int  oxphp_bridge_await_poll(int64_t promise_id);

/* ─── Async Promise Cleanup ─────────────────────────────────── */
typedef void (*oxphp_cleanup_promises_fn_t)(void);
void oxphp_bridge_set_cleanup_promises(oxphp_cleanup_promises_fn_t fn);
void oxphp_bridge_cleanup_outstanding_promises(void);

/* Per-fiber variant: drains only promises owned by the given request fiber.
 * Called by the fiber scheduler when a request fiber completes; the
 * thread-wide drain above stays reserved for RSHUTDOWN (one request per
 * thread, or final worker-thread teardown). */
typedef void (*oxphp_cleanup_promises_for_fiber_fn_t)(uint64_t fiber_id);
void oxphp_bridge_set_cleanup_promises_for_fiber(oxphp_cleanup_promises_for_fiber_fn_t fn);
void oxphp_bridge_cleanup_promises_for_fiber(uint64_t fiber_id);

/* Whether that cleanup would find a promise of the fiber's. */
typedef bool (*oxphp_fiber_owns_promises_fn_t)(uint64_t fiber_id);
void oxphp_bridge_set_fiber_owns_promises(oxphp_fiber_owns_promises_fn_t fn);
bool oxphp_bridge_fiber_owns_promises(uint64_t fiber_id);

/* ─── Deferred Promise Drain (worker mode) ───────────────────
 * A finished request fiber's still-running fire-and-forget promises are moved
 * to a thread-local deferred list instead of blocking the worker in block_on
 * during finalize. `poll` drains ready/expired entries non-blockingly and is
 * called from the scheduler tick; `has` reports whether any remain so the
 * worker loop keeps ticking (rather than blocking in worker_wait) until they
 * are reclaimed. */
typedef void (*oxphp_poll_deferred_drains_fn_t)(void);
typedef int  (*oxphp_has_deferred_drains_fn_t)(void);
void oxphp_bridge_set_deferred_drain_callbacks(oxphp_poll_deferred_drains_fn_t poll,
                                               oxphp_has_deferred_drains_fn_t pending);
void oxphp_bridge_poll_deferred_drains(void);
int  oxphp_bridge_has_deferred_drains(void);

/* ─── Async Task Scheduler: descriptor-aware idle backoff ─────
 * Registered by the PHP extension (not Rust). The async driver's idle pause is
 * otherwise a blind sleep, so a task fiber parked on a socket only learns its
 * peer replied on the following tick — up to a whole interval of latency on
 * every round trip, which on a chatty protocol dominates the cost of the
 * hooked I/O. When any task fiber is parked on a descriptor this waits on those
 * descriptors for the same interval instead and returns 1, telling the driver
 * not to sleep on top of it. Returns 0 when nothing is parked (or the extension
 * is absent), leaving the driver's own backoff in charge. */
typedef int (*oxphp_async_io_backoff_fn_t)(uint64_t ns);
void oxphp_bridge_set_async_io_backoff_fn(oxphp_async_io_backoff_fn_t fn);
int  oxphp_bridge_async_io_backoff(uint64_t ns);

/* ─── Async Task Scheduler: nearest deadline it is holding ────
 * Registered by the PHP extension (not Rust). Nanoseconds until the earliest
 * deadline carried by a parked task fiber — a per-call await timeout or a
 * hooked socket's read/write deadline. 0 when no parked fiber has one (or the
 * extension is absent), 1 when one has already elapsed. The driver's idle pause
 * widens over time for events only another thread can announce; a deadline set
 * on the driver's own thread is not one of those, so the pause is cut short at
 * this value and such a deadline is honoured to its own precision. */
typedef uint64_t (*oxphp_async_next_deadline_fn_t)(void);
void     oxphp_bridge_set_async_next_deadline_fn(oxphp_async_next_deadline_fn_t fn);
uint64_t oxphp_bridge_async_next_deadline_ns(void);

/* ─── Current Request Fiber Identity ─────────────────────────
 * Registered by the PHP extension (not Rust): returns the fiber_id of the
 * request fiber currently executing on this thread, or 0 outside fiber
 * context. Rust reads it to tag async promise ownership at creation. */
typedef uint64_t (*oxphp_current_fiber_id_fn_t)(void);
void oxphp_bridge_set_current_fiber_id_fn(oxphp_current_fiber_id_fn_t fn);
uint64_t oxphp_bridge_current_fiber_id(void);

/* Registered by the PHP extension: non-zero while an async task runs on this
 * thread whose code its dispatcher found in request memory rather than in
 * OPcache shared memory, 0 elsewhere and when the extension is absent. Rust
 * passes it on to the tasks that task dispatches: a closure it creates is part
 * of its code. */
typedef int (*oxphp_current_task_code_in_request_memory_fn_t)(void);
void oxphp_bridge_set_current_task_code_in_request_memory_fn(
    oxphp_current_task_code_in_request_memory_fn_t fn);
int oxphp_bridge_current_task_code_in_request_memory(void);

/* ─── libc wait interposition (RUNTIME_HOOKS category "net") ──
 * This library defines poll() and sits ahead of libc in the symbol search
 * order, so every poll() the process makes arrives here first. Almost all of
 * them are forwarded untouched. The exception is a poll() that libphp.so issues
 * to wait — any timeout but zero, an infinite one included — from inside a
 * request or task fiber: connecting a socket, an OpenSSL handshake or record
 * read, a write waiting for buffer room. Those are
 * the waits PHP makes below its stream layer, where no ops-table hook can reach,
 * and this is where the fiber is suspended instead of the worker thread.
 *
 * The caller is identified by the address poll() returns to, matched against the
 * executable segments of the shared object that contains `libphp_anchor`; every
 * other caller (the Rust runtime, libc, other libraries) sees libc's poll() and
 * nothing else.
 *
 * `fn` is called with the caller's own descriptor set and the time left, and
 * answers what happened to the wait. NULL uninstalls. Returns 0 on success, -1
 * when the interposition cannot be made safe: the anchor is not inside a shared
 * object, so there is no range to recognise PHP's calls by. Returns -2 when the
 * poll() that libphp is bound to is not this library's own, so that nothing would
 * reach `fn`. Returns -3 when the anchor sits in the main executable — the PHP CLI
 * binary, which carries the engine inside itself — whose own poll() calls could not
 * be told from the host's (the Rust runtime's, in the server): not a fault of the
 * installation, there is simply no libphp to intercept. */
typedef enum {
    OXPHP_NET_PARK_WOKE = 1,       /* a descriptor may be ready: look again */
    OXPHP_NET_PARK_DECLINED = 0,   /* nothing was parked: do the wait natively */
    OXPHP_NET_PARK_CANCELLED = -1, /* the fiber was cancelled or is unwinding */
    OXPHP_NET_PARK_DEADLINE = -2,  /* the time ran out while parked */
} oxphp_net_park_result;

struct pollfd;
typedef int (*oxphp_net_park_fn_t)(struct pollfd *fds, unsigned long nfds, int timeout_ms);
int oxphp_bridge_set_net_park_fn(oxphp_net_park_fn_t fn, const void *libphp_anchor);

/* The same interposition for the waits libcurl makes inside a transfer
 * (RUNTIME_HOOKS category "curl"): a poll() returning into the shared object
 * that exports curl_easy_perform is handed to `fn`, on the same terms as above.
 * A wait `fn` answers as cancelled fails, to libcurl, with ENOMEM, which ends
 * the libcurl call it is in — curl_easy_perform() with the transfer, a
 * curl_multi_wait() with CURLM_UNRECOVERABLE_POLL — where a timeout would be one
 * more turn of its loop.
 *
 * NULL uninstalls. Returns 0 on success, -2 and -3 as above (`libphp_anchor` is
 * what tells the PHP CLI binary apart), and -4 when there is no libcurl to tell
 * apart: none is loaded, or it is linked into libphp itself. */
int oxphp_bridge_set_curl_park_fn(oxphp_net_park_fn_t fn, const void *libphp_anchor);

/* While raised, every poll() libphp makes to wait (a timeout of zero is not one),
 * on this thread, is answered at once as a timeout, whether or not a fiber is running. Meant for one
 * case: a connect whose wait ended because the request was being torn down, which
 * goes on to try the next address of the host name and would wait for it on the
 * thread — and that teardown runs outside any fiber, so the check that sends a
 * poll() to the park callback never lets the connect's next wait reach it. Raised
 * by the callback when it sees that wait end that way, lowered by the code that
 * ends the connect or the teardown. */
void oxphp_bridge_net_set_abort(int on);

/* ─── Async Exception Details ────────────────────────────── */
void oxphp_bridge_set_async_exception(const char *cls, const char *msg);
const char *oxphp_bridge_get_async_exc_class(void);
const char *oxphp_bridge_get_async_exc_message(void);
void oxphp_bridge_clear_async_exception(void);

/* ─── Async Aggregate Exception (multi-error) ────────────────────
 *
 * Used by oxphp_bridge_await_any_dispatch when accumulating rejections
 * from multiple promises. Buffer is __thread-local; one buffer per
 * worker thread. clear() must be called before push() sequence; throw()
 * synthesises a PHP exception from the accumulated entries and clears
 * the buffer.
 */
void oxphp_bridge_aggregate_clear(void);

void oxphp_bridge_aggregate_push(
    const char *exception_class,   /* PHP class name, NUL-terminated UTF-8; nullable → "OxPHP\\Async\\AsyncException" */
    const char *message,           /* nullable → empty */
    int64_t promise_id
);

/* Throws OxPHP\Async\AggregateAsyncException with accumulated entries.
 * Returns 0 on success, -1 if the AggregateAsyncException class can't be
 * looked up. Always clears the buffer (even on failure). */
int oxphp_bridge_aggregate_throw(void);

/* Throws OxPHP\Async\TimeoutException with partial errors (from the buffer)
 * + pending ids (from the parameters). pending_ids is an array of
 * pending_count int64 values. Always clears the buffer.
 * Returns 0 on success, -1 on class lookup failure. */
int oxphp_bridge_aggregate_throw_timeout(
    const int64_t *pending_ids,
    uint32_t pending_count
);

/* The remaining async functions use PHP types (zval, HashTable, zend_op_array)
 * and are only available when PHP headers have been included first.
 * Rust FFI uses *mut c_void for all these pointer types. */
#ifdef PHP_H

/* Freeze a zval in-place: arrays get IS_ARRAY_IMMUTABLE, strings get refcount flags cleared.
 * Saves original state into out params for later unfreeze.
 * Returns 0 on success, -1 if type cannot be frozen (IS_OBJECT, IS_RESOURCE). */
int oxphp_freeze_zval(zval *zv, uint32_t *out_orig_refcount, uint32_t *out_orig_gc_flags, uint32_t *out_orig_type_flags);

/* Unfreeze a zval, restoring original refcount and flags. */
void oxphp_unfreeze_zval(zval *zv, uint32_t orig_refcount, uint32_t orig_gc_flags, uint32_t orig_type_flags);

/* Deep-copy a zval using emalloc on the target thread. Result is thread-independent. */
void oxphp_deep_copy_zval(zval *dst, const zval *src);

/* Free a deep-copied zval. */
void oxphp_deep_free_zval(zval *zv);

/* === Portable (cross-thread) serialization ===
 * Serialize zvals into a flat system-malloc'd buffer that can safely cross
 * ZTS thread boundaries. The receiver calls deserialize on its own thread,
 * which allocates via emalloc on the correct per-thread heap. */

/* Serialize `argc` zvals into a portable buffer.
 * Returns 0 on success, -1 on failure.
 * On success, *out_buf and *out_len are set (caller owns, free with oxphp_portable_free). */
int oxphp_portable_serialize(const zval *args, uint32_t argc,
                             unsigned char **out_buf, size_t *out_len);

/* Serialize a HashTable (e.g. closure static_vars) into a portable buffer.
 * Returns 0 on success, -1 on failure. */
int oxphp_portable_serialize_ht(HashTable *ht,
                                unsigned char **out_buf, size_t *out_len);

/* Serialize a closure's table of variables for a task's thread, as
 * oxphp_portable_serialize_ht() does, except that a slot holding a reference
 * is read back as one: a `static` a call has set is a reference, and a release
 * build of the engine reads one whose initializer the compiler did not fold to
 * a literal as a reference without checking. Returns 0 on success, -1 on
 * failure. */
int oxphp_portable_serialize_closure_vars(HashTable *ht,
                                          unsigned char **out_buf, size_t *out_len);

/* Deserialize a portable buffer into `argc` zvals on the current thread's heap.
 * `out` must point to pre-allocated (zeroed) zval storage for argc zvals. */
int oxphp_portable_deserialize(const unsigned char *buf, size_t len,
                               uint32_t argc, zval *out);

/* Deserialize a portable buffer produced by oxphp_portable_serialize_ht or
 * oxphp_portable_serialize_closure_vars into a new HashTable on the current
 * thread's heap.
 * Returns 0 on success, -1 on failure. Caller owns the returned HashTable. */
int oxphp_portable_deserialize_ht(const unsigned char *buf, size_t len,
                                  HashTable **out_ht);

/* Free a buffer returned by oxphp_portable_serialize, oxphp_portable_serialize_ht or
 * oxphp_portable_serialize_closure_vars. */
void oxphp_portable_free(unsigned char *buf);

/* Iterate a PHP array (passed as zval*) and portbuf-serialize each value
 * independently. Useful for batch channel send: each array element becomes
 * one channel payload.
 *
 * Returns 0 on success, -1 on internal failure, -3 if the zval is not an
 * array. On success:
 *   *out_concat      — libc::malloc'd buffer with all per-element portbufs
 *                      concatenated (NULL when total length == 0).
 *   *out_concat_len  — total byte length.
 *   *out_offsets     — libc::malloc'd [size_t; n+1] array of payload
 *                      boundaries (NULL when n == 0).
 *   *out_n           — number of elements (== number of payloads).
 *
 * Caller frees both outputs via oxphp_portable_free (forwards to libc::free).
 * String keys are ignored — the array is treated as a values-only sequence,
 * mirroring PHP's `array_values()` semantics for batch operations. */
int oxphp_iter_array_to_portbufs(const zval *arr,
                                  unsigned char **out_concat,
                                  size_t *out_concat_len,
                                  size_t **out_offsets,
                                  size_t *out_n);

/* Deserialize a portbuf and append the resulting zval to `arr` via
 * zend_hash_next_index_insert (indexed push). Returns 0 on success,
 * -1 on deserialize failure. `arr` must already be a zval of type
 * IS_ARRAY (caller initialises via array_init_size / oxphp_ret_array_init). */
int oxphp_arr_push_portbuf(zval *arr, const unsigned char *buf, size_t len);

/* Free a HashTable returned by oxphp_portable_deserialize_ht. */
void oxphp_portable_free_ht(HashTable *ht);

/* Closure inspection */

/* A closure's bound $this, as the engine hands it out: a zval up to PHP 8.5,
 * the object itself from 8.6, where zend_get_closure_this_ptr() and
 * zend_create_closure() switched to zend_object *. Callers on the Rust side
 * only carry the pointer from oxphp_closure_get_this() to
 * oxphp_reconstruct_async_closure(), so its type never leaves C. */
#if PHP_VERSION_ID >= 80600
typedef zend_object oxphp_closure_this;
#else
typedef zval oxphp_closure_this;
#endif

void *oxphp_closure_get_op_array(zval *closure);
int oxphp_closure_get_static_vars(zval *closure, HashTable **out_ht);
int oxphp_closure_has_this(zval *closure);
oxphp_closure_this *oxphp_closure_get_this(zval *closure);

/* Borrow proxy */
void oxphp_bridge_set_borrow_proxy_ce(zend_class_entry *ce);
void oxphp_create_borrow_proxy(zval *dst);

/* Check if a HashTable contains any IS_RESOURCE or non-Shareable IS_OBJECT values.
 * Shareable objects (implementing OxPHP\Shared\Shareable) are allowed through.
 * Recurses into nested arrays. Returns 1 if a non-shareable value is found, 0 if clean.
 * Dereferences IS_REFERENCE wrappers. */
int oxphp_ht_has_non_shareable_objects(HashTable *ht);

/* Copy a zval into an array at a string key (ZVAL_COPY semantics). */
void oxphp_arr_add_zval(zval *arr, const char *key, zval *val);

/* Copy a zval into an array at an integer index (ZVAL_COPY semantics). */
void oxphp_arr_add_index_zval(zval *arr, zend_ulong idx, zval *val);

/* Reconstruct an async closure from a transferred op_array + static_vars on
 * THIS thread's heap (run_time_cache + static_variables MAP_PTR fixups for
 * cross-thread safety). Fills *out_closure (caller dtors with zval_ptr_dtor),
 * fci, fcc. `static_vars` stays the caller's. For a closure made from a
 * function, *out_own_static_vars is the copy of it the closure uses and does
 * not free: the caller destroys it with zend_array_destroy() once the closure
 * is released; NULL otherwise. Returns 0 on success; -1 on failure (fills
 * exc_class/message with malloc'd strings, dtors the closure and the copy).
 * Used by the fiber-mode async scheduler to reconstruct a task closure on the
 * worker thread. */
int oxphp_reconstruct_async_closure(
    zend_op_array *op_array,
    HashTable *static_vars,
    oxphp_closure_this *this_ptr,
    zval *out_closure,
    zend_fcall_info *fci,
    zend_fcall_info_cache *fcc,
    HashTable **out_own_static_vars,
    char **exc_class,
    char **exc_message
);

/* The message of the Error refusing to run `op` on this thread, for a function
 * or class it names that this thread's tables lack, or NULL. The caller
 * releases the string. */
zend_string *oxphp_bridge_function_missing_here(const zend_op_array *op);

/* For a callable PHP resolves through self, static or parent, which it deprecates,
 * or for any callable when `may_change` says PHP code can rewrite it into one before
 * it is resolved: throws the Error that oxphp_scope_callable_check_register()'s
 * observer throws when this thread lacks code of the calling class, and returns
 * true. Does not raise the interrupt: for a caller that refuses before it calls
 * anything. */
bool oxphp_scope_callable_refuse(const zval *callable, bool may_change);

/* ─── Custom Object for Plugin Classes ──────────────────────── */

/**
 * Custom object structure for plugin-defined classes with Rust storage.
 * The `std` field MUST be last — PHP uses container_of arithmetic to find it.
 *
 * Wrapped in OXPHP_CUSTOM_OBJECT_DEFINED so it can also be defined in
 * oxphp_bridge.c (which includes php.h after this header, meaning PHP_H is
 * not yet defined when this block is first seen).
 */
#ifndef OXPHP_CUSTOM_OBJECT_DEFINED
#define OXPHP_CUSTOM_OBJECT_DEFINED
typedef struct {
    void       *rust_data;      /**< Opaque pointer to Rust-allocated data. */
    uint32_t    class_index;    /**< Index into the class registry. */
    zend_object std;            /**< Standard zend_object — MUST be last. */
} oxphp_custom_object;

/**
 * Convert from zend_object* to oxphp_custom_object* using offsetof arithmetic.
 */
#define OXPHP_OBJ(zobj) \
    ((oxphp_custom_object *)((char *)(zobj) - offsetof(oxphp_custom_object, std)))
#endif /* OXPHP_CUSTOM_OBJECT_DEFINED */

/**
 * Allocate and initialize the custom object handler infrastructure.
 * Called from MINIT before registering plugin classes.
 * class_count: number of plugin classes (determines array sizes).
 */
void oxphp_plugin_init_custom_objects(int class_count);

/**
 * Store a class entry in the plugin class CE array.
 * Called during MINIT when registering each class.
 */
void oxphp_plugin_set_class_ce(int index, zend_class_entry *ce);

/**
 * Get the custom object handlers for a given class index.
 * Returns pointer to the zend_object_handlers for that class.
 */
zend_object_handlers *oxphp_plugin_get_handlers(int index);

/**
 * The create_object handler for plugin classes with custom storage.
 */
zend_object *oxphp_plugin_create_object(zend_class_entry *ce);

/**
 * The free_obj handler for plugin classes with custom storage.
 */
void oxphp_plugin_free_object(zend_object *obj);

/**
 * The clone_obj handler for plugin classes with custom storage.
 */
zend_object *oxphp_plugin_clone_object(zend_object *obj);

#endif /* PHP_H */

/* ═══════════════════════════════════════════════════════════
 *  APM Hook Infrastructure
 *  Replace internal PHP function handlers with wrappers that
 *  call Rust before/after callbacks for automatic tracing.
 * ═══════════════════════════════════════════════════════════ */

/** Maximum number of internal functions that can be hooked simultaneously. */
#define OXPHP_APM_MAX_HOOKS 128

/**
 * Callback types: Rust sets these, C calls them around the original handler.
 * class_name is "" for global functions. `this_handle` is the `$this` object
 * handle (0 for global functions / no object receiver) — the before-callback
 * keys connection metadata (PDO DSN) by it. `this_zv` is the `$this` zval
 * pointer (NULL when there is no object receiver) — the before-callback reads
 * plain object properties (e.g. PDOStatement::queryString) through it. It
 * returns non-zero when `$this` is a connection object whose metadata it
 * stored: the wrapper then puts the object in the set below once the callback
 * has returned, since that can hit memory_limit, and a bailout must not unwind
 * through the callback's frames.
 */
typedef int (*oxphp_apm_before_fn_t)(const char *class_name, const char *func_name,
                                      uint32_t argc, void *args, uint32_t this_handle,
                                      void *this_zv);
typedef void (*oxphp_apm_after_fn_t)(const char *class_name, const char *func_name,
                                      uint32_t argc, void *args, void *return_value);

/** Set the before-hook callback (called by Rust during init). */
void oxphp_apm_set_before(oxphp_apm_before_fn_t fn);

/** Set the after-hook callback (called by Rust during init). */
void oxphp_apm_set_after(oxphp_apm_after_fn_t fn);

/**
 * Register a function for hooking. Called by Rust before PHP startup.
 * class_name may be NULL or "" for global functions.
 */
void oxphp_apm_register_hook(const char *class_name, const char *func_name);

/**
 * Approve registered hooks against loaded extensions. Called from MINIT.
 * Validates each pending hook target exists in CG tables.
 * Returns the number of approved hooks (available for installation).
 */
int oxphp_apm_approve_registered_hooks(void);

/**
 * Returns the number of approved hooks (global, available after MINIT).
 */
int oxphp_apm_hook_count_approved(void);

/**
 * Install approved hooks into this thread's function tables.
 * Called from RINIT. Idempotent — no-op after first call per thread.
 */
void oxphp_apm_install_on_thread(void);

/**
 * Restore all hooked functions to their original handlers on this thread.
 * Safe to call even if no hooks were installed.
 */
void oxphp_apm_unhook_all(void);

/** Get number of hooks currently installed on this thread (diagnostics). */
int oxphp_apm_hook_count_installed(void);

/**
 * Whether `$this` (the hook's `this_zv`) is in the set of connection objects
 * the APM plugin has described on this thread. The engine drops each object
 * from the set as it frees it; anything but an object is never in it.
 */
int oxphp_apm_conn_is_marked(void *this_zv);

/**
 * Empty the set and free it, without taking back the engine's registrations
 * of its members. Only where no object of the thread is freed before the
 * engine has destroyed or rebuilt those registrations: before
 * `php_request_startup`, after `php_request_shutdown`, or once the thread
 * runs no more PHP. Otherwise freeing a member would write to freed memory.
 */
void oxphp_apm_conn_forget_all(void);

/* ─── Profiler observer ──────────────────────────
 * Per-thread observer state used by the ox_profiler plugin. The C
 * Observer callbacks live in this library; Rust drives them via the
 * four entry points below and consumes batched events through
 * oxphp_profiler_flush_span_events (defined in Rust, called from C). */

/* Mode byte. Mirrors src/profiling/mod.rs::ProfilingMode. */
#define OXPHP_PROFILING_MODE_OFF         0
#define OXPHP_PROFILING_MODE_APM_ONLY    1
#define OXPHP_PROFILING_MODE_PROFILE_ALL 2

/* Event kind tag inside the ring buffer. */
#define OXPHP_SPAN_EVENT_KIND_BEGIN 1
#define OXPHP_SPAN_EVENT_KIND_END   2

/* Where a BEGIN's span hangs. The span opened last is its parent unless
 * a suspended fiber left its own calls open on top: then the parent is
 * named, or is none of the recorded calls. parent_seq names the recorded
 * call it was made in for both LAST and SEQ, 0 when there is none. */
#define OXPHP_SPAN_PARENT_LAST 0   /* the span opened last              */
#define OXPHP_SPAN_PARENT_SEQ  1   /* the span whose BEGIN carried parent_seq */
#define OXPHP_SPAN_PARENT_NONE 2   /* no recorded call: the innermost span
                                    * the observer did not open          */

/* Ring-buffer event. Sized to fit one cache line (64 bytes). Field
 * order is load-bearing — Rust mirrors it via #[repr(C)] in
 * src/profiling/flush.rs. */
typedef struct ox_span_event_s {
    uint8_t  kind;             /* OXPHP_SPAN_EVENT_KIND_*               */
    uint8_t  parent_kind;      /* OXPHP_SPAN_PARENT_*, BEGIN only       */
    uint16_t name_len;         /* bytes in name_ptr (0 if anonymous)    */
    uint32_t reserved1;        /* keep zero — alignment / future flags  */
    uint64_t seq;              /* monotonic per-thread BEGIN counter    */
    uint64_t ts_ns;            /* CLOCK_MONOTONIC                       */
    uint64_t cpu_ns;           /* CLOCK_THREAD_CPUTIME_ID               */
    int64_t  mem;              /* zend_memory_usage(0)                  */
    int64_t  mem_peak;         /* zend_memory_peak_usage(0)             */
    const char *name_ptr;      /* points into g_prof.name_arena         */
    uint64_t parent_seq;       /* the call it was made in, BEGIN only   */
} ox_span_event_t;

/* Set the per-thread profiling mode. Called from Rust at RINIT,
 * before php_request_startup(). When mode != PROFILE_ALL, the
 * observer begin/end callbacks early-return; when mode ==
 * PROFILE_ALL, they record events into the TLS ring buffer.
 * Setting OFF also resets the ring buffer / open-stack state. */
void oxphp_bridge_set_profiling_mode(uint8_t mode);

/* Read the current per-thread mode. Used by tests and by the
 * observer init callback to decide whether to attach handlers. */
uint8_t oxphp_bridge_get_profiling_mode(void);

/* Snapshot the recorded calls of the running fiber context that have
 * not returned yet, for attributing an allocation to a call path.
 *
 * Writes up to `max_depth` u32 seq tags into `dst`, root → current.
 * Returns the depth, OR 255 once a call of this request went
 * unrecorded for the span cap or a full mirror: the path may then
 * miss calls. That is not the run-level truncation flag, which
 * oxphp_bridge_profiler_was_truncated reports. */
uint8_t oxphp_bridge_snapshot_open_stack(uint32_t *dst, uint8_t max_depth);

/* Drain any partial ring-buffer contents into Rust. Called from
 * Rust at RSHUTDOWN, before PROFILING_CONTEXT::finalize. Idempotent
 * (a second call when the buffer is empty is a no-op). */
void oxphp_bridge_profiler_rshutdown_flush(void);

/* Read the per-thread "span cap was reached" flag: 1 once a request
 * hit the cap set by oxphp_bridge_set_profiler_max_spans and stopped
 * recording spans, 0 otherwise. Cleared by set_profiling_mode(OFF),
 * which both executors call after finalizing a request and again
 * before starting the next one. Rust reads it in
 * ProfilingContext::finalize — on the PHP worker thread, which is the
 * only one that can see this thread-local state — and carries it out
 * on the SpanTree. */
uint8_t oxphp_bridge_profiler_was_truncated(void);

/* Read how many calls of this request went unrecorded because the
 * open-call mirror (OXPHP_PROF_OPEN_STACK_MAX) was full, or because they
 * were made inside such a call. Saturates at UINT32_MAX. Cleared by
 * set_profiling_mode(OFF); Rust reads it in ProfilingContext::finalize,
 * next to oxphp_bridge_profiler_was_truncated. */
uint32_t oxphp_bridge_profiler_depth_skipped(void);

/* Set the per-thread "paused" flag for the profiler observer.
 * When 1, calls that begin are not recorded; calls already recorded
 * still close when they return. Default 0 (not paused). Cleared on
 * set_profiling_mode(OFF). */
void oxphp_bridge_set_profiling_paused(uint8_t paused);

/* Read the per-thread paused flag. */
uint8_t oxphp_bridge_is_profiling_paused(void);

/* Recorded calls the observer can keep open at once. A call begun while
 * all are taken is not recorded, and is counted instead
 * (oxphp_bridge_profiler_depth_skipped). Rust's PROFILER_MAX_DEPTH clamp
 * mirrors it as OBSERVER_OPEN_FRAMES_MAX in src/profiling/flush.rs. */
#define OXPHP_PROF_OPEN_STACK_MAX 128

/* One recorded call that has not returned. */
typedef struct {
    uint32_t  seq;        /* its BEGIN's seq: the span cap, a uint32_t,
                           * keeps every seq below 2^32 */
    uint32_t  unrecorded; /* calls begun in the same fiber context while
                           * this was its innermost recorded call, not
                           * recorded, and not yet returned */
    uint32_t  cut_at;     /* 0, or the `unrecorded` count at which the
                           * outermost of those calls the full mirror kept
                           * out sits: while it is open, every call made in
                           * it is kept out too */
    uintptr_t fn;         /* execute_data->func at BEGIN */
    uintptr_t ctx;        /* EG(current_fiber_context) at BEGIN */
} oxphp_prof_frame_t;

/* One request's share of the observer state, moved off the thread while
 * that request is parked. The buffers are deliberately absent: park drains
 * the ring buffer into the request's own span stack before it travels, so
 * only the counters and the open-call mirror have to be carried — about
 * 4 KiB rather than the 24 KiB the buffers add. Park and unpark copy only
 * the occupied part of `open`. */
typedef struct {
    uint8_t   mode;
    uint8_t   paused;
    uint8_t   open_depth;
    uint8_t   open_stack_overflow;
    uint8_t   spans_truncated;
    uint32_t  depth_skipped;
    uint64_t  next_seq;
    oxphp_prof_frame_t open[OXPHP_PROF_OPEN_STACK_MAX];
} oxphp_prof_parked_t;

/* Move this thread's observer state into `dst` and leave the thread in the
 * state a request that has not started profiling finds: mode OFF, counters
 * zero, mirror empty. Drains the ring buffer first — the events in it were
 * recorded by the request being parked and belong in its span stack, which
 * the caller parks immediately afterwards.
 *
 * Called when a request fiber suspends. Without it the whole of the state
 * below is one slot per worker thread, and a worker that admits a second
 * request while this one is parked hands that request the first one's span
 * counter, truncation flag and open-frame mirror. */
void oxphp_bridge_profiler_park(oxphp_prof_parked_t *dst);

/* Put a parked request's observer state back on the thread, undoing
 * oxphp_bridge_profiler_park. Called when the fiber resumes. */
void oxphp_bridge_profiler_unpark(const oxphp_prof_parked_t *src);

/* Read zend_memory_usage(0) — bytes currently allocated on this
 * thread's Zend heap. Per-thread under ZTS, so it describes one
 * worker rather than the process. Two callers: MemoryThresholdDecorator
 * (delta-based threshold detection) and the per-worker memory gauge,
 * sampled at the end of each worker-mode request.
 * Not request-scoped despite the name — zend_memory_usage() returns
 * AG(mm_heap)->size unconditionally, with no check for whether a
 * request is in flight, so between requests it reports the floor the
 * thread is holding rather than zero. */
int64_t oxphp_bridge_get_memory_usage_bytes(void);

/* Attribute resolver context — stack-allocated by an observer init
 * and passed opaquely (as `void *`) into the resolver/resolve
 * callback, then back into the read_attr_arg_* helpers below. Defined
 * here (with forward-declared pointer types so no PHP headers are
 * required) so both the bridge and the SAPI translation units can
 * build it regardless of include order. */
struct _zend_class_entry;
struct _zend_array;
typedef struct {
    struct _zend_class_entry *scope;       /* may be NULL for free functions */
    struct _zend_array       *fn_attrs;    /* func->common.attributes — may be NULL */
    struct _zend_array       *class_attrs; /* scope ? scope->attributes : NULL */
} ox_attr_resolver_ctx_t;

/* The `idx`-th attribute named `attr_name` in `attrs` (idx 0 is the first
 * occurrence), or NULL. `attrs` may be NULL. */
struct _zend_attribute;
struct _zend_attribute *oxphp_bridge_lookup_nth_attribute(
    struct _zend_array *attrs, const char *attr_name, uint32_t idx);

/* Read the parameter name of the `arg_idx`-th constructor argument
 * (the `name:` in `#[Attr(name: value)]`) as a UTF-8 string. NUL-
 * terminates; returns the bytes written (capped at out_cap-1).
 * Returns 0 for a positional argument (NULL name in Zend) or when the
 * attribute / arg doesn't exist. Lets callers map source-order args
 * back to constructor parameters. */
size_t oxphp_bridge_read_attr_arg_name(
    void *attr_resolver_ctx,
    int is_class_scope,
    const char *attr_name,
    uint32_t attr_idx,
    uint32_t arg_idx,
    char *out, size_t out_cap);

/* Number of constructor arguments of the `attr_idx`-th occurrence of
 * `attr_name` in the given scope, or -1 if the attribute is absent. */
int oxphp_bridge_attr_arg_count(
    void *attr_resolver_ctx,
    int is_class_scope,
    const char *attr_name,
    uint32_t attr_idx);

/* Read one constructor argument as a tagged value. Returns the type
 * tag: 1=long, 2=double, 3=string, 4=bool, 5=null, 0=error/absent.
 * For tag 1 the value is in `*out_long`, tag 2 in `*out_double`, tag 4
 * in `*out_bool`, tag 3 copied (NUL-terminated, capped at out_cap-1)
 * into `out`. Output pointers for unused tags are left untouched. */
int oxphp_bridge_read_attr_arg_variant(
    void *attr_resolver_ctx,
    int is_class_scope,
    const char *attr_name,
    uint32_t attr_idx,
    uint32_t arg_idx,
    int64_t *out_long,
    double *out_double,
    int *out_bool,
    char *out, size_t out_cap);

/* Set the per-request span cap. Process-wide, set once at plugin
 * init from ProfilerConfig.max_spans. 0 means "unlimited". A request
 * that reaches the cap stops recording spans and raises the flag
 * oxphp_bridge_profiler_was_truncated reports, which Rust carries
 * out on the SpanTree as `truncated`. */
void oxphp_bridge_set_profiler_max_spans(uint32_t cap);

/* Whether the observer reads the Zend heap (mem, mem_peak) and the thread
 * CPU clock (cpu_ns) on every call. Process-wide, set once at plugin init
 * from PROFILER_CAPTURE_MEM / PROFILER_CAPTURE_CPU; both default to 1. */
void oxphp_bridge_set_profiler_capture(uint8_t mem, uint8_t cpu);

/* Whether the profiler plugin is on. Set at plugin init, before
 * php_module_startup(): PHP takes observers of calls only until it has started. */
void oxphp_bridge_set_profiler_enabled(bool enabled);
bool oxphp_bridge_profiler_enabled(void);

/* ─── Shareable interface ───────────────────
 *
 * OxPHP\Shared\Shareable is an internal-only PHP interface implemented
 * by every Shared\* wrapper type. Registered at MINIT; retained as a
 * process-global class_entry pointer (internal classes survive ZTS
 * per-thread cloning — this pointer is valid in every worker thread).
 */
#ifdef PHP_H
extern zend_class_entry *oxphp_shareable_ce;
#endif

/* Register `OxPHP\\Shared\\Shareable` as an internal interface.
 * Called once from PHP_MINIT_FUNCTION. Returns SUCCESS or FAILURE. */
int oxphp_shareable_register_ce(void);

/* Clear the cached ce pointer. Called from PHP_MSHUTDOWN_FUNCTION. */
int oxphp_shareable_unregister_ce(void);

/* Returns 1 iff z is a zval with an object whose class implements
 * Shareable. Returns 0 for non-objects, non-implementers, or if
 * oxphp_shareable_ce is NULL (not yet registered). Safe to call from
 * any thread after MINIT. Takes an opaque pointer (zval*) so callers
 * that do not include php.h (Rust FFI) can still invoke it. */
int oxphp_is_shareable(void *z);

/* ─── Synthetic promise callbacks ───────────
 *
 * Cross-thread promise plumbing that lets Shared primitives (Channel,
 * Mutex-with-timeout) park a fiber on an arbitrary Rust waker while
 * reusing `oxphp_bridge_fiber_await`. Rust registers four shims at
 * AsyncPlugin::init (main thread); C-side forwarders call through the
 * stored pointers.
 *
 * Contract:
 *   - alloc()      -> int64_t  synthetic promise id (always negative;
 *                               async-pool ids are >= 0, so the two id
 *                               spaces cannot collide).
 *   - resolve(id, payload_bytes, payload_len) -> 1 delivered, 0 noop.
 *   - reject(id, cls_fqn, message)            -> 1 delivered, 0 noop.
 *   - cancel(id)                              -> 1 delivered, 0 noop.
 *
 * Payload bytes are the portable-serialised zval representation of the
 * resolved value (empty buffer = void). See ext/bridge/oxphp_bridge.c
 * `oxphp_portable_serialize/deserialize` for the format.
 */
typedef int64_t (*oxphp_async_synth_alloc_fn_t)(void);
typedef int (*oxphp_async_synth_resolve_fn_t)(int64_t id,
                                               const uint8_t *payload_bytes,
                                               size_t payload_len);
typedef int (*oxphp_async_synth_reject_fn_t)(int64_t id,
                                              const char *cls_fqn,
                                              const char *message);
typedef int (*oxphp_async_synth_cancel_fn_t)(int64_t id);

void oxphp_bridge_set_async_synth_alloc(oxphp_async_synth_alloc_fn_t fn);
void oxphp_bridge_set_async_synth_resolve(oxphp_async_synth_resolve_fn_t fn);
void oxphp_bridge_set_async_synth_reject(oxphp_async_synth_reject_fn_t fn);
void oxphp_bridge_set_async_synth_cancel(oxphp_async_synth_cancel_fn_t fn);

int64_t oxphp_async_synthetic_promise_alloc(void);
int     oxphp_async_synthetic_promise_resolve(int64_t id,
                                               const uint8_t *payload_bytes,
                                               size_t payload_len);
int     oxphp_async_synthetic_promise_reject(int64_t id,
                                              const char *cls_fqn,
                                              const char *message);
int     oxphp_async_synthetic_promise_cancel(int64_t id);

/* ─── Async-task fiber scheduler callbacks ──────────────────
 *
 * The fiber-mode async worker runs each oxphp_async task inside a
 * scheduler fiber so one worker thread can hold many tasks in-flight,
 * suspending each at its await / sleep / channel boundary. The scheduler
 * lives in the extension (it owns the zend_fiber contexts); the Rust
 * driver loop reaches it only through these bridge forwarders.
 *
 * The extension registers the six implementations once at MINIT via
 * oxphp_bridge_set_async_sched_callbacks (mirrors set_fiber_await). Rust
 * calls the oxphp_bridge_async_* wrappers; each forwards through the
 * stored pointer, or returns a not-registered sentinel when the
 * extension is absent (unit tests, bare CLI).
 *
 * Pointer params are opaque (void*) so this stays outside the PHP_H
 * block. op_array / static_vars / args are borrowed (Rust-owned);
 * out_retval points at a zval inside the fiber's storage. bind_this is
 * non-zero when the closure is bound to $this: spawn() then binds a
 * BorrowedProxy it creates on the calling thread, never an object from
 * the dispatching request's memory.
 *
 *   spawn()   create a task fiber for one reconstructed closure + args
 *             and enqueue it. Returns the fiber_id (>= 0) or -1 (at
 *             capacity / reconstruction failed). code_in_request_memory
 *             is what the dispatching side recorded for the task's code;
 *             the fiber keeps it for the tasks it dispatches (see
 *             oxphp_bridge_current_task_code_in_request_memory).
 *   tick()    advance the scheduler one iteration (resume ready fibers,
 *             run each to its next suspend or completion; new fibers are
 *             started by spawn(), not here). Returns 1 if some fiber was
 *             resumed because what it waited for arrived — a settled
 *             promise, an elapsed await deadline, a fired sleep timer, a
 *             ready descriptor or one whose read/write deadline elapsed —
 *             and 0 if the tick moved nothing. A resume that only a
 *             cancellation asked for reports 0: the driver re-issues
 *             cancellations every iteration, so counting them would let a
 *             task that catches the unwind hold the driver at full speed.
 *             -1 if no scheduler is registered. The driver reads this as
 *             "the tick did work" and restarts its idle backoff, so it
 *             must not be read as a fiber count.
 *   poll()    report one completed-but-undrained task fiber. Returns its
 *             fiber_id (>= 0) and fills the out-params with pointers into
 *             the fiber's owned storage (*out_retval is ZVAL_UNDEF if the
 *             task threw; *out_exc_class / *out_exc_message are NULL when
 *             no exception). Returns -1 when nothing is ready to drain.
 *             The fiber stays alive until release().
 *   release() tear down a drained task fiber (dtor closure/retval/exc,
 *             recycle it). The Rust-owned args / op_array / static_vars
 *             are NOT touched — the caller frees those after release
 *             returns.
 *   cancel()  request cancellation of an in-flight fiber. Returns 1 if
 *             the fiber was found and flagged, 0 otherwise.
 *   drain()   discard the output tasks left in the thread's output
 *             buffers, which have no client, and, under output_buffering,
 *             start the default buffer again.
 *             Called only while no fiber is running. Returns the bytes
 *             discarded from the active buffer.
 */
typedef int64_t (*oxphp_async_sched_spawn_fn_t)(
    void *op_array, void *static_vars, int bind_this,
    uint32_t argc, void *args, void *cancel_cell, int code_in_request_memory,
    const void *task_trace);
typedef int (*oxphp_async_sched_tick_fn_t)(void);
typedef int64_t (*oxphp_async_sched_poll_fn_t)(
    void **out_retval, const char **out_exc_class, const char **out_exc_message);
typedef void (*oxphp_async_sched_release_fn_t)(int64_t fiber_id);
typedef int (*oxphp_async_sched_cancel_fn_t)(int64_t fiber_id);
typedef uint64_t (*oxphp_async_sched_drain_fn_t)(void);

void oxphp_bridge_set_async_sched_callbacks(
    oxphp_async_sched_spawn_fn_t spawn,
    oxphp_async_sched_tick_fn_t tick,
    oxphp_async_sched_poll_fn_t poll,
    oxphp_async_sched_release_fn_t release,
    oxphp_async_sched_cancel_fn_t cancel,
    oxphp_async_sched_drain_fn_t drain);

int64_t oxphp_bridge_async_spawn(
    void *op_array, void *static_vars, int bind_this,
    uint32_t argc, void *args, void *cancel_cell, int code_in_request_memory,
    const void *task_trace);
int     oxphp_bridge_async_tick(void);
int64_t oxphp_bridge_async_poll_completed(
    void **out_retval, const char **out_exc_class, const char **out_exc_message);
void    oxphp_bridge_async_release(int64_t fiber_id);
int     oxphp_bridge_async_cancel(int64_t fiber_id);
uint64_t oxphp_bridge_async_drain_output(void);

/* ─── Shared wrapper cross-thread helpers ────────────────────
 *
 * Bridge between a PHP-side Shared\* wrapper object and the Rust-side
 * SharedRegistry. Used by the portable serializer's tag-7 path to
 * transfer Shared\* instances across worker threads in oxphp_async.
 *
 * oxphp_plugin_get_shared_handle: reads the SharedHandle
 *   { *const Entry entry_ptr, u8 type_tag } stored in a Shared\*
 *   wrapper's intern storage. Returns 0 and fills the out-params on
 *   success, -1 for a non-object / non-shareable / uninitialised
 *   wrapper.
 *
 * oxphp_shared_wrapper_new: constructs a fresh Shared\* wrapper bound
 *   to an existing registry entry. On success it MOVES the caller's
 *   strong-ref `entry_ptr` into the new wrapper's handle storage; the
 *   caller must NOT drop it afterwards. On failure (-1) the caller
 *   still owns `entry_ptr` and must release it via
 *   oxphp_shared_handle_drop.
 *
 * CONTRACT — oxphp_shared_handle_drop must be called EXACTLY ONCE per
 * strong reference. Calling it twice on the same pointer, or on a
 * pointer already moved into a wrapper, is undefined behaviour.
 *
 * Both helpers take `zval *`, so their declarations live inside the
 * `#ifdef PHP_H` block; callers are C units that include php.h.
 */
#ifdef PHP_H
int oxphp_plugin_get_shared_handle(zval *obj,
                                   uint8_t *out_type_tag,
                                   const void **out_entry_ptr);
int oxphp_shared_wrapper_new(zval *out,
                             uint8_t type_tag,
                             const void *entry_ptr);

/* ─── Synchronous closure-invoke shims ─────────────────
 * See oxphp_bridge.c for full contract.
 */
#ifndef OXPHP_SHARED_INVOKE_OK
#define OXPHP_SHARED_INVOKE_OK           0
#define OXPHP_SHARED_INVOKE_PHP_THREW    1
#define OXPHP_SHARED_INVOKE_BAD_CALLABLE -1
#define OXPHP_SHARED_INVOKE_BAD_RETURN   -2
#define OXPHP_SHARED_INVOKE_SKIPPED      2
#define OXPHP_SHARED_INVOKE_BAILOUT      -4
#endif

/* If the callable returned a Shared\* object, the C side calls
 * oxphp_shared_handle_clone() on its entry_ptr before destroying the
 * return zval so the Entry survives the wrapper drop. The cloned
 * pointer is written into *out_retained_entry; the caller MUST balance
 * it with oxphp_shared_handle_drop() (or equivalent Rust Arc::from_raw
 * + drop) after decoding the buffer. NULL = scalar / array / null
 * return; nothing to release. */
int oxphp_shared_invoke_0_portbuf(zval *callable,
                                  uint8_t **out_ret_buf,
                                  size_t *out_ret_len,
                                  const void **out_retained_entry);

/* `*out_retained_state` and `*out_retained_ret` each carry an opaque
 * pointer (actually a heap-allocated zval) that pins every embedded
 * Shareable in the serialised state / return value across the C-side
 * `zval_ptr_dtor` that runs before this function returns. Without
 * these, a fresh `Shared\*` assigned into the by-ref state (or
 * returned by the closure) would be GC'd before the Rust caller
 * could decode `*new_state_buf` / `*out_ret_buf`. Each is NULL when
 * there is nothing to pin (the function returned BAD_CALLABLE early,
 * the corresponding serialise step rejected the value, or ret was
 * IS_UNDEF/IS_NULL). The caller MUST balance each non-NULL pointer
 * with `oxphp_shared_free_zval_guarded()` after consuming the wire buffer
 * (or on any early exit). */
int oxphp_shared_invoke_byref_1_portbuf(zval *callable,
                                         const uint8_t *state_buf,
                                         size_t state_len,
                                         uint8_t **new_state_buf,
                                         size_t *new_state_len,
                                         uint8_t **out_ret_buf,
                                         size_t *out_ret_len,
                                         int *did_mutate,
                                         void **out_retained_state,
                                         void **out_retained_ret);

/* Release a retained zval pointer produced by
 * `oxphp_shared_invoke_byref_1_portbuf` (either `*out_retained_state`
 * or `*out_retained_ret`). NULL is a no-op. Guarded: a bailout from a
 * destructor the release runs is held back for the C code the calling
 * Rust returns to (OXPHP_SHARED_INVOKE_BAILOUT), and the release is
 * refused while one is. */
int oxphp_shared_free_zval_guarded(void *p);

/* Shared\Map::forEach — invoke $fn(key, value); 1=stop, 0=continue,
 * <0=bad callable / deserialise failure / PHP throw / bailout
 * (OXPHP_SHARED_INVOKE_BAILOUT). */
int oxphp_shared_invoke_2_ret_stop(zval *callable,
                                   int key_kind,
                                   int64_t key_int,
                                   const char *key_ptr,
                                   size_t key_len,
                                   const char *val_buf,
                                   size_t val_len);
#endif

/* ─── Shared\Pool helpers ───────────────────
 * Real pool factory / body / slot lifecycle helpers.
 *
 * Lifetime contract:
 *   - `oxphp_pool_fcc_new`  → paired with `oxphp_pool_fcc_free_guarded`.
 *   - `oxphp_pool_factory_invoke` out-param is owned by pool;
 *      pair with `oxphp_pool_slot_free` at pool-drop.
 *   - `oxphp_pool_slot_to_user` does not transfer ownership;
 *      the pool retains the slot-zval.
 *
 * All *_free helpers invoke `zval_ptr_dtor` + `efree` and must be
 * called by the request that allocated what they free: every heap
 * is per thread, and a request's is reset when it ends. */

int oxphp_pool_fcc_new(void *callable_zval, void **out_fcc_heap);
int oxphp_pool_fcc_free_guarded(void *fcc_heap);
int oxphp_pool_factory_invoke(void *fcc_heap, void **out_slot_zv_heap);
int oxphp_pool_body_invoke(void *body_callable_zv,
                            void *slot_zv_heap,
                            void *user_out_zv);
void oxphp_pool_slot_to_user(void *slot_zv_heap, void *user_out_zv);
void oxphp_pool_slot_free(void *slot_zv_heap);

/* Refuses a callable resolved through self, static or parent, as PHP resolves it,
 * when this thread lacks code of the calling class. From MINIT: observers cannot
 * be added once threads run. */
void oxphp_scope_callable_check_register(void);

/* $destroy($resource) + slot release. See oxphp_bridge.c for
 * the full contract. `destroy_fcc_heap` may be NULL (skip
 * invocation). Exceptions are captured via
 * oxphp_bridge_capture_fatal and cleared, but for the exit $destroy
 * unwinds with when it runs out of memory, which is left pending. A
 * bailout is held back for the C code the Rust caller returns to, and
 * the slot is then left unfreed. Returns 0, OXPHP_SHARED_INVOKE_SKIPPED
 * (2) when $destroy was given but not called, for no PHP code executing
 * on the thread to call it from or for memory having run out before, or
 * OXPHP_SHARED_INVOKE_BAILOUT (-4) after a bailout or on running out of
 * memory here: no $destroy is called after either until what the request
 * or task was running has ended. */
int oxphp_pool_destroy_invoke_guarded(void *destroy_fcc_heap, void *slot_zv_heap);

/* Park the calling fiber for `duration_us` while Shared\Pool::acquire waits
 * for a slot, so the thread can run whoever holds one. For a caller inside a
 * plugin handler only. Returns 1 when it parked, 0 when there is nothing here
 * to park (outside an oxphp fiber, or where a switch is not possible: the
 * caller waits on the thread instead), -1 when the async task was cancelled
 * while parked, OXPHP_FIBER_UNWIND (-9, see its definition in oxphp_fiber.h)
 * when the fiber is unwinding, and OXPHP_SHARED_INVOKE_BAILOUT when the
 * server ended the request while it was parked — held back for the dispatch
 * stub, as for the helpers above. */
int oxphp_pool_park_guarded(uint64_t duration_us);

/* Register the resource type whose destructor destroys the static tables a pool
 * callback started in a request on a thread that has not declared the code. From
 * MINIT. */
void oxphp_pool_statics_register(int module_number);

/* Open that resource for the request, when PHP's own shutdown of it destroys
 * static tables at all. From RINIT, before the request runs PHP code: a resource
 * opened earlier would close after it. */
void oxphp_pool_statics_activate(void);

/* Shared\Pool\Handle rust_data wrapper helpers. See
 * oxphp_bridge.c §Shared\Pool\Handle rust_data wrapper helpers
 * for the storage layout and semantics. */
int oxphp_shared_pool_handle_alloc(void *out_zv,
                                    uint64_t pool_id,
                                    uint64_t owner_tid,
                                    void *slot_zv_heap);

/* Shared\Map::getMany — construct a Map\KeyCursor into out_zv and stamp
 * state_ptr (Box::into_raw(Box<KeyCursorState>)) into its rust_data slot.
 * Returns 0 on success, -1 if the class is unregistered / init fails. */
int oxphp_shared_map_cursor_alloc(void *out_zv, void *state_ptr);

/* ─── Generic PHP object construction helpers ─────────────────────────────
 *
 * Used by value-typed return classes such as
 * `OxPHP\Shared\Channel\RecvResult` / `SendResult` (and any future class
 * whose handler needs to construct a PHP object from a Rust FFI handler
 * and stamp a few declared properties on it).
 *
 *  oxphp_bridge_make_object:
 *      Look up `cls_fqn` by name and run `object_init_ex` into `out`.
 *      Returns 0 on success, -1 if the class is not registered or
 *      object_init fails. `out` must be a writable 16-byte zval slot.
 *
 *  oxphp_bridge_object_set_property_long / _zval:
 *      Set a declared property by name on the constructed object.
 *      `_zval` copies the value via zend_update_property semantics
 *      (refcount handled by Zend). Both return 0 on success, -1 if
 *      `obj` is not an object zval.
 *
 *  oxphp_bridge_get_enum_case:
 *      Resolve `cls_fqn::case_name` to its singleton enum-case object
 *      and write it into `out` as an `IS_OBJECT` zval. Returns 0 on
 *      success, -1 if the enum class or case is not registered.
 *
 * Pointers are `void *` so Rust FFI declarations don't need to
 * forward-declare `zval`. Callers must pass valid zval-shaped (16-byte)
 * storage. */
int oxphp_bridge_make_object(void *out, const char *cls_fqn, size_t cls_len);
int oxphp_bridge_object_set_property_long(void *obj,
                                          const char *name,
                                          size_t name_len,
                                          long val);
int oxphp_bridge_object_set_property_zval(void *obj,
                                          const char *name,
                                          size_t name_len,
                                          void *src);
int oxphp_bridge_get_enum_case(void *out,
                               const char *cls_fqn,
                               size_t cls_len,
                               const char *case_name,
                               size_t case_len);

/*  oxphp_bridge_wrap_result_ok_inplace:
 *      Treat the current contents of `retval` as a payload value and wrap
 *      it, in place, into a freshly-constructed `cls_fqn` object: the old
 *      payload is moved into the `value_prop` property and `status_val` is
 *      written to the `status_prop` property. No serialize/deserialize
 *      round-trip — the live payload zval is copied straight into the
 *      property via zend_update_property (refcount handled by Zend), so it
 *      is sound for scalars, strings, arrays and objects (including the
 *      Shared\* handle wrappers). Returns 0 on success; on failure `retval`
 *      is left holding the original payload untouched and -1 is returned.
 *      `retval` must be a writable 16-byte zval slot. */
int oxphp_bridge_wrap_result_ok_inplace(void *retval,
                                        const char *cls_fqn,
                                        size_t cls_len,
                                        const char *value_prop,
                                        size_t value_prop_len,
                                        const char *status_prop,
                                        size_t status_prop_len,
                                        long status_val);

#ifdef __cplusplus
}
#endif

#endif /* OXPHP_BRIDGE_H */
