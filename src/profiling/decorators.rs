//! Decorator-based PHP attributes for the profiler.
//!
//! Three attributes that operate on already-created spans (i.e.
//! evaluated AFTER the observer's begin has pushed the span). They
//! plug into the existing `Decorator` infrastructure used by APM —
//! same registration path as `OxPHP\Apm\Trace`.
//!
//! ## Per-attribute parameters
//!
//! Each decorator is a factory: the registered instance carries the
//! global default, and [`Decorator::configure`] builds a per-attribute
//! instance from the attribute's constructor arguments at resolve time.
//! `#[SlowThreshold(ms: 250)]` therefore produces an instance with
//! `ms = 250`; a bare `#[SlowThreshold]` falls back to the registered
//! default. `on_begin`/`on_end` read the configured `self` — no
//! per-call argument lookup on the hot path.

use std::cell::RefCell;
use std::collections::HashMap;
use std::sync::Arc;

use crate::decorator::{
    AttrArgs, AttributeTargets, Decorator, DecoratorAction, DecoratorCallContext,
    DecoratorCallResult,
};
use crate::profiling::{now_ns, with_drained_context, SpanEvent, SpanEventKind};

// ─── #[OxPHP\Profile\Mark] ────────────────────────────────────

/// Auto-attach a `Mark` SpanEvent on entry to the decorated function.
/// The event is named after the attribute's `label` argument
/// (`#[Mark(label: "checkout")]`), falling back to the function's
/// qualified target (e.g. `App\Service::run`) for a bare `#[Mark]`.
pub struct MarkDecorator {
    /// Explicit label from `#[Mark(label: ...)]`. `None` on the
    /// registered instance and for a bare `#[Mark]` — falls back to the
    /// function target.
    pub label: Option<Arc<str>>,
}

impl Decorator for MarkDecorator {
    fn attribute_name(&self) -> &str {
        "OxPHP\\Profile\\Mark"
    }

    fn targets(&self) -> AttributeTargets {
        AttributeTargets::FUNCTION | AttributeTargets::METHOD
    }

    fn on_begin(&self, ctx: &DecoratorCallContext, _call: &mut u64) -> DecoratorAction {
        let label = match &self.label {
            Some(l) => l.to_string(),
            None => ctx.target.to_string(),
        };
        crate::profiling::attach_mark(label, vec![]);
        DecoratorAction::Continue
    }

    fn on_end(&self, _ctx: &DecoratorCallContext, _result: &DecoratorCallResult, _call: u64) {}

    fn configure(&self, args: &AttrArgs) -> Option<Arc<dyn Decorator>> {
        // `#[Mark(label: "x")]` (named) or `#[Mark("x")]` (positional).
        let label = args
            .str_named("label")
            .or_else(|| args.str(0))
            .map(Arc::from);
        Some(Arc::new(Self { label }))
    }
}

// ─── #[OxPHP\Profile\SlowThreshold(ms)] ────────────────────────

pub struct SlowThresholdDecorator {
    /// Threshold in milliseconds. The registered instance holds the
    /// global default; `configure` overrides it per attribute from
    /// `#[SlowThreshold(ms: N)]`.
    pub ms: u64,
}

impl Decorator for SlowThresholdDecorator {
    fn attribute_name(&self) -> &str {
        "OxPHP\\Profile\\SlowThreshold"
    }

    fn targets(&self) -> AttributeTargets {
        AttributeTargets::FUNCTION | AttributeTargets::METHOD
    }

    /// The call's value is the token of the span its event goes to. Looked up
    /// here because `on_end` can be too late: when the function throws, PHP ends
    /// its frame for observers before it frees the frame's temporaries, which is
    /// what ends the decorated call (`zend_dispatch_try_catch_finally_helper`,
    /// php-src 8.4.29, 8.5.14, 8.6.1), so the caller's span is on top by then.
    fn on_begin(&self, _ctx: &DecoratorCallContext, call: &mut u64) -> DecoratorAction {
        *call = with_drained_context(|stack| stack.current_token());
        DecoratorAction::Continue
    }

