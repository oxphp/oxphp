use std::os::raw::c_void;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Arc;

use dashmap::DashMap;

#[cfg(feature = "php")]
use super::types::AttrArg;
use super::types::{AttrArgs, AttributeTargets, Decorator};

/// Metadata for a PHP-side decorator registered via `oxphp_register_decorator()`.
#[derive(Debug, Clone)]
pub struct PhpDecoratorMeta {
    pub class_name: String,
    pub targets: AttributeTargets,
}

/// A resolved decorator for a specific function — either Rust-native or PHP.
#[derive(Clone)]
pub enum ResolvedDecorator {
    Rust(Arc<dyn Decorator>),
    /// `attr` is the attribute the decorator was resolved from, as
    /// `(is_class_scope, occurrence)`: the C side constructs the decorator
    /// with that attribute's arguments.
    Php {
        class_name: String,
        attr: (i32, u32),
    },
}

/// Central registry for all decorator registrations.
/// Thread-safe via DashMap — accessed from multiple PHP worker threads.
pub struct DecoratorRegistry {
    rust_decorators: DashMap<String, Arc<dyn Decorator>>,
    php_decorators: DashMap<String, PhpDecoratorMeta>,
    /// Id of each decorated function by its `(code, scope)`; see
    /// [`Self::resolve`]. Read on every decorated call.
    fn_ids: DashMap<(usize, usize), usize>,
    /// The scopes `fn_ids` has for a code, for [`Self::forget_code`]: a trait
    /// method has one per class that uses the trait.
    scopes: DashMap<usize, Vec<usize>>,
    next_fn_id: AtomicUsize,
    resolved: DashMap<usize, Vec<ResolvedDecorator>>,
}

impl DecoratorRegistry {
    pub fn new() -> Self {
        Self {
            rust_decorators: DashMap::new(),
            php_decorators: DashMap::new(),
            fn_ids: DashMap::new(),
            scopes: DashMap::new(),
            // 0 means "no decorators" to the C side.
            next_fn_id: AtomicUsize::new(1),
            resolved: DashMap::new(),
        }
    }

    /// Register a Rust-native decorator (called by plugin init).
    pub fn register_rust(&self, decorator: Arc<dyn Decorator>) {
        let name = decorator.attribute_name().to_string();
        self.rust_decorators.insert(name, decorator);
    }

    /// Register a PHP-side decorator (called via bridge from oxphp_register_decorator).
    pub fn register_php(&self, class_name: String, targets: AttributeTargets) {
        self.php_decorators.insert(
            class_name.clone(),
            PhpDecoratorMeta {
                class_name,
                targets,
            },
        );
    }

    /// Check if an attribute name is registered as a decorator (either Rust or PHP).
    pub fn is_registered(&self, attribute_name: &str) -> bool {
        self.rust_decorators.contains_key(attribute_name)
            || self.php_decorators.contains_key(attribute_name)
    }

