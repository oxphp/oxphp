//! Rust-side dispatch callbacks installed into the C bridge.
//! These are called from observer begin/end handlers on PHP worker threads.

use std::ffi::CStr;
use std::os::raw::{c_char, c_int};
use std::sync::{Arc, OnceLock};

use super::registry::{DecoratorRegistry, ResolvedDecorator};
use super::types::{AttributeTargets, DecoratorAction, DecoratorCallContext, DecoratorCallResult};

/// Global registry — set once at startup, read from worker threads.
static REGISTRY: OnceLock<Arc<DecoratorRegistry>> = OnceLock::new();

fn get_registry() -> &'static DecoratorRegistry {
    REGISTRY
        .get()
        .expect("decorator registry not initialized")
        .as_ref()
}

/// Install all bridge callbacks and store the registry globally.
///
/// Must be called exactly once; subsequent calls panic.
pub fn install_bridge_callbacks(registry: Arc<DecoratorRegistry>) {
    if REGISTRY.set(registry).is_err() {
        panic!("decorator registry already initialized");
    }
    #[cfg(feature = "php")]
    // SAFETY: each setter stores a function pointer in a plain C global. This
    // runs once (the `REGISTRY.set` check above), at bootstrap before any PHP
    // thread starts, so no thread reads those globals while they are written.
    // Each callback has the signature of its typedef in `oxphp_bridge.h`, which
    // the `ffi` declarations mirror.
    unsafe {
        crate::bridge::ffi::oxphp_bridge_set_decorator_resolve(Some(resolve_callback));
        crate::bridge::ffi::oxphp_bridge_set_decorator_fn_id(Some(fn_id_callback));
        crate::bridge::ffi::oxphp_bridge_set_decorator_begin(Some(begin_callback));
        crate::bridge::ffi::oxphp_bridge_set_decorator_end(Some(end_callback));
        crate::bridge::ffi::oxphp_bridge_set_decorator_forget(Some(forget_callback));
        crate::bridge::ffi::oxphp_bridge_set_php_decorator_count(Some(
            php_decorator_count_callback,
        ));
        crate::bridge::ffi::oxphp_bridge_set_php_decorator_class(Some(
            php_decorator_class_callback,
        ));
        crate::bridge::ffi::oxphp_bridge_set_php_decorator_attr(Some(php_decorator_attr_callback));
        crate::bridge::ffi::oxphp_bridge_set_decorator_register_php(Some(
            register_php_decorator_callback,
        ));
    }
}

/// Collect a C array of `count` C-string pointers into owned `String`s,
/// skipping any that aren't valid UTF-8. Null base pointer (the C side
/// passes NULL when the count is 0) yields an empty vec.
///
/// # Safety
/// `names` must point to `count` valid `*const c_char` entries, each a
/// valid null-terminated C string, or be null when `count` is 0.
unsafe fn collect_names(names: *const *const c_char, count: u32) -> Vec<String> {
    if names.is_null() || count == 0 {
        return Vec::new();
    }
    let mut out = Vec::with_capacity(count as usize);
    for i in 0..count as usize {
        let ptr = *names.add(i);
        if let Ok(s) = CStr::from_ptr(ptr).to_str() {
            out.push(s.to_string());
        }
    }
    out
}

/// Called by observer init — resolve which decorators apply to the function
/// with this `code` and `scope`. Returns its id, 0 when it has none; see
/// [`DecoratorRegistry::resolve`].
///
/// Function/method and class attribute names arrive in separate arrays so the
/// registry can count occurrences independently per scope. `attr_ctx` is the
/// C-side attribute resolver context (an `ox_attr_resolver_ctx_t*`), forwarded
/// to the registry so each matched decorator can read its attribute's
/// constructor arguments.
#[allow(dead_code)]
unsafe extern "C" fn resolve_callback(
    code: usize,
    scope: usize,
    fn_attr_names: *const *const c_char,
    fn_attr_count: u32,
    class_attr_names: *const *const c_char,
    class_attr_count: u32,
    attr_ctx: *mut std::os::raw::c_void,
) -> usize {
    let registry = get_registry();
    let fn_names = collect_names(fn_attr_names, fn_attr_count);
    let class_names = collect_names(class_attr_names, class_attr_count);
    registry.resolve(code, scope, &fn_names, &class_names, attr_ctx)
}

/// Called by observer begin — the id `resolve_callback` gave this `code` and
/// `scope`, 0 if none.
#[allow(dead_code)]
extern "C" fn fn_id_callback(code: usize, scope: usize) -> usize {
    get_registry().fn_id(code, scope)
}