    /// The call's duration is the one the server measured for it.
    fn on_end(&self, _ctx: &DecoratorCallContext, result: &DecoratorCallResult, call: u64) {
        let elapsed_ms = result.elapsed_ns / 1_000_000;
        if elapsed_ms > self.ms {
            with_drained_context(|stack| {
                stack.add_event(
                    call,
                    SpanEvent {
                        name: "slow".into(),
                        attributes: vec![
                            (Arc::from("threshold_ms"), Arc::from(self.ms.to_string())),
                            (Arc::from("elapsed_ms"), Arc::from(elapsed_ms.to_string())),
                        ],
                        timestamp_ns: now_ns(),
                        kind: SpanEventKind::Slow,
                    },
                );
            });
        }
    }

    fn configure(&self, args: &AttrArgs) -> Option<Arc<dyn Decorator>> {
        // `#[SlowThreshold(ms: N)]` (named) or `#[SlowThreshold(N)]`.
        let ms = args
            .int_named("ms")
            .or_else(|| args.int(0))
            .map(|v| v.max(0) as u64)
            .unwrap_or(self.ms);
        Some(Arc::new(Self { ms }))
    }
}

// ─── #[OxPHP\Profile\MemoryThreshold(kb)] ──────────────────────

/// The calls of `#[MemoryThreshold]` functions running on this thread. `on_end`
/// needs two values and is handed one, the call's key here.
#[derive(Default)]
struct MemoryCalls {
    last_key: u64,
    /// The token of the span the call's event goes to, as for
    /// [`SlowThresholdDecorator`], and the memory in use as it began.
    open: HashMap<u64, (u64, i64)>,
}

thread_local! {
    static MEMORY_CALLS: RefCell<MemoryCalls> = RefCell::default();
}

pub struct MemoryThresholdDecorator {
    /// Threshold in kibibytes. The registered instance holds the global
    /// default; `configure` overrides it per attribute from
    /// `#[MemoryThreshold(kb: N)]`.
    pub kb: u64,
}

impl Decorator for MemoryThresholdDecorator {
    fn attribute_name(&self) -> &str {
        "OxPHP\\Profile\\MemoryThreshold"
    }

    fn targets(&self) -> AttributeTargets {
        AttributeTargets::FUNCTION | AttributeTargets::METHOD
    }

    fn on_begin(&self, _ctx: &DecoratorCallContext, call: &mut u64) -> DecoratorAction {
        let span = with_drained_context(|stack| stack.current_token());
        *call = MEMORY_CALLS.with(|calls| {
            let mut calls = calls.borrow_mut();
            calls.last_key += 1;
            let key = calls.last_key;
            calls.open.insert(key, (span, current_memory_usage_bytes()));
            key
        });
        DecoratorAction::Continue
    }

    fn on_end(&self, _ctx: &DecoratorCallContext, _result: &DecoratorCallResult, call: u64) {
        let Some((span, m0)) = MEMORY_CALLS.with(|calls| calls.borrow_mut().open.remove(&call))
        else {
            return;
        };
        let now = current_memory_usage_bytes();
        let delta = (now - m0).max(0);
        if (delta as u64) > self.kb.saturating_mul(1024) {
            with_drained_context(|stack| {
                stack.add_event(
                    span,
                    SpanEvent {
                        name: "memory_spike".into(),
                        attributes: vec![
                            (Arc::from("threshold_kb"), Arc::from(self.kb.to_string())),
                            (Arc::from("delta_bytes"), Arc::from(delta.to_string())),
                        ],
                        timestamp_ns: now_ns(),
                        kind: SpanEventKind::MemorySpike,
                    },
                );
            });
        }
    }

    fn configure(&self, args: &AttrArgs) -> Option<Arc<dyn Decorator>> {
        // `#[MemoryThreshold(kb: N)]` (named) or `#[MemoryThreshold(N)]`.
        let kb = args
            .int_named("kb")
            .or_else(|| args.int(0))
            .map(|v| v.max(0) as u64)
            .unwrap_or(self.kb);
        Some(Arc::new(Self { kb }))
    }
}

/// Read current PHP allocator usage via the bridge. Returns 0 in
/// host builds (no `feature = "php"`), which makes the delta
/// detection always read 0 — accepted for the test build; real
/// values flow under PHP execution.
fn current_memory_usage_bytes() -> i64 {
    #[cfg(feature = "php")]
    unsafe {
        crate::php::bindings::oxphp_bridge_get_memory_usage_bytes()
    }
    #[cfg(not(feature = "php"))]
    {
        0
    }
}