    /// Resolve the decorators of a function and return its id, or 0 when it
    /// has none. Called by observer init, once per run-time cache.
    ///
    /// The function is identified by its `code` (`op_array.opcodes`) and
    /// `scope` (class entry, 0 for none), not by its address. In PHP 8.4-8.6
    /// every copy of a function that shares its run-time cache, and with it the
    /// observer handlers (such as a closure made with `f(...)` or another
    /// closure object of the same declaration: `zend_create_closure_ex`), has
    /// the same code and scope, while a trait method copied into two classes
    /// (`zend_add_trait_method`) has the same code and two scopes. The id stays
    /// the same for the same pair, so resolving the function again in a later
    /// request replaces its entry instead of adding one.
    ///
    /// `fn_attr_names` / `class_attr_names` are the attribute class names found
    /// on the function/method and on its declaring class respectively; they are
    /// kept separate so each attribute's constructor arguments are read from the
    /// correct scope and occurrence. `attr_ctx` is the opaque C-side attribute
    /// resolver context used to read those arguments (null in host builds).
    pub fn resolve(
        &self,
        code: usize,
        scope: usize,
        fn_attr_names: &[String],
        class_attr_names: &[String],
        attr_ctx: *mut c_void,
    ) -> usize {
        #[cfg(not(feature = "php"))]
        let _ = attr_ctx;
        let mut decorators = Vec::new();

        // `plan[i]` is the `(is_class_scope, occurrence)` for the i-th name in
        // the concatenation `fn_attr_names ++ class_attr_names`. Function-scope
        // attributes resolve first, preserving decorator execution order.
        let plan = scope_occurrence_plan(fn_attr_names, class_attr_names);
        let names = fn_attr_names.iter().chain(class_attr_names.iter());

        for (name, &(is_class_scope, attr_idx)) in names.zip(plan.iter()) {
            if let Some(dec) = self.rust_decorators.get(name) {
                let template = Arc::clone(dec.value());
                // Decode this attribute's constructor args once, from its own
                // scope and occurrence, and let the decorator build a configured
                // instance. `configure` returning None means "no per-attribute
                // config" — share the registered template as-is.
                #[cfg(feature = "php")]
                let args = read_attr_args(attr_ctx, name, is_class_scope, attr_idx);
                #[cfg(not(feature = "php"))]
                let args = {
                    let _ = (is_class_scope, attr_idx);
                    AttrArgs::default()
                };
                let inst = template.configure(&args).unwrap_or(template);
                decorators.push(ResolvedDecorator::Rust(inst));
            } else if self.php_decorators.contains_key(name) {
                decorators.push(ResolvedDecorator::Php {
                    class_name: name.clone(),
                    attr: (is_class_scope, attr_idx),
                });
            }
            // Unknown attributes (built-in PHP, unregistered) — silently skip.
        }

        if decorators.is_empty() {
            return 0;
        }
        let fn_id = *self.fn_ids.entry((code, scope)).or_insert_with(|| {
            self.scopes.entry(code).or_default().push(scope);
            self.next_fn_id.fetch_add(1, Ordering::Relaxed)
        });
        self.resolved.insert(fn_id, decorators);
        fn_id
    }

    /// The id [`Self::resolve`] gave this `(code, scope)`, or 0 if none.
    pub fn fn_id(&self, code: usize, scope: usize) -> usize {
        self.fn_ids.get(&(code, scope)).map_or(0, |id| *id)
    }

    /// Forget every id given to `code`, which the engine has freed, and
    /// return them. New code at the same address then resolves to new ids:
    /// an id is never given out twice.
    pub fn forget_code(&self, code: usize) -> Vec<usize> {
        // Taken out first: `resolve` locks `scopes` while it holds `fn_ids`, so
        // no guard on `scopes` may be held here.
        let Some((_, scopes)) = self.scopes.remove(&code) else {
            return Vec::new();
        };
        scopes
            .into_iter()
            .filter_map(|scope| {
                let (_, id) = self.fn_ids.remove(&(code, scope))?;
                self.resolved.remove(&id);
                Some(id)
            })
            .collect()
    }

    /// Get resolved decorators for a function ID.
    pub fn get_resolved(
        &self,
        fn_id: usize,
    ) -> Option<dashmap::mapref::one::Ref<'_, usize, Vec<ResolvedDecorator>>> {
        self.resolved.get(&fn_id)
    }

    /// Returns the number of registered Rust-native decorators.
    pub fn rust_decorator_count(&self) -> usize {
        self.rust_decorators.len()
    }

    /// Get the number of PHP decorators resolved for a function.
    pub fn php_decorator_count(&self, fn_id: usize) -> usize {
        match self.resolved.get(&fn_id) {
            Some(resolved) => resolved
                .iter()
                .filter(|d| matches!(d, ResolvedDecorator::Php { .. }))
                .count(),
            None => 0,
        }
    }

    /// Get PHP decorator info at a given index (only counting PHP decorators).
    /// Returns (class_name, attr) or None; `attr` as in [`ResolvedDecorator::Php`].
    pub fn php_decorator_at(&self, fn_id: usize, php_index: usize) -> Option<(String, (i32, u32))> {
        match self.resolved.get(&fn_id) {
            Some(resolved) => {
                let mut count = 0;
                for dec in resolved.iter() {
                    if let ResolvedDecorator::Php { class_name, attr } = dec {
                        if count == php_index {
                            return Some((class_name.clone(), *attr));
                        }
                        count += 1;
                    }
                }
                None
            }
            None => None,
        }
    }

    /// Clear resolution cache (called at RSHUTDOWN in traditional mode).
    pub fn clear_cache(&self) {
        self.resolved.clear();
    }
}

impl Default for DecoratorRegistry {
    fn default() -> Self {
        Self::new()
    }
}