/// Called when the engine frees `code`: forgets its ids and hands each to
/// `retired`, on the calling thread, with no registry lock held.
#[allow(dead_code)]
extern "C" fn forget_callback(code: usize, retired: Option<extern "C" fn(fn_id: usize)>) {
    let ids = get_registry().forget_code(code);
    if let Some(retired) = retired {
        for id in ids {
            retired(id);
        }
    }
}

/// Called by observer begin — dispatch on_begin to Rust decorators in
/// attribute order, until one rejects the call. Writes each one's per-call
/// value into `tokens` and how many began, the rejecting one included, into
/// `*begun`; decorators past `tokens_cap` take no part. Returns 0=Continue,
/// 1=Reject.
///
/// # Safety
/// `target` is a valid C string, `class_name` one or null, `tokens` points to
/// `tokens_cap` writable values and `begun` to one.
#[allow(dead_code)]
#[allow(clippy::too_many_arguments)]
unsafe extern "C" fn begin_callback(
    fn_id: usize,
    target: *const c_char,
    class_name: *const c_char,
    object_id: u64,
    timestamp_ns: u64,
    tokens: *mut u64,
    tokens_cap: u32,
    begun: *mut u32,
) -> c_int {
    *begun = 0;
    let registry = get_registry();
    let resolved = match registry.get_resolved(fn_id) {
        Some(r) => r,
        None => return 0,
    };
    if !resolved
        .iter()
        .any(|d| matches!(d, ResolvedDecorator::Rust(_)))
    {
        return 0;
    }

    let target_str: Arc<str> = Arc::from(CStr::from_ptr(target).to_str().unwrap_or(""));
    let class_str = if class_name.is_null() {
        None
    } else {
        Some(Arc::<str>::from(
            CStr::from_ptr(class_name).to_str().unwrap_or(""),
        ))
    };

    let ctx = DecoratorCallContext {
        target: Arc::clone(&target_str),
        class: class_str.clone(),
        method: if class_str.is_some() {
            Some(Arc::clone(&target_str))
        } else {
            None
        },
        function: if class_str.is_none() {
            Some(Arc::clone(&target_str))
        } else {
            None
        },
        object_id,
        request_id: String::new(),
        trace_id: String::new(),
        timestamp_ns,
    };

    let tokens = std::slice::from_raw_parts_mut(tokens, tokens_cap as usize);
    let rust = resolved.iter().filter_map(|d| match d {
        ResolvedDecorator::Rust(decorator) => Some(decorator),
        ResolvedDecorator::Php { .. } => None,
    });
    for (slot, decorator) in tokens.iter_mut().zip(rust) {
        *slot = 0;
        let action = decorator.on_begin(&ctx, slot);
        *begun += 1;
        if let DecoratorAction::Reject(reason) = action {
            let bytes = reason.as_bytes();
            crate::bridge::ffi::oxphp_bridge_set_decorator_reject_reason(
                bytes.as_ptr() as *const c_char,
                bytes.len(),
            );
            return 1;
        }
    }
    0
}

/// Called by observer end — dispatch on_end, in reverse order, to the first
/// `begun` Rust decorators, each with the value its on_begin wrote.
///
/// # Safety
/// The exception strings are null or valid for their lengths, and `tokens`
/// points to `begun` values.
#[allow(dead_code)]
#[allow(clippy::too_many_arguments)]
unsafe extern "C" fn end_callback(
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
) {
    if begun == 0 {
        return;
    }
    let registry = get_registry();
    let resolved = match registry.get_resolved(fn_id) {
        Some(r) => r,
        None => return,
    };

    use crate::bridge::decode::bytes_lossy;
    let result = DecoratorCallResult {
        success: success != 0,
        elapsed_ns,
        exception_class: bytes_lossy(exception_class, exception_class_len).map(|c| c.into_owned()),
        exception_message: bytes_lossy(exception_message, exception_message_len)
            .map(|c| c.into_owned()),
        exception_stacktrace: bytes_lossy(exception_stacktrace, exception_stacktrace_len)
            .map(|c| c.into_owned()),
    };

    let ctx = DecoratorCallContext {
        target: Arc::from(""),
        class: None,
        method: None,
        function: None,
        object_id: 0,
        request_id: String::new(),
        trace_id: String::new(),
        timestamp_ns: 0,
    };

    let tokens = std::slice::from_raw_parts(tokens, begun as usize);
    let mut index = resolved
        .iter()
        .filter(|d| matches!(d, ResolvedDecorator::Rust(_)))
        .count();
    for dec in resolved.iter().rev() {
        if let ResolvedDecorator::Rust(decorator) = dec {
            index -= 1;
            if let Some(&call) = tokens.get(index) {
                decorator.on_end(&ctx, &result, call);
            }
        }
    }
}