// ─── #[OxPHP\Test\Mark] — integration-test decorator ──────────
//
// Temporary, feature-gated (`decorator-test`) decorator used only by the
// integration suite to prove per-`(name, scope)` attribute-occurrence
// resolution. Unlike the shipped profiler decorators it is `.repeatable()`
// and `ALL`-target, so `#[Mark("a")] #[Mark("b")]` and class+method
// placements exercise the previously-latent occurrence/scope paths. Each
// invocation records its configured label into a thread-local list that the
// `OxPHP\Test\decorator_labels` PHP function drains — making the resolved
// per-occurrence arguments observable from PHP.

#[cfg(feature = "decorator-test")]
thread_local! {
    static TEST_DECORATOR_LABELS: RefCell<Vec<String>> = const { RefCell::new(Vec::new()) };
}

/// Process-wide, unlike the labels: a request reads what `on_end` was told for
/// calls an earlier request left to its shutdown, which may have run on
/// another thread.
#[cfg(feature = "decorator-test")]
static TEST_DECORATOR_OUTCOMES: std::sync::Mutex<Vec<String>> = std::sync::Mutex::new(Vec::new());

/// Drain the per-thread observation list, joining labels with `,`. Backs the
/// `OxPHP\Test\decorator_labels` PHP function.
#[cfg(feature = "decorator-test")]
pub fn drain_test_decorator_labels() -> String {
    TEST_DECORATOR_LABELS.with(|cell| {
        let mut labels = cell.borrow_mut();
        let joined = labels.join(",");
        labels.clear();
        joined
    })
}

/// Drain the `label:ok` / `label:fail` outcomes `on_end` recorded, joined
/// with `,`. Backs the `OxPHP\Test\decorator_outcomes` PHP function.
#[cfg(feature = "decorator-test")]
pub fn drain_test_decorator_outcomes() -> String {
    let mut outcomes = TEST_DECORATOR_OUTCOMES
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    let joined = outcomes.join(",");
    outcomes.clear();
    joined
}

#[cfg(feature = "decorator-test")]
pub struct TestMarkDecorator {
    /// Label from `#[OxPHP\Test\Mark("x")]` / `#[...Mark(label: "x")]`;
    /// `None` on the registered template and for a bare attribute (falls
    /// back to the function target).
    pub label: Option<Arc<str>>,
}

#[cfg(feature = "decorator-test")]
impl TestMarkDecorator {
    fn label_for(&self, ctx: &DecoratorCallContext) -> String {
        match &self.label {
            Some(l) => l.to_string(),
            None => ctx.target.to_string(),
        }
    }
}

#[cfg(feature = "decorator-test")]
impl Decorator for TestMarkDecorator {
    fn attribute_name(&self) -> &str {
        "OxPHP\\Test\\Mark"
    }

    fn targets(&self) -> AttributeTargets {
        AttributeTargets::ALL
    }

    /// A label starting with `reject` refuses the call, to exercise a Rust
    /// decorator's veto.
    fn on_begin(&self, ctx: &DecoratorCallContext, _call: &mut u64) -> DecoratorAction {
        let label = self.label_for(ctx);
        let reject = label.starts_with("reject");
        TEST_DECORATOR_LABELS.with(|cell| cell.borrow_mut().push(label.clone()));
        if reject {
            return DecoratorAction::Reject(label);
        }
        DecoratorAction::Continue
    }

    fn on_end(&self, ctx: &DecoratorCallContext, result: &DecoratorCallResult, _call: u64) {
        let outcome = if result.success { "ok" } else { "fail" };
        let entry = format!("{}:{outcome}", self.label_for(ctx));
        TEST_DECORATOR_OUTCOMES
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .push(entry);
    }