/// For each attribute name across function scope then class scope, compute the
/// `(is_class_scope, occurrence)` it should read its arguments from. Occurrences
/// are counted independently per `(name, scope)` so a repeatable attribute
/// (`#[Foo("a")] #[Foo("b")]`) reads its own occurrence, and the same name on
/// both the method and its class never aliases occurrence 0.
///
/// The returned vec is parallel to the concatenation `fn_attr_names` followed
/// by `class_attr_names`. `is_class_scope` is `0` for function/method scope,
/// `1` for class scope — matching the bridge arg-reader convention.
fn scope_occurrence_plan(fn_attr_names: &[String], class_attr_names: &[String]) -> Vec<(i32, u32)> {
    use std::collections::HashMap;

    let mut plan = Vec::with_capacity(fn_attr_names.len() + class_attr_names.len());
    for (is_class_scope, names) in [(0_i32, fn_attr_names), (1_i32, class_attr_names)] {
        let mut occurrences: HashMap<&str, u32> = HashMap::new();
        for name in names {
            let counter = occurrences.entry(name.as_str()).or_insert(0);
            plan.push((is_class_scope, *counter));
            *counter += 1;
        }
    }
    plan
}

/// Decode the constructor arguments of the `attr_idx`-th occurrence of
/// attribute `attr_name` in the given scope (`is_class_scope`: 0 = function,
/// 1 = class) from the C-side resolver context. Returns empty args when the
/// context is null or the attribute carries no arguments at that position.
#[cfg(feature = "php")]
fn read_attr_args(
    attr_ctx: *mut c_void,
    attr_name: &str,
    is_class_scope: i32,
    attr_idx: u32,
) -> AttrArgs {
    use std::ffi::CString;

    if attr_ctx.is_null() {
        return AttrArgs::default();
    }
    let cname = match CString::new(attr_name) {
        Ok(c) => c,
        Err(_) => return AttrArgs::default(),
    };

    let count = unsafe {
        crate::php::bindings::oxphp_bridge_attr_arg_count(
            attr_ctx,
            is_class_scope,
            cname.as_ptr(),
            attr_idx,
        )
    };
    if count < 0 {
        return AttrArgs::default(); // attribute not present at this (scope, occurrence)
    }
    let mut args = Vec::with_capacity(count as usize);
    for arg_idx in 0..count as u32 {
        args.push(read_one_arg(
            attr_ctx,
            is_class_scope,
            cname.as_ptr(),
            attr_idx,
            arg_idx,
        ));
    }
    AttrArgs::from_pairs(args)
}

/// Read a single attribute argument as a `(name, value)` pair via the
/// bridge. `name` is `Some` for `name:`-style arguments, `None` for
/// positional ones — see [`AttrArgs`] for why both are surfaced.
#[cfg(feature = "php")]
fn read_one_arg(
    attr_ctx: *mut c_void,
    is_class_scope: i32,
    attr_name: *const std::os::raw::c_char,
    attr_idx: u32,
    arg_idx: u32,
) -> (Option<Arc<str>>, AttrArg) {
    let mut out_long: i64 = 0;
    let mut out_double: f64 = 0.0;
    let mut out_bool: i32 = 0;
    let mut buf = [0 as std::os::raw::c_char; 256];
    let kind = unsafe {
        crate::php::bindings::oxphp_bridge_read_attr_arg_variant(
            attr_ctx,
            is_class_scope,
            attr_name,
            attr_idx,
            arg_idx,
            &mut out_long,
            &mut out_double,
            &mut out_bool,
            buf.as_mut_ptr(),
            buf.len(),
        )
    };
    let value = match kind {
        1 => AttrArg::Int(out_long),
        2 => AttrArg::Float(out_double),
        3 => {
            let s = unsafe { std::ffi::CStr::from_ptr(buf.as_ptr()) }.to_string_lossy();
            AttrArg::Str(Arc::from(s.as_ref()))
        }
        4 => AttrArg::Bool(out_bool != 0),
        // tag 5 = explicit null; tag 0 = decode error. Both map to Null:
        // a typed accessor then returns None and the decorator falls back
        // to its default. Conflating them is safe here because PHP requires
        // attribute arguments to be constant expressions, so a decode error
        // (zend_get_attribute_value != SUCCESS) is effectively unreachable
        // for valid source — there is no distinct "error" outcome worth
        // surfacing separately.
        _ => AttrArg::Null,
    };
    (
        read_arg_name(attr_ctx, is_class_scope, attr_name, attr_idx, arg_idx),
        value,
    )
}