/// Returns the number of PHP decorators for fn_id.
#[allow(dead_code)]
unsafe extern "C" fn php_decorator_count_callback(fn_id: usize) -> u32 {
    get_registry().php_decorator_count(fn_id) as u32
}

/// Returns the class name of the PHP decorator at php_index.
/// Writes to a __thread buffer in the bridge and returns a pointer.
#[allow(dead_code)]
unsafe extern "C" fn php_decorator_class_callback(fn_id: usize, php_index: u32) -> *const c_char {
    match get_registry().php_decorator_at(fn_id, php_index as usize) {
        Some((name, _)) => {
            crate::bridge::ffi::oxphp_bridge_set_decorator_class_buf(
                name.as_ptr() as *const c_char,
                name.len(),
            );
            crate::bridge::ffi::oxphp_bridge_get_decorator_class_buf()
        }
        None => std::ptr::null(),
    }
}

/// Returns the attribute the PHP decorator at php_index was resolved from:
/// scope in the high 32 bits (1 = class), occurrence in the low 32;
/// `u64::MAX` when there is no such decorator.
#[allow(dead_code)]
extern "C" fn php_decorator_attr_callback(fn_id: usize, php_index: u32) -> u64 {
    match get_registry().php_decorator_at(fn_id, php_index as usize) {
        Some((_, (is_class_scope, occurrence))) => {
            (u64::from(is_class_scope != 0) << 32) | u64::from(occurrence)
        }
        None => u64::MAX,
    }
}

