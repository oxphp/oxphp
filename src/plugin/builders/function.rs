use crate::bridge::call::NativeCall;
use crate::bridge::types::ArgType;
use crate::plugin::php::{PhpError, PluginNativeFunction};
use crate::plugin::types::*;
use crate::plugin::PluginError;

use super::definitions::{PhpFunctionDef, PhpParamDef};

// ─── FunctionBuilder ──────────────────────────────────────────────────────────

pub struct FunctionBuilder<'a> {
    def: PhpFunctionDef,
    target: &'a mut Vec<PhpFunctionDef>,
    checked_args: bool,
}

impl<'a> FunctionBuilder<'a> {
    pub(crate) fn new(fqn: &str, plugin_name: &str, target: &'a mut Vec<PhpFunctionDef>) -> Self {
        let mut def = PhpFunctionDef::new(fqn);
        def.plugin_name = plugin_name.to_string();
        Self {
            def,
            target,
            checked_args: false,
        }
    }

    /// Add a required parameter.
    pub fn param(mut self, name: &str, php_type: PhpType) -> Self {
        self.def.params.push(PhpParamDef::required(name, php_type));
        self
    }

    /// Add an optional parameter with a default value.
    pub fn optional_param(mut self, name: &str, php_type: PhpType, default: PhpValue) -> Self {
        self.def
            .params
            .push(PhpParamDef::optional(name, php_type, default));
        self
    }

    /// Add a variadic parameter. Also marks the function as variadic.
    pub fn variadic_param(mut self, name: &str, php_type: PhpType) -> Self {
        self.def.is_variadic = true;
        self.def.params.push(PhpParamDef::variadic(name, php_type));
        self
    }

    /// Set the return type.
    pub fn returns(mut self, php_type: PhpType) -> Self {
        self.def.return_type = Some(php_type);
        self
    }

    /// Refuse a call as PHP's own functions do, before the handler runs: an
    /// `ArgumentCountError` for a count the parameters do not allow, a
    /// `TypeError` for an argument of another type than its parameter's. The
    /// engine leaves both to the function. A release build checks nothing; a
    /// debug build ends the request with an "Arginfo / zpp mismatch" fatal when
    /// a call with a wrong count does not throw (`zend_internal_call_should_throw`,
    /// Zend 8.4), but not for a wrong type: a plugin function's arginfo
    /// declares every parameter as any type.
    ///
    /// `string`, `int` and `array` parameters are checked, nullable when
    /// declared so or when they default to `null`; `mixed` and `callable` ones
    /// are left to the handler. Any other type, or a variadic parameter, makes
    /// [`handler`](Self::handler) fail.
    pub fn checked_args(mut self) -> Self {
        self.checked_args = true;
        self
    }

    /// Attach a handler AND push the function definition to the target collection.
    /// This is a terminal operation — returns `Ok(())` on success.
    pub fn handler(
        mut self,
        f: impl Fn(&mut NativeCall) -> Result<(), PhpError> + Send + Sync + 'static,
    ) -> Result<(), PluginError> {
        let handler: Box<dyn PluginNativeFunction> = if self.checked_args {
            let checks = ArgChecks::of(&self.def).map_err(|reason| {
                PluginError::Config(format!("function '{}': {reason}", self.def.fqn))
            })?;
            Box::new(move |call: &mut NativeCall| {
                if checks.refuse(call)? {
                    return Ok(());
                }
                f(call)
            })
        } else {
            Box::new(f)
        };
        self.def.handler = Some(handler);
        self.target.push(self.def);
        Ok(())
    }

    /// Validate and push the function definition without setting a handler.
    ///
    /// Returns `Err` if no handler has been set (e.g. via a pre-built `Box<dyn PluginNativeFunction>`
    /// stored in `self.def.handler`). In the typical workflow, use `handler()` instead.
    pub fn build(self) -> Result<(), PluginError> {
        if self.def.handler.is_none() {
            return Err(PluginError::Config(format!(
                "function '{}': no handler set — use handler() or set def.handler before build()",
                self.def.fqn
            )));
        }
        self.target.push(self.def);
        Ok(())
    }
}

// ─── Argument checks ──────────────────────────────────────────────────────────

/// The arguments a function built with [`FunctionBuilder::checked_args`] takes.
#[derive(Debug)]
struct ArgChecks {
    min: u32,
    max: u32,
    /// Per parameter, the type checked; `None` leaves it to the handler.
    types: Vec<Option<ArgType>>,
}