/// Read the parameter name of one attribute argument. Returns `None`
/// for a positional argument (no `name:`) or an empty/oversized name.
#[cfg(feature = "php")]
fn read_arg_name(
    attr_ctx: *mut c_void,
    is_class_scope: i32,
    attr_name: *const std::os::raw::c_char,
    attr_idx: u32,
    arg_idx: u32,
) -> Option<Arc<str>> {
    let mut buf = [0 as std::os::raw::c_char; 128];
    let len = unsafe {
        crate::php::bindings::oxphp_bridge_read_attr_arg_name(
            attr_ctx,
            is_class_scope,
            attr_name,
            attr_idx,
            arg_idx,
            buf.as_mut_ptr(),
            buf.len(),
        )
    };
    if len == 0 {
        return None;
    }
    let s = unsafe { std::ffi::CStr::from_ptr(buf.as_ptr()) }.to_string_lossy();
    Some(Arc::from(s.as_ref()))
}

#[cfg(test)]
mod tests {
    use super::super::types::{DecoratorAction, DecoratorCallContext, DecoratorCallResult};
    use super::*;
    use std::sync::atomic::{AtomicU32, Ordering};

    struct MockDecorator {
        name: &'static str,
        targets: AttributeTargets,
    }

    impl Decorator for MockDecorator {
        fn attribute_name(&self) -> &str {
            self.name
        }
        fn targets(&self) -> AttributeTargets {
            self.targets
        }
        fn on_begin(&self, _: &DecoratorCallContext, _: &mut u64) -> DecoratorAction {
            DecoratorAction::Continue
        }
        fn on_end(&self, _: &DecoratorCallContext, _: &DecoratorCallResult, _: u64) {}
    }

    /// Decorator whose `configure` returns a distinct instance. `on_begin`
    /// bumps `template_begins` on the registered template and
    /// `configured_begins` on a configured instance, so a test can tell
    /// which instance `resolve` cached.
    struct ConfigurableMock {
        configured: bool,
        template_begins: Arc<AtomicU32>,
        configured_begins: Arc<AtomicU32>,
    }

    impl Decorator for ConfigurableMock {
        fn attribute_name(&self) -> &str {
            "App\\Cfg"
        }
        fn targets(&self) -> AttributeTargets {
            AttributeTargets::ALL
        }
        fn on_begin(&self, _: &DecoratorCallContext, _: &mut u64) -> DecoratorAction {
            if self.configured {
                self.configured_begins.fetch_add(1, Ordering::Relaxed);
            } else {
                self.template_begins.fetch_add(1, Ordering::Relaxed);
            }
            DecoratorAction::Continue
        }
        fn on_end(&self, _: &DecoratorCallContext, _: &DecoratorCallResult, _: u64) {}
        fn configure(&self, _args: &AttrArgs) -> Option<Arc<dyn Decorator>> {
            Some(Arc::new(ConfigurableMock {
                configured: true,
                template_begins: Arc::clone(&self.template_begins),
                configured_begins: Arc::clone(&self.configured_begins),
            }))
        }
    }

    #[test]
    fn test_resolve_caches_configured_instance() {
        let registry = DecoratorRegistry::new();
        let template_begins = Arc::new(AtomicU32::new(0));
        let configured_begins = Arc::new(AtomicU32::new(0));
        registry.register_rust(Arc::new(ConfigurableMock {
            configured: false,
            template_begins: Arc::clone(&template_begins),
            configured_begins: Arc::clone(&configured_begins),
        }));

        let attrs = vec!["App\\Cfg".to_string()];
        let id = registry.resolve(0xc0, 0, &attrs, &[], std::ptr::null_mut());
        assert_ne!(id, 0);

        let resolved = registry.get_resolved(id).unwrap();
        let ctx = DecoratorCallContext {
            target: Arc::from("f"),
            class: None,
            method: None,
            function: Some(Arc::from("f")),
            object_id: 0,
            request_id: String::new(),
            trace_id: String::new(),
            timestamp_ns: 0,
        };
        for d in resolved.iter() {
            if let ResolvedDecorator::Rust(dec) = d {
                dec.on_begin(&ctx, &mut 0);
            }
        }
        // The configured instance ran, not the registered template.
        assert_eq!(configured_begins.load(Ordering::Relaxed), 1);
        assert_eq!(template_begins.load(Ordering::Relaxed), 0);
    }