/// Register a PHP-side decorator from the bridge (called by oxphp_register_decorator).
///
/// # Safety
/// `class_name` must be a valid non-null null-terminated C string.
pub unsafe extern "C" fn register_php_decorator_callback(class_name: *const c_char, targets: u32) {
    let registry = get_registry();
    if let Ok(name) = CStr::from_ptr(class_name).to_str() {
        registry.register_php(
            name.to_string(),
            AttributeTargets::from_bits_truncate(targets),
        );
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::decorator::registry::DecoratorRegistry;
    use crate::decorator::types::*;
    use std::sync::atomic::{AtomicU32, Ordering};

    struct CountingDecorator {
        begin_count: AtomicU32,
        end_count: AtomicU32,
    }

    impl Decorator for CountingDecorator {
        fn attribute_name(&self) -> &str {
            "Test\\Counter"
        }
        fn targets(&self) -> AttributeTargets {
            AttributeTargets::ALL
        }
        fn on_begin(&self, _ctx: &DecoratorCallContext, _call: &mut u64) -> DecoratorAction {
            self.begin_count.fetch_add(1, Ordering::Relaxed);
            DecoratorAction::Continue
        }
        fn on_end(&self, _ctx: &DecoratorCallContext, _result: &DecoratorCallResult, _call: u64) {
            self.end_count.fetch_add(1, Ordering::Relaxed);
        }
    }

    #[test]
    fn test_registry_dispatch_round_trip() {
        let registry = DecoratorRegistry::new();
        let dec = Arc::new(CountingDecorator {
            begin_count: AtomicU32::new(0),
            end_count: AtomicU32::new(0),
        });
        let dec_ref = Arc::clone(&dec);
        registry.register_rust(dec);

        let attrs = vec!["Test\\Counter".to_string()];
        let fn_id = registry.resolve(0x1, 0, &attrs, &[], std::ptr::null_mut());
        assert_ne!(fn_id, 0);

        let resolved = registry.get_resolved(fn_id).unwrap();
        let ctx = DecoratorCallContext {
            target: Arc::from("test_fn"),
            class: None,
            method: None,
            function: Some(Arc::from("test_fn")),
            object_id: 0,
            request_id: String::new(),
            trace_id: String::new(),
            timestamp_ns: 0,
        };

        // Simulate begin dispatch
        for d in resolved.iter() {
            if let ResolvedDecorator::Rust(ref decorator) = d {
                assert_eq!(decorator.on_begin(&ctx, &mut 0), DecoratorAction::Continue);
            }
        }
        assert_eq!(dec_ref.begin_count.load(Ordering::Relaxed), 1);

        // Simulate end dispatch (reverse order)
        let result = DecoratorCallResult {
            success: true,
            elapsed_ns: 100,
            exception_class: None,
            exception_message: None,
            exception_stacktrace: None,
        };
        for d in resolved.iter().rev() {
            if let ResolvedDecorator::Rust(ref decorator) = d {
                decorator.on_end(&ctx, &result, 0);
            }
        }
        assert_eq!(dec_ref.end_count.load(Ordering::Relaxed), 1);
    }

    /// Writes `token` for its call and logs what it is called with.
    struct TokenProbe {
        name: String,
        token: u64,
        reject: bool,
        log: Arc<std::sync::Mutex<Vec<String>>>,
    }

    impl Decorator for TokenProbe {
        fn attribute_name(&self) -> &str {
            &self.name
        }
        fn targets(&self) -> AttributeTargets {
            AttributeTargets::ALL
        }
        fn on_begin(&self, _ctx: &DecoratorCallContext, call: &mut u64) -> DecoratorAction {
            *call = self.token;
            self.log
                .lock()
                .unwrap()
                .push(format!("begin:{}", self.name));
            if self.reject {
                DecoratorAction::Reject(self.name.clone())
            } else {
                DecoratorAction::Continue
            }
        }
        fn on_end(&self, _ctx: &DecoratorCallContext, _result: &DecoratorCallResult, call: u64) {
            self.log
                .lock()
                .unwrap()
                .push(format!("end:{}:{call}", self.name));
        }
    }

    /// Resolves a function with Rust decorators `a`, `b`, `c` (`b` rejecting
    /// when asked) in the registry the callbacks read, and runs one call
    /// through them with room for `cap` tokens. Returns what begin returned,
    /// how many began, and the log.
    fn call_through_callbacks(
        code: usize,
        b_rejects: bool,
        cap: usize,
    ) -> (c_int, u32, Vec<String>) {
        let registry = REGISTRY.get_or_init(|| Arc::new(DecoratorRegistry::new()));
        let log = Arc::new(std::sync::Mutex::new(Vec::new()));
        let mut names = Vec::new();
        for (i, tag) in ["a", "b", "c"].into_iter().enumerate() {
            let name = format!("Test\\Dispatch{code:x}{tag}");
            registry.register_rust(Arc::new(TokenProbe {
                name: name.clone(),
                token: 10 + i as u64,
                reject: b_rejects && tag == "b",
                log: Arc::clone(&log),
            }));
            names.push(name);
        }
        let fn_id = registry.resolve(code, 0, &names, &[], std::ptr::null_mut());
        assert_ne!(fn_id, 0);

        let target = std::ffi::CString::new("f").unwrap();
        let mut tokens = vec![0u64; cap];
        let mut begun = 0u32;
        // SAFETY: `target` is a C string, `tokens` holds `cap` values and
        // `begun` is one; end reads the `begun` tokens begin wrote.
        let action = unsafe {
            let action = begin_callback(
                fn_id,
                target.as_ptr(),
                std::ptr::null(),
                0,
                0,
                tokens.as_mut_ptr(),
                cap as u32,
                &mut begun,
            );
            end_callback(
                fn_id,
                1,
                0,
                std::ptr::null(),
                0,
                std::ptr::null(),
                0,
                std::ptr::null(),
                0,
                tokens.as_ptr(),
                begun,
            );
            action
        };
        let log = log
            .lock()
            .unwrap()
            .iter()
            .map(|l| l.replace(&format!("Test\\Dispatch{code:x}"), ""))
            .collect();
        (action, begun, log)
    }

    #[test]
    fn rust_decorators_end_in_reverse_order_each_with_its_own_token() {
        let (action, begun, log) = call_through_callbacks(0xd15_0001, false, 8);
        assert_eq!(action, 0);
        assert_eq!(begun, 3);
        assert_eq!(
            log,
            ["begin:a", "begin:b", "begin:c", "end:c:12", "end:b:11", "end:a:10"]
        );
    }

    #[test]
    fn a_rejected_call_ends_only_the_rust_decorators_that_began_it() {
        let (action, begun, log) = call_through_callbacks(0xd15_0002, true, 8);
        assert_eq!(action, 1);
        assert_eq!(begun, 2, "the rejecting decorator began the call too");
        assert_eq!(log, ["begin:a", "begin:b", "end:b:11", "end:a:10"]);
    }

    #[test]
    fn rust_decorators_past_the_token_room_take_no_part() {
        let (action, begun, log) = call_through_callbacks(0xd15_0003, false, 2);
        assert_eq!(action, 0);
        assert_eq!(begun, 2);
        assert_eq!(log, ["begin:a", "begin:b", "end:b:11", "end:a:10"]);
    }
}