    fn configure(&self, args: &AttrArgs) -> Option<Arc<dyn Decorator>> {
        let label = args
            .str_named("label")
            .or_else(|| args.str(0))
            .map(Arc::from);
        Some(Arc::new(Self { label }))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::decorator::AttrArg;
    use crate::profiling::PROFILING_CONTEXT;

    fn dummy_ctx(target: &str) -> DecoratorCallContext {
        DecoratorCallContext {
            target: Arc::from(target),
            class: None,
            method: None,
            function: Some(Arc::from(target)),
            object_id: 0,
            request_id: "req".into(),
            trace_id: "trace".into(),
            timestamp_ns: 0,
        }
    }

    fn dummy_result() -> DecoratorCallResult {
        result_after_ms(0)
    }

    fn result_after_ms(ms: u64) -> DecoratorCallResult {
        DecoratorCallResult {
            success: true,
            elapsed_ns: ms * 1_000_000,
            exception_class: None,
            exception_message: None,
            exception_stacktrace: None,
        }
    }

    #[test]
    fn mark_decorator_attaches_event_named_after_target() {
        PROFILING_CONTEXT.with(|cell| {
            let mut ctx = cell.borrow_mut();
            ctx.reset(
                crate::profiling::ProfilingMode::ProfileAll,
                "t".into(),
                "r".into(),
                true,
            );
            let id = ctx.push("App\\Svc::run".into(), vec![]);
            drop(ctx);

            MarkDecorator { label: None }.on_begin(&dummy_ctx("App\\Svc::run"), &mut 0);

            let mut ctx = cell.borrow_mut();
            let span = ctx.get_mut(id).expect("open");
            assert_eq!(span.events.len(), 1);
            assert_eq!(span.events[0].name, "App\\Svc::run");
            assert_eq!(span.events[0].kind, SpanEventKind::Mark);
        });
    }

    #[test]
    fn slow_decorator_emits_event_when_over_threshold() {
        PROFILING_CONTEXT.with(|cell| {
            let mut ctx = cell.borrow_mut();
            ctx.reset(
                crate::profiling::ProfilingMode::ProfileAll,
                "t".into(),
                "r".into(),
                true,
            );
            let id = ctx.push("slow_op".into(), vec![]);
            drop(ctx);

            let dec = SlowThresholdDecorator { ms: 0 };
            let mut call = 0;
            dec.on_begin(&dummy_ctx("slow_op"), &mut call);
            dec.on_end(&dummy_ctx("slow_op"), &result_after_ms(2), call);

            let mut ctx = cell.borrow_mut();
            let span = ctx.get_mut(id).expect("open");
            assert_eq!(span.events.len(), 1);
            assert_eq!(span.events[0].name, "slow");
            assert_eq!(span.events[0].kind, SpanEventKind::Slow);
            assert!(span.events[0]
                .attributes
                .iter()
                .any(|(k, _)| k.as_ref() == "elapsed_ms"));
        });
    }

    #[test]
    fn slow_decorator_silent_under_threshold() {
        PROFILING_CONTEXT.with(|cell| {
            let mut ctx = cell.borrow_mut();
            ctx.reset(
                crate::profiling::ProfilingMode::ProfileAll,
                "t".into(),
                "r".into(),
                true,
            );
            let id = ctx.push("fast_op".into(), vec![]);
            drop(ctx);

            // Threshold huge — never triggers.
            let dec = SlowThresholdDecorator { ms: 1_000_000 };
            let mut call = 0;
            dec.on_begin(&dummy_ctx("fast_op"), &mut call);
            dec.on_end(&dummy_ctx("fast_op"), &dummy_result(), call);

            let mut ctx = cell.borrow_mut();
            let span = ctx.get_mut(id).expect("open");
            assert_eq!(span.events.len(), 0);
        });
    }

    // Host build only: under `feature = "php"` the getter calls
    // zend_memory_usage, which reads AG(mm_heap) through the calling thread's
    // TSRM slot — one a test thread never gets, so the call faults.
    #[cfg(not(feature = "php"))]
    #[test]
    fn memory_decorator_silent_when_no_php_runtime() {
        // Without `feature = "php"`, current_memory_usage_bytes() is
        // pinned to 0 → delta == 0 → no event. Confirms the host-build
        // path doesn't false-positive.
        PROFILING_CONTEXT.with(|cell| {
            let mut ctx = cell.borrow_mut();
            ctx.reset(
                crate::profiling::ProfilingMode::ProfileAll,
                "t".into(),
                "r".into(),
                true,
            );
            let id = ctx.push("alloc_heavy".into(), vec![]);
            drop(ctx);

            let dec = MemoryThresholdDecorator { kb: 1 };
            let mut call = 0;
            dec.on_begin(&dummy_ctx("alloc_heavy"), &mut call);
            dec.on_end(&dummy_ctx("alloc_heavy"), &dummy_result(), call);

            let mut ctx = cell.borrow_mut();
            let span = ctx.get_mut(id).expect("open");
            // delta is 0 < threshold → no event.
            assert_eq!(span.events.len(), 0);
        });
    }

    /// The duration reported is the call's own, as the server measured it.
    #[test]
    fn slow_decorator_reports_the_duration_of_its_call() {
        PROFILING_CONTEXT.with(|cell| {
            let mut ctx = cell.borrow_mut();
            ctx.reset(
                crate::profiling::ProfilingMode::ProfileAll,
                "t".into(),
                "r".into(),
                true,
            );
            let id = ctx.push("op".into(), vec![]);
            drop(ctx);

            let dec = SlowThresholdDecorator { ms: 3 };
            let mut call = 0;
            dec.on_begin(&dummy_ctx("op"), &mut call);
            dec.on_end(&dummy_ctx("op"), &result_after_ms(2), call);
            dec.on_end(&dummy_ctx("op"), &result_after_ms(7), call);

            let mut ctx = cell.borrow_mut();
            let span = ctx.get_mut(id).expect("open");
            assert_eq!(span.events.len(), 1);
            let elapsed = span.events[0]
                .attributes
                .iter()
                .find(|(k, _)| k.as_ref() == "elapsed_ms")
                .map(|(_, v)| v.as_ref());
            assert_eq!(elapsed, Some("7"));
        });
    }

    // ── configure(): per-attribute parameterisation ──

    /// A configured SlowThreshold uses the per-attribute `ms`, not the
    /// registered default. This is the regression guard for the bug
    /// where `#[SlowThreshold(ms: N)]` silently ignored `N`.
    #[test]
    fn slow_configure_uses_per_attribute_ms() {
        let template = SlowThresholdDecorator { ms: 100 };
        // Threshold far above any scheduling jitter so the negative
        // assertion below can't flake under CI preemption.
        let configured = template
            .configure(&AttrArgs::positional(vec![AttrArg::Int(3_600_000)]))
            .expect("configure yields an instance");

        PROFILING_CONTEXT.with(|cell| {
            cell.borrow_mut().reset(
                crate::profiling::ProfilingMode::ProfileAll,
                "t".into(),
                "r".into(),
                true,
            );
            let id = cell.borrow_mut().push("op".into(), vec![]);

            let mut call = 0;
            configured.on_begin(&dummy_ctx("op"), &mut call);
            configured.on_end(&dummy_ctx("op"), &result_after_ms(2), call);

            let mut ctx = cell.borrow_mut();
            let span = ctx.get_mut(id).expect("open");
            // A 2ms call is under the configured threshold → no slow
            // event. (The configured value gates, not the template's 100.)
            assert!(
                span.events.is_empty(),
                "2ms must be under the configured threshold"
            );
        });

        // And the emitted threshold_ms reflects the per-attribute value.
        PROFILING_CONTEXT.with(|cell| {
            cell.borrow_mut().reset(
                crate::profiling::ProfilingMode::ProfileAll,
                "t".into(),
                "r".into(),
                true,
            );
            let id = cell.borrow_mut().push("op".into(), vec![]);
            let fast = template
                .configure(&AttrArgs::positional(vec![AttrArg::Int(0)]))
                .expect("configure yields an instance");
            let mut call = 0;
            fast.on_begin(&dummy_ctx("op"), &mut call);
            fast.on_end(&dummy_ctx("op"), &result_after_ms(2), call);

            let mut ctx = cell.borrow_mut();
            let span = ctx.get_mut(id).expect("open");
            assert_eq!(span.events.len(), 1);
            let threshold = span.events[0]
                .attributes
                .iter()
                .find(|(k, _)| k.as_ref() == "threshold_ms")
                .map(|(_, v)| v.as_ref());
            assert_eq!(threshold, Some("0"), "threshold_ms reflects configured ms");
        });
    }

    /// A bare `#[SlowThreshold]` (no args) falls back to the registered
    /// default.
    #[test]
    fn slow_configure_falls_back_to_default_without_args() {
        let template = SlowThresholdDecorator { ms: 1_000_000 };
        let configured = template
            .configure(&AttrArgs::default())
            .expect("configure yields an instance");

        PROFILING_CONTEXT.with(|cell| {
            cell.borrow_mut().reset(
                crate::profiling::ProfilingMode::ProfileAll,
                "t".into(),
                "r".into(),
                true,
            );
            let id = cell.borrow_mut().push("op".into(), vec![]);
            let mut call = 0;
            configured.on_begin(&dummy_ctx("op"), &mut call);
            configured.on_end(&dummy_ctx("op"), &result_after_ms(2), call);

            let mut ctx = cell.borrow_mut();
            let span = ctx.get_mut(id).expect("open");
            // 2ms well under the 1_000_000ms default → silent.
            assert!(span.events.is_empty());
        });
    }

    /// MemoryThreshold's per-attribute `kb` only changes observable
    /// behaviour under a real PHP allocator (host build reads 0 bytes),
    /// so the spike path is covered in the Docker profile. Here we just
    /// confirm `configure` always yields an instance, with and without
    /// an argument.
    #[test]
    fn memory_configure_yields_instance() {
        let template = MemoryThresholdDecorator { kb: 64 };
        assert!(template
            .configure(&AttrArgs::positional(vec![AttrArg::Int(2048)]))
            .is_some());
        assert!(template.configure(&AttrArgs::default()).is_some());
    }

    #[test]
    fn mark_configure_uses_label_then_falls_back_to_target() {
        // With a label argument the Mark event is named after the label.
        let labelled = MarkDecorator { label: None }
            .configure(&AttrArgs::positional(vec![AttrArg::Str(Arc::from(
                "checkout",
            ))]))
            .expect("configure yields an instance");
        PROFILING_CONTEXT.with(|cell| {
            cell.borrow_mut().reset(
                crate::profiling::ProfilingMode::ProfileAll,
                "t".into(),
                "r".into(),
                true,
            );
            let id = cell.borrow_mut().push("App\\Order::pay".into(), vec![]);
            labelled.on_begin(&dummy_ctx("App\\Order::pay"), &mut 0);
            let mut ctx = cell.borrow_mut();
            let span = ctx.get_mut(id).expect("open");
            assert_eq!(span.events.len(), 1);
            assert_eq!(span.events[0].name, "checkout");
        });

        // A bare #[Mark] (no label arg) falls back to the function target.
        let bare = MarkDecorator { label: None }
            .configure(&AttrArgs::default())
            .expect("configure yields an instance");
        PROFILING_CONTEXT.with(|cell| {
            cell.borrow_mut().reset(
                crate::profiling::ProfilingMode::ProfileAll,
                "t".into(),
                "r".into(),
                true,
            );
            let id = cell.borrow_mut().push("App\\Order::pay".into(), vec![]);
            bare.on_begin(&dummy_ctx("App\\Order::pay"), &mut 0);
            let mut ctx = cell.borrow_mut();
            let span = ctx.get_mut(id).expect("open");
            assert_eq!(span.events.len(), 1);
            assert_eq!(span.events[0].name, "App\\Order::pay");
        });
    }

    /// The built-ins read their argument by parameter name, so a
    /// `name:`-style attribute (`#[Mark(label: "x")]`,
    /// `#[SlowThreshold(ms: N)]`) configures correctly even though the
    /// name is the only thing distinguishing it.
    #[test]
    fn builtins_read_named_arguments() {
        let labelled = MarkDecorator { label: None }
            .configure(&AttrArgs::from_pairs(vec![(
                Some(Arc::from("label")),
                AttrArg::Str(Arc::from("checkout")),
            )]))
            .expect("configure yields an instance");
        PROFILING_CONTEXT.with(|cell| {
            cell.borrow_mut().reset(
                crate::profiling::ProfilingMode::ProfileAll,
                "t".into(),
                "r".into(),
                true,
            );
            let id = cell.borrow_mut().push("App\\Order::pay".into(), vec![]);
            labelled.on_begin(&dummy_ctx("App\\Order::pay"), &mut 0);
            let mut ctx = cell.borrow_mut();
            let span = ctx.get_mut(id).expect("open");
            assert_eq!(span.events[0].name, "checkout");
        });

        let fast = SlowThresholdDecorator { ms: 1_000_000 }
            .configure(&AttrArgs::from_pairs(vec![(
                Some(Arc::from("ms")),
                AttrArg::Int(0),
            )]))
            .expect("configure yields an instance");
        PROFILING_CONTEXT.with(|cell| {
            cell.borrow_mut().reset(
                crate::profiling::ProfilingMode::ProfileAll,
                "t".into(),
                "r".into(),
                true,
            );
            let id = cell.borrow_mut().push("op".into(), vec![]);
            let mut call = 0;
            fast.on_begin(&dummy_ctx("op"), &mut call);
            fast.on_end(&dummy_ctx("op"), &result_after_ms(2), call);
            let mut ctx = cell.borrow_mut();
            let span = ctx.get_mut(id).expect("open");
            // Named ms:0 gates, not the 1_000_000 default → slow event.
            assert_eq!(span.events.len(), 1);
        });
    }
}