    #[test]
    fn scope_occurrence_plan_counts_repeatable_per_scope() {
        // A repeatable attribute on the function gets distinct occurrence
        // indices within the function scope.
        let fn_names = vec!["Foo".to_string(), "Foo".to_string()];
        let plan = scope_occurrence_plan(&fn_names, &[]);
        assert_eq!(plan, vec![(0, 0), (0, 1)]);
    }

    #[test]
    fn scope_occurrence_plan_separates_fn_and_class_scope() {
        // The same name on both the method and its class must not alias
        // occurrence 0 — each scope counts independently.
        let fn_names = vec!["Foo".to_string()];
        let class_names = vec!["Foo".to_string()];
        let plan = scope_occurrence_plan(&fn_names, &class_names);
        assert_eq!(plan, vec![(0, 0), (1, 0)]);
    }

    #[test]
    fn scope_occurrence_plan_preserves_order_and_mixed_names() {
        let fn_names = vec!["A".to_string(), "B".to_string(), "A".to_string()];
        let class_names = vec!["A".to_string(), "C".to_string()];
        let plan = scope_occurrence_plan(&fn_names, &class_names);
        // fn scope first: A#0, B#0, A#1; then class scope: A#0, C#0.
        assert_eq!(plan, vec![(0, 0), (0, 0), (0, 1), (1, 0), (1, 0)]);
    }

    #[test]
    fn resolve_same_attr_on_fn_and_class_yields_two_in_order() {
        // An ALL-target decorator placed on both the method and its class
        // resolves to two instances, function scope first.
        let registry = DecoratorRegistry::new();
        registry.register_rust(Arc::new(MockDecorator {
            name: "App\\Dual",
            targets: AttributeTargets::ALL,
        }));

        let fn_names = vec!["App\\Dual".to_string()];
        let class_names = vec!["App\\Dual".to_string()];
        let id = registry.resolve(0xd0, 0, &fn_names, &class_names, std::ptr::null_mut());
        assert_ne!(id, 0);

        let resolved = registry.get_resolved(id).unwrap();
        assert_eq!(resolved.len(), 2);
        assert!(matches!(resolved[0], ResolvedDecorator::Rust(_)));
        assert!(matches!(resolved[1], ResolvedDecorator::Rust(_)));
    }

    #[test]
    fn test_register_rust_decorator() {
        let registry = DecoratorRegistry::new();
        let dec = Arc::new(MockDecorator {
            name: "App\\Timer",
            targets: AttributeTargets::FUNCTION,
        });
        registry.register_rust(dec);
        assert!(registry.is_registered("App\\Timer"));
        assert!(!registry.is_registered("App\\Unknown"));
    }

    #[test]
    fn test_register_php_decorator() {
        let registry = DecoratorRegistry::new();
        registry.register_php("App\\Cache".to_string(), AttributeTargets::METHOD);
        assert!(registry.is_registered("App\\Cache"));
        assert!(!registry.is_registered("App\\Other"));
    }

    #[test]
    fn test_resolve_finds_registered_decorators() {
        let registry = DecoratorRegistry::new();

        let rust_dec = Arc::new(MockDecorator {
            name: "App\\Timer",
            targets: AttributeTargets::FUNCTION,
        });
        registry.register_rust(rust_dec);
        registry.register_php("App\\Cache".to_string(), AttributeTargets::METHOD);

        let attrs = vec![
            "App\\Timer".to_string(),
            "App\\Cache".to_string(),
            "App\\Unknown".to_string(),
        ];
        let id = registry.resolve(42, 0, &attrs, &[], std::ptr::null_mut());
        assert_ne!(id, 0);

        let resolved = registry.get_resolved(id).unwrap();
        assert_eq!(resolved.len(), 2);

        assert!(matches!(resolved[0], ResolvedDecorator::Rust(_)));
        assert!(matches!(
            resolved[1],
            ResolvedDecorator::Php { ref class_name, .. } if class_name == "App\\Cache"
        ));
    }