impl ArgChecks {
    fn of(def: &PhpFunctionDef) -> Result<Self, String> {
        if def.is_variadic {
            return Err("a variadic parameter is not checked".to_string());
        }
        Ok(Self {
            min: def.required_params() as u32,
            max: def.total_params() as u32,
            types: def
                .params
                .iter()
                .map(checked_type)
                .collect::<Result<_, _>>()?,
        })
    }

    /// Whether `call` was refused, its error thrown. The count is checked
    /// first, then the checked arguments in order. A `callable` one is left to
    /// the handler, which runs only once these pass: a callback that is not
    /// callable is reported after a wrong argument behind it, where PHP's own
    /// functions report the first wrong one.
    fn refuse(&self, call: &mut NativeCall) -> Result<bool, PhpError> {
        let argc = call.argc();
        if argc < self.min || argc > self.max {
            call.throw_arg_count_error(self.min, self.max);
            return Ok(true);
        }
        for (idx, expected) in (0..argc).zip(&self.types) {
            if let Some(expected) = *expected {
                if !expected.accepts(call.arg_type(idx)?) {
                    call.throw_arg_type_error(idx, expected)?;
                    return Ok(true);
                }
            }
        }
        Ok(false)
    }
}

fn checked_type(param: &PhpParamDef) -> Result<Option<ArgType>, String> {
    let (declared, nullable) = match &param.php_type {
        PhpType::Nullable(inner) => (inner.as_ref(), true),
        declared => (declared, matches!(param.default, Some(PhpValue::Null))),
    };
    let pick = |plain, or_null| Ok(Some(if nullable { or_null } else { plain }));
    match declared {
        PhpType::Mixed | PhpType::Callable => Ok(None),
        PhpType::String => pick(ArgType::String, ArgType::StringOrNull),
        PhpType::Int => pick(ArgType::Int, ArgType::IntOrNull),
        PhpType::Array => pick(ArgType::Array, ArgType::ArrayOrNull),
        other => Err(format!(
            "parameter ${} of type {other:?} is not checked",
            param.name
        )),
    }
}

// ─── Tests ────────────────────────────────────────────────────────────────────

#[cfg(test)]
mod tests {
    use super::*;

