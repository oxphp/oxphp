//! PHP SDK functions for the profiler (`OxPHP\Profile\*`).
//!
//! Registered unconditionally — when the profiler is
//! disabled or no profile is active for the current request,
//! the functions degrade to safe no-ops: `is_active() === false`,
//! and `mark()` / `metric()` record nothing, as
//! `ProfilingContext::attach_mark_on_current` checks the mode.

use crate::bridge::call::NativeCall;
use crate::bridge::types::ValType;
use crate::plugin::types::{PhpType, PhpValue};
use crate::plugin::PluginContext;
use crate::profiling::flush::PROFILING_MODE_PROFILE_ALL_RAW;
use crate::profiling::{
    get_profiling_mode, is_profiling_paused, set_profiling_mode, set_profiling_paused,
    ProfilingMode, PROFILING_CONTEXT,
};

/// Register the PHP SDK function symbols. `enabled` is the
/// profiler's `PROFILER_ENABLED` switch; only `start()` reads it (see
/// its handler). None of the functions checks a token.
pub fn register_functions(
    ctx: &mut PluginContext,
    enabled: bool,
) -> Result<(), crate::plugin::PluginError> {
    // OxPHP\Profile\is_active(): bool — true iff bridge mode is
    // PROFILE_ALL and not paused. Two TLS reads, no FFI hop into
    // PROFILING_CONTEXT (cheaper).
    ctx.function("OxPHP\\Profile\\is_active")
        .returns(PhpType::Bool)
        .handler(|call: &mut NativeCall| {
            let active =
                get_profiling_mode() == PROFILING_MODE_PROFILE_ALL_RAW && !is_profiling_paused();
            call.ret_bool(active);
            Ok(())
        })?;

    // OxPHP\Profile\start(): void — enable capture for the rest of
    // the request. Sets bridge mode to PROFILE_ALL, clears paused,
    // and promotes PROFILING_CONTEXT.mode if it was lower (preserving
    // trace_id / root_span_id). Caveat: a mid-request promotion via
    // reset() clears any spans already collected, since a request's mode
    // is meant to be set at most once — by the trigger at RINIT or here
    // from PHP.
    //
    // A no-op while the profiler is disabled: the profiler's C
    // observer is registered only under PROFILER_ENABLED, so the
    // profiler would capture nothing, and raising the mode anyway
    // would make is_active() report a profile that does not exist.
    //
    // A no-op inside an async task too: the pool thread runs tasks with
    // no request around them, so nothing would ever finalize a profile
    // started there or put the mode back, and every later task on that
    // thread would run profiled.
    ctx.function("OxPHP\\Profile\\start")
        .returns(PhpType::Void)
        .handler(move |_call: &mut NativeCall| {
            if !enabled {
                return Ok(());
            }
            #[cfg(feature = "php")]
            if crate::php::sapi::is_async_worker() {
                return Ok(());
            }
            set_profiling_mode(ProfilingMode::ProfileAll);
            set_profiling_paused(false);
            PROFILING_CONTEXT.with(|cell| {
                let mut ctx = cell.borrow_mut();
                if ctx.mode != ProfilingMode::ProfileAll {
                    let trace_id = ctx.trace_id().into();
                    let root = ctx.root_span_id().into();
                    let sampled = ctx.sampled();
                    ctx.reset(ProfilingMode::ProfileAll, trace_id, root, sampled);
                }
            });
            Ok(())
        })?;

    // OxPHP\Profile\stop(): void — disable further capture. Calls
    // already recorded still close when they return; the observer
    // counts the calls begun meanwhile against the innermost recorded
    // one, so their returns close nothing.
    ctx.function("OxPHP\\Profile\\stop")
        .returns(PhpType::Void)
        .handler(|_call: &mut NativeCall| {
            set_profiling_paused(true);
            Ok(())
        })?;

    // OxPHP\Profile\mark(string $label, ?array $attrs = null): void —
    // attach a Mark event to the call running now. No-op when this
    // request is not being profiled.
    ctx.function("OxPHP\\Profile\\mark")
        .param("label", PhpType::String)
        .optional_param("attrs", PhpType::Array, PhpValue::Null)
        .returns(PhpType::Void)
        .handler(|call: &mut NativeCall| {
            let label = call.arg_str(0).unwrap_or("").to_string();
            let attrs = read_string_attrs(call, 1);
            crate::profiling::attach_mark(label, attrs);
            Ok(())
        })?;

    // OxPHP\Profile\metric(string $name, float $value): void —
    // append "metric.<name>" = "<value>" to the attributes of the call
    // running now. No-op when this request is not being profiled.
    ctx.function("OxPHP\\Profile\\metric")
        .param("name", PhpType::String)
        .param("value", PhpType::Float)
        .returns(PhpType::Void)
        .handler(|call: &mut NativeCall| {
            let name = call.arg_str(0).unwrap_or("").to_string();
            let value = call.arg_double(1).unwrap_or(0.0);
            crate::profiling::attach_metric(&name, value);
            Ok(())
        })?;

    Ok(())
}

/// Read an optional PHP array argument as `Vec<(String, String)>`.
/// Keys and scalar values become strings the way `ox_apm::php_sdk`
/// writes a mixed attribute value (`true`, `false`, `null`, numbers in
/// Rust's notation); an array or object value becomes `""`. Missing /
/// null argument yields the empty vec.
fn read_string_attrs(
    call: &mut NativeCall,
    idx: u32,
) -> Vec<(std::sync::Arc<str>, std::sync::Arc<str>)> {
    let mut attrs: Vec<(std::sync::Arc<str>, std::sync::Arc<str>)> = Vec::new();
    if call.argc() <= idx {
        return attrs;
    }
    if !matches!(call.arg_is_null(idx), Ok(false)) {
        return attrs;
    }
    let _ = call.arg_array_foreach(idx, |k, v| {
        let key: std::sync::Arc<str> = match k {
            crate::bridge::call::ArrayKey::Str(s) => std::sync::Arc::from(s),
            crate::bridge::call::ArrayKey::Int(i) => std::sync::Arc::from(i.to_string()),
        };
        let val: std::sync::Arc<str> = match v.val_type() {
            ValType::String => std::sync::Arc::from(v.as_str().unwrap_or("")),
            ValType::Long => std::sync::Arc::from(v.as_long().to_string()),
            ValType::Double => std::sync::Arc::from(v.as_double().to_string()),
            ValType::True => std::sync::Arc::from("true"),
            ValType::False => std::sync::Arc::from("false"),
            ValType::Null => std::sync::Arc::from("null"),
            _ => std::sync::Arc::from(""),
        };
        attrs.push((key, val));
    });
    attrs
}