    #[test]
    fn test_resolve_no_decorators_returns_zero() {
        let registry = DecoratorRegistry::new();
        let attrs = vec!["PHP\\Attribute".to_string(), "App\\Unknown".to_string()];
        assert_eq!(
            registry.resolve(99, 0, &attrs, &[], std::ptr::null_mut()),
            0
        );
        assert_eq!(registry.fn_id(99, 0), 0);
        assert!(registry.get_resolved(0).is_none());
    }

    #[test]
    fn test_resolve_caches_result() {
        let registry = DecoratorRegistry::new();
        let dec = Arc::new(MockDecorator {
            name: "App\\Profiler",
            targets: AttributeTargets::ALL,
        });
        registry.register_rust(dec);

        let attrs = vec!["App\\Profiler".to_string()];
        let id = registry.resolve(7, 0, &attrs, &[], std::ptr::null_mut());

        let cached = registry.get_resolved(id);
        assert!(cached.is_some());
        assert_eq!(cached.unwrap().len(), 1);
    }

    #[test]
    fn test_clear_cache() {
        let registry = DecoratorRegistry::new();
        let dec = Arc::new(MockDecorator {
            name: "App\\Timer",
            targets: AttributeTargets::FUNCTION,
        });
        registry.register_rust(dec);
        registry.register_php("App\\Cache".to_string(), AttributeTargets::METHOD);

        let attrs = vec!["App\\Timer".to_string()];
        let id = registry.resolve(1, 0, &attrs, &[], std::ptr::null_mut());
        assert!(registry.get_resolved(id).is_some());

        registry.clear_cache();

        // Cache entry is gone.
        assert!(registry.get_resolved(id).is_none());
        // Registrations are still present.
        assert!(registry.is_registered("App\\Timer"));
        assert!(registry.is_registered("App\\Cache"));
    }

    /// Freed code takes every scope's id with it, and new code at the same
    /// address resolves to an id never given before.
    #[test]
    fn forgetting_code_retires_its_ids_for_every_scope() {
        let registry = DecoratorRegistry::new();
        registry.register_php("App\\Cache".to_string(), AttributeTargets::ALL);
        let attrs = vec!["App\\Cache".to_string()];
        let in_a = registry.resolve(0x10, 0xA, &attrs, &[], std::ptr::null_mut());
        let in_b = registry.resolve(0x10, 0xB, &attrs, &[], std::ptr::null_mut());
        let other = registry.resolve(0x20, 0xA, &attrs, &[], std::ptr::null_mut());

        let mut retired = registry.forget_code(0x10);
        retired.sort_unstable();
        assert_eq!(retired, vec![in_a, in_b]);
        assert_eq!(registry.fn_id(0x10, 0xA), 0);
        assert!(registry.get_resolved(in_a).is_none());
        assert!(registry.get_resolved(in_b).is_none());
        assert_eq!(registry.fn_id(0x20, 0xA), other, "other code keeps its id");
        assert!(registry.forget_code(0x10).is_empty());

        let again = registry.resolve(0x10, 0xA, &attrs, &[], std::ptr::null_mut());
        assert!(![in_a, in_b, other].contains(&again));
        assert_eq!(registry.fn_id(0x10, 0xA), again);
    }

    #[test]
    fn test_php_decorator_count() {
        let registry = DecoratorRegistry::new();
        let rust_dec = Arc::new(MockDecorator {
            name: "App\\Timer",
            targets: AttributeTargets::FUNCTION,
        });
        registry.register_rust(rust_dec);
        registry.register_php("App\\Cache".to_string(), AttributeTargets::METHOD);
        registry.register_php("App\\Log".to_string(), AttributeTargets::FUNCTION);

        let attrs = vec![
            "App\\Timer".to_string(),
            "App\\Cache".to_string(),
            "App\\Log".to_string(),
        ];
        let id = registry.resolve(10, 0, &attrs, &[], std::ptr::null_mut());

        // Only PHP decorators counted (App\\Cache and App\\Log)
        assert_eq!(registry.php_decorator_count(id), 2);
        // Non-existent fn_id returns 0
        assert_eq!(registry.php_decorator_count(999), 0);
    }