    fn collect_function(
        f: impl FnOnce(FunctionBuilder<'_>) -> Result<(), PluginError>,
    ) -> PhpFunctionDef {
        let mut functions = Vec::new();
        let builder = FunctionBuilder::new("oxphp_test_hello", "test_plugin", &mut functions);
        f(builder).unwrap();
        assert_eq!(functions.len(), 1);
        functions.pop().unwrap()
    }

    #[test]
    fn test_function_builder_basic() {
        let f = collect_function(|b| {
            b.param("name", PhpType::String)
                .returns(PhpType::String)
                .handler(|_call| Ok(()))
        });
        assert_eq!(f.fqn, "oxphp_test_hello");
        assert_eq!(f.plugin_name, "test_plugin");
        assert_eq!(f.params.len(), 1);
        assert_eq!(f.params[0].name, "name");
        assert!(f.params[0].required);
        assert_eq!(f.return_type, Some(PhpType::String));
        assert!(f.handler.is_some());
        assert!(!f.is_variadic);
        assert_eq!(f.required_params(), 1);
        assert_eq!(f.total_params(), 1);
    }

    #[test]
    fn test_function_builder_optional_and_variadic() {
        let f = collect_function(|b| {
            b.param("required_arg", PhpType::Int)
                .optional_param("optional_arg", PhpType::String, PhpValue::Null)
                .variadic_param("rest", PhpType::Mixed)
                .returns(PhpType::Void)
                .handler(|_call| Ok(()))
        });
        assert_eq!(f.params.len(), 3);
        assert!(f.params[0].required);
        assert!(!f.params[1].required);
        assert!(f.params[2].is_variadic);
        assert!(f.is_variadic);
        assert_eq!(f.required_params(), 1);
        assert_eq!(f.total_params(), 3);
    }

    #[test]
    fn test_function_builder_no_handler_fails() {
        let mut functions = Vec::new();
        let builder = FunctionBuilder::new("oxphp_test_no_handler", "test_plugin", &mut functions);
        let result = builder.param("x", PhpType::Int).build();
        assert!(result.is_err());
        let err = result.unwrap_err().to_string();
        assert!(err.contains("no handler"));
        // Nothing should have been pushed.
        assert!(functions.is_empty());
    }

    #[test]
    fn test_global_namespace_function() {
        // Functions without a namespace prefix are valid.
        let f = collect_function(|b| b.returns(PhpType::String).handler(|_call| Ok(())));
        assert_eq!(f.fqn, "oxphp_test_hello");
        assert!(f.params.is_empty());
        assert_eq!(f.return_type, Some(PhpType::String));
    }

    /// Only against the host bridge: the engine's own would throw with no PHP
    /// call on the stack.
    #[cfg(not(feature = "php"))]
    mod refusing {
        use super::*;

        /// Calls the handler `f` was built with, with `argc` arguments: the host
        /// bridge reads every argument as `null` and throws nothing. Returns
        /// whether the handler given to the builder ran.
        fn reached(f: &PhpFunctionDef, argc: u32) -> bool {
            let mut slots = [0u64; 16];
            // SAFETY: the host bridge reads nothing through these pointers.
            let mut call = unsafe {
                NativeCall::new(
                    slots.as_mut_ptr().cast(),
                    argc,
                    std::ptr::null_mut(),
                    None,
                    None,
                )
            };
            HANDLED.with(|h| h.set(false));
            f.handler.as_ref().unwrap().handle(&mut call).unwrap();
            HANDLED.with(|h| h.get())
        }

        thread_local! {
            static HANDLED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
        }

        fn checked(f: impl FnOnce(FunctionBuilder<'_>) -> FunctionBuilder<'_>) -> PhpFunctionDef {
            collect_function(|b| {
                f(b).checked_args().handler(|_call| {
                    HANDLED.with(|h| h.set(true));
                    Ok(())
                })
            })
        }

        /// A call outside the declared count, or with an argument its parameter
        /// does not take, never reaches the handler; one that fits does.
        #[test]
        fn checked_args_refuse_a_call_before_the_handler() {
            let f = checked(|b| {
                b.param("name", PhpType::String).optional_param(
                    "attributes",
                    PhpType::Array,
                    PhpValue::Null,
                )
            });
            assert!(!reached(&f, 0), "too few");
            assert!(!reached(&f, 3), "too many");
            assert!(!reached(&f, 1), "null for a string");
            let f = checked(|b| {
                b.param("attributes", PhpType::Nullable(Box::new(PhpType::Array)))
                    .param("value", PhpType::Mixed)
                    .optional_param("span_id", PhpType::Int, PhpValue::Null)
            });
            assert!(reached(&f, 2), "null for ?array and mixed");
            assert!(reached(&f, 3), "null for an int defaulting to null");
            assert!(reached(&checked(|b| b), 0), "no parameters, no arguments");
            assert!(!reached(&checked(|b| b), 1), "an argument to none");
        }
    }

    #[test]
    fn checked_args_map_each_parameter_to_the_type_its_error_names() {
        let def = collect_function(|b| {
            b.param("a", PhpType::String)
                .param("b", PhpType::Callable)
                .param("c", PhpType::Int)
                .optional_param("d", PhpType::String, PhpValue::Null)
                .optional_param("e", PhpType::Int, PhpValue::Int(0))
                .optional_param("f", PhpType::Array, PhpValue::Null)
                .handler(|_call| Ok(()))
        });
        let checks = ArgChecks::of(&def).unwrap();
        assert_eq!((checks.min, checks.max), (3, 6));
        assert_eq!(
            checks.types,
            [
                Some(ArgType::String),
                None,
                Some(ArgType::Int),
                Some(ArgType::StringOrNull),
                Some(ArgType::Int),
                Some(ArgType::ArrayOrNull),
            ]
        );
    }

    #[test]
    fn checked_args_refuse_a_type_they_cannot_check() {
        fn bool_param(b: FunctionBuilder<'_>) -> FunctionBuilder<'_> {
            b.param("flag", PhpType::Bool)
        }
        fn variadic(b: FunctionBuilder<'_>) -> FunctionBuilder<'_> {
            b.variadic_param("rest", PhpType::String)
        }
        for build in [bool_param, variadic] {
            let mut functions = Vec::new();
            let builder = FunctionBuilder::new("oxphp_test_hello", "test_plugin", &mut functions);
            let error = build(builder)
                .checked_args()
                .handler(|_call| Ok(()))
                .unwrap_err()
                .to_string();
            assert!(error.contains("oxphp_test_hello"), "{error}");
            assert!(functions.is_empty());
        }
    }
}