    #[test]
    fn test_php_decorator_at() {
        let registry = DecoratorRegistry::new();
        let rust_dec = Arc::new(MockDecorator {
            name: "App\\Timer",
            targets: AttributeTargets::FUNCTION,
        });
        registry.register_rust(rust_dec);
        registry.register_php("App\\Cache".to_string(), AttributeTargets::METHOD);
        registry.register_php("App\\Log".to_string(), AttributeTargets::FUNCTION);

        let attrs = vec![
            "App\\Timer".to_string(),
            "App\\Cache".to_string(),
            "App\\Log".to_string(),
        ];
        let id = registry.resolve(20, 0, &attrs, &[], std::ptr::null_mut());

        // Index 0 = first PHP decorator (App\\Cache)
        let (name, _attr) = registry.php_decorator_at(id, 0).unwrap();
        assert_eq!(name, "App\\Cache");

        // Index 1 = second PHP decorator (App\\Log)
        let (name, _attr) = registry.php_decorator_at(id, 1).unwrap();
        assert_eq!(name, "App\\Log");

        // Index 2 = out of bounds
        assert!(registry.php_decorator_at(id, 2).is_none());

        // Non-existent fn_id
        assert!(registry.php_decorator_at(999, 0).is_none());
    }

    #[test]
    fn test_php_decorator_count_no_php_decorators() {
        let registry = DecoratorRegistry::new();
        let rust_dec = Arc::new(MockDecorator {
            name: "App\\Timer",
            targets: AttributeTargets::ALL,
        });
        registry.register_rust(rust_dec);

        let attrs = vec!["App\\Timer".to_string()];
        let id = registry.resolve(30, 0, &attrs, &[], std::ptr::null_mut());

        assert_eq!(registry.php_decorator_count(id), 0);
        assert!(registry.php_decorator_at(id, 0).is_none());
    }

    #[test]
    fn php_decorator_at_names_each_attribute_by_scope_and_occurrence() {
        // Mixed classes in both scopes: the attribute of each PHP decorator is
        // the n-th of its own class in its own scope, not its place in the chain.
        let registry = DecoratorRegistry::new();
        registry.register_php("A".to_string(), AttributeTargets::ALL);
        registry.register_php("B".to_string(), AttributeTargets::ALL);

        let fn_names = vec!["A".to_string(), "B".to_string(), "A".to_string()];
        let class_names = vec!["B".to_string(), "A".to_string()];
        let id = registry.resolve(0x40, 0x80, &fn_names, &class_names, std::ptr::null_mut());

        let chain: Vec<_> = (0..5)
            .map(|i| registry.php_decorator_at(id, i).unwrap())
            .collect();
        assert_eq!(
            chain,
            vec![
                ("A".to_string(), (0, 0)),
                ("B".to_string(), (0, 0)),
                ("A".to_string(), (0, 1)),
                ("B".to_string(), (1, 0)),
                ("A".to_string(), (1, 0)),
            ]
        );
    }

    #[test]
    fn resolve_gives_one_id_per_code_and_scope() {
        let registry = DecoratorRegistry::new();
        registry.register_php("A".to_string(), AttributeTargets::ALL);
        let attrs = vec!["A".to_string()];

        let id = registry.resolve(0x100, 0, &attrs, &[], std::ptr::null_mut());
        assert_ne!(id, 0);
        // Another copy of the same function (same code and scope) resolves
        // again on its first call: same id.
        assert_eq!(
            registry.resolve(0x100, 0, &attrs, &[], std::ptr::null_mut()),
            id
        );
        assert_eq!(registry.fn_id(0x100, 0), id);

        // The same code in another class (a trait method) is another function.
        let other = registry.resolve(0x100, 0x200, &[], &attrs, std::ptr::null_mut());
        assert_ne!(other, 0);
        assert_ne!(other, id);
        assert_eq!(registry.fn_id(0x100, 0x200), other);

        assert_eq!(registry.fn_id(0x300, 0), 0);
    }

    #[test]
    fn resolve_again_replaces_the_decorators_of_the_id() {
        // Code freed and reallocated at the same address for another function
        // resolves again: the id stays, its decorators are the new function's.
        let registry = DecoratorRegistry::new();
        registry.register_php("A".to_string(), AttributeTargets::ALL);
        registry.register_php("B".to_string(), AttributeTargets::ALL);

        let id = registry.resolve(0x100, 0, &["A".to_string()], &[], std::ptr::null_mut());
        let again = registry.resolve(0x100, 0, &["B".to_string()], &[], std::ptr::null_mut());
        assert_eq!(again, id);
        assert_eq!(registry.php_decorator_count(id), 1);
        assert_eq!(registry.php_decorator_at(id, 0).unwrap().0, "B");
    }
}
