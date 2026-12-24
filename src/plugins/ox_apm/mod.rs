pub mod connection_meta;
pub mod hooks;
pub mod php_sdk;
pub mod sql;

use std::cell::RefCell;
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::Arc;
use std::sync::OnceLock;
use std::time::UNIX_EPOCH;

use opentelemetry::trace::{SpanId, SpanKind, Status, TraceId};
use opentelemetry::{InstrumentationScope, KeyValue};

use crate::decorator::types::{
    AttrArgs, AttributeTargets, DecoratorAction, DecoratorCallContext, DecoratorCallResult,
};
use crate::events::Priority;
use crate::plugin::handler::{
    PluginCompleteHandler, PluginCompleteView, PluginRequestActions, PluginRequestHandler,
    PluginRequestView,
};
use crate::plugin::{
    Plugin, PluginContext, PluginDeps, PluginError, PluginHealth, PluginPhpThreadHandler,
    RequestScope,
};

use crate::profiling::{now_ns, CompletedSpanTree, SpanEvent, SpanEventKind, PROFILING_CONTEXT};
use crate::trace_context::{flags_sampled, metadata as keys};

// The per-attribute truncation helper is owned by the OTel plugin (which this
// plugin depends on) so both the root-span and child-span exception-event paths
// share one implementation and cannot drift apart.
use crate::plugins::ox_otel::spans::{EndedSpan, SpanParent, SpanPipeline};
use crate::plugins::ox_otel::{strip_nul, truncate_attr};

thread_local! {
    /// The hook frames of each request fiber parked on this thread, by fiber id.
    static PARKED: RefCell<std::collections::HashMap<u64, Vec<hooks::HookFrame>>> =
        RefCell::new(std::collections::HashMap::new());
}

/// What APM keeps per PHP request on a thread, kept with the request.
///
/// The open hook frames are a LIFO of ids minted in the request's profiling
/// context, which the server parks with a suspended request fiber, so they are
/// parked with it: left on the thread they would interleave two requests'
/// entries in one stack, and either request would close a span of its own that
/// happens to wear an id the other pushed.
struct ApmThreadHooks;

impl PluginPhpThreadHandler for ApmThreadHooks {
    fn request_frame_opening(&self, _scope: RequestScope) {
        // Before the startup, which can already construct a connection: a
        // session that `session.auto_start` decodes wakes its objects up.
        connection_meta::clear();
        hooks::forget_connection_objects();
    }

    fn request_frame_closed(&self) {
        // The connection objects are freed by now; the set holding them is not.
        hooks::forget_connection_objects();
    }

    fn thread_stopping(&self) {
        // A thread whose request startup failed closes no frame.
        hooks::forget_connection_objects();
    }

    fn fiber_parked(&self, fiber_id: u64) {
        let parked = hooks::take_hook_frames();
        PARKED.with(|p| p.borrow_mut().insert(fiber_id, parked));
    }

    fn fiber_resumed(&self, fiber_id: u64) {
        // Only what was parked is put back: a resume with nothing parked
        // leaves the thread's stack alone, as the core does with its own.
        if let Some(parked) = PARKED.with(|p| p.borrow_mut().remove(&fiber_id)) {
            hooks::restore_hook_frames(parked);
        }
    }

    fn fiber_dropped(&self, fiber_id: u64) {
        PARKED.with(|p| p.borrow_mut().remove(&fiber_id));
    }
}

/// Built-in decorator for the `#[OxPHP\Apm\Trace]` PHP attribute.
///
/// When a PHP developer annotates a function or method with this attribute,
/// the decorator automatically creates a span on entry and closes it on exit,
/// recording any exception as an error event.
struct TraceDecorator {
    /// The attribute's `name`; without one the span is named after the call.
    name: Option<Arc<str>>,
}

impl crate::decorator::Decorator for TraceDecorator {
    fn attribute_name(&self) -> &str {
        "OxPHP\\Apm\\Trace"
    }

    fn targets(&self) -> AttributeTargets {
        AttributeTargets::FUNCTION | AttributeTargets::METHOD
    }

    /// The call's value is the token of the span it opened: a call suspended in
    /// a fiber that outlives the request ends in another request's context.
    fn on_begin(&self, ctx: &DecoratorCallContext, call: &mut u64) -> DecoratorAction {
        PROFILING_CONTEXT.with(|stack| {
            let mut stack = stack.borrow_mut();
            let name = self.name.as_ref().unwrap_or(&ctx.target);
            let local_id = stack.push(Arc::clone(name), vec![]);
            *call = stack.span_token(local_id);
        });

        DecoratorAction::Continue
    }

    fn on_end(&self, _ctx: &DecoratorCallContext, result: &DecoratorCallResult, call: u64) {
        PROFILING_CONTEXT.with(|stack| {
            let mut stack = stack.borrow_mut();
            let Some(local_id) = stack.local_id_of(call) else {
                return;
            };

            // If the decorated function threw, mark the span as error before closing.
            if !result.success {
                if let Some(span) = stack.get_mut(local_id) {
                    span.status_code = 2; // Error
                    if let Some(exc_class) = result.exception_class.as_deref() {
                        push_exception_event(
                            span,
                            exc_class,
                            result.exception_message.as_deref(),
                            result.exception_stacktrace.as_deref(),
                            MESSAGE_MAX_BYTES.load(Ordering::Relaxed),
                            STACKTRACE_MAX_BYTES.load(Ordering::Relaxed),
                        );
                    }
                }
            }

            // Close the span (moves it from open to finished).
            stack.pop(local_id);
        });
    }

    fn configure(&self, args: &AttrArgs) -> Option<Arc<dyn crate::decorator::Decorator>> {
        let name = args
            .str_named("name")
            .or_else(|| args.str(0))
            .filter(|name| !name.is_empty())?;
        Some(Arc::new(Self {
            name: Some(Arc::from(name)),
        }))
    }
}

/// APM configuration read from environment variables during init.
#[derive(Debug, Clone)]
struct ApmConfig {
    slow_query_ms: u64,
    db_capture_params: bool,
}

impl Default for ApmConfig {
    fn default() -> Self {
        Self {
            slow_query_ms: 100,
            db_capture_params: false,
        }
    }
}

/// APM plugin -- automatic performance monitoring and error capture.
///
/// Feature-gated behind `plugin-apm`. Depends on the `otel` plugin for
/// trace export. Reads `OTEL_APM_ENABLED` (or `APM_ENABLED`) to
/// enable/disable at runtime.
pub struct ApmPlugin {
    enabled: bool,
    config: ApmConfig,
}

impl Default for ApmPlugin {
    fn default() -> Self {
        Self::new()
    }
}

impl ApmPlugin {
    pub fn new() -> Self {
        Self {
            enabled: false,
            config: ApmConfig::default(),
        }
    }
}

/// Request handler that resets the span stack per request.
///
/// Runs after trace context (-95) and otel (-80) handlers, so that
/// trace_id and span_id metadata are already present.
struct ApmRequestHandler;

impl PluginRequestHandler for ApmRequestHandler {
    fn handle(&self, _view: &PluginRequestView, _actions: &mut PluginRequestActions) {
        // NOTE: ProfilingContext reset happens on the PHP worker thread in
        // execute_request() (executor/sapi/traditional.rs; worker mode in
        // php/sapi.rs), and connection_meta::clear in
        // ApmThreadHooks before a PHP request starts; neither here.
        // This handler runs on Tokio thread — different TLS from PHP workers.
        // Kept for future use (e.g. extracting metadata for Tokio-side processing).
    }

    fn priority(&self) -> Priority {
        -70
    }
}

/// Default cap for the `exception.stacktrace` attribute (bytes).
const DEFAULT_STACKTRACE_MAX_BYTES: usize = 8192;

/// Default cap for the `exception.message` attribute (bytes). 4096 matches the
/// per-attribute value limit New Relic applies on ingest, so a larger value
/// would be truncated downstream anyway; a real message rarely exceeds a few
/// hundred bytes.
const DEFAULT_MESSAGE_MAX_BYTES: usize = 4096;

/// Runtime cap (bytes) for `exception.stacktrace`, set from
/// `OTEL_APM_STACKTRACE_MAX_BYTES` in `ApmPlugin::init`. `0` disables
/// truncation. Read on the exception path by both the `#[Trace]` decorator and
/// `oxphp_apm_error`.
static STACKTRACE_MAX_BYTES: AtomicUsize = AtomicUsize::new(DEFAULT_STACKTRACE_MAX_BYTES);

/// Runtime cap (bytes) for `exception.message`, set from
/// `OTEL_APM_MESSAGE_MAX_BYTES` in `ApmPlugin::init`. `0` disables truncation.
static MESSAGE_MAX_BYTES: AtomicUsize = AtomicUsize::new(DEFAULT_MESSAGE_MAX_BYTES);

/// Set in `ApmPlugin::init`.
static ENABLED: AtomicBool = AtomicBool::new(false);

/// Whether the APM plugin is on. Off, `oxphp_apm_span_id()` answers "" and the
/// profiling context holds only the profiler's spans.
#[cfg(feature = "php")]
pub(crate) fn enabled() -> bool {
    ENABLED.load(Ordering::Relaxed)
}

/// Slow-query threshold (ms), set from `OTEL_APM_SLOW_QUERY_MS` in
/// `ApmPlugin::init`. Read by the DB auto-instrumentation hooks
/// (`hooks::after_callback`) to stamp `oxphp.db.slow=true` on queries whose
/// wall-time meets or exceeds it. A global (not a plugin field) because the
/// hook callbacks are static `extern "C"` function pointers with no `self`.
static SLOW_QUERY_MS: AtomicU64 = AtomicU64::new(100);

/// Whether to record bound parameters in the `db.params` span attribute, set
/// from `OTEL_APM_DB_CAPTURE_PARAMS_ENABLED` in `ApmPlugin::init`. Read by the
/// DB hooks on the `execute` path. Same static-global rationale as
/// [`SLOW_QUERY_MS`].
static DB_CAPTURE_PARAMS: AtomicBool = AtomicBool::new(false);

/// Slow-query threshold (ms) for the DB auto-instrumentation hooks. `0`
/// disables slow flagging.
#[cfg(feature = "php")]
pub(crate) fn slow_query_ms() -> u64 {
    SLOW_QUERY_MS.load(Ordering::Relaxed)
}

/// Whether the DB hooks should capture bound parameters into `db.params`.
#[cfg(feature = "php")]
pub(crate) fn db_capture_params() -> bool {
    DB_CAPTURE_PARAMS.load(Ordering::Relaxed)
}

/// Push an OTel-semconv `exception` span event. Each attribute is omitted when
/// empty (`exception.type` too, so a bare string reason can be recorded as
/// message-only). The message is truncated to `message_max` and the stacktrace
/// to `stacktrace_max` — the caps are passed in (not read from the globals)
/// so callers stay in control and tests need not mutate process-wide state.
///
/// Called once per decorated frame the exception unwinds through (each span in
/// the error chain records its own exception event, per OTel). The per-attribute
/// caps bound each event, but there is deliberately no *aggregate* per-trace cap:
/// a pathologically deep recursive `#[Trace]` chain (hundreds of frames) can thus
/// produce a large trace payload. Kept stateless on purpose — a per-trace dedup
/// or byte budget would add per-worker state that fibers multiplexed onto one
/// worker would corrupt, for a case that is rare in practice.
fn push_exception_event(
    span: &mut crate::profiling::PendingSpan,
    exc_type: &str,
    message: Option<&str>,
    stacktrace: Option<&str>,
    message_max: usize,
    stacktrace_max: usize,
) {
    let mut attributes: Vec<(Arc<str>, Arc<str>)> = Vec::with_capacity(3);
    if !exc_type.is_empty() {
        // Strip embedded NUL from every script-controlled field (see
        // `strip_nul`) — an anonymous class name carries one by construction, and
        // a worker message/stacktrace is fully user-controlled, so a NUL would
        // otherwise truncate the attribute in a NUL-terminating downstream.
        attributes.push((
            Arc::from("exception.type"),
            Arc::from(strip_nul(exc_type).as_ref()),
        ));
    }
    if let Some(m) = message.filter(|s| !s.is_empty()) {
        attributes.push((
            Arc::from("exception.message"),
            Arc::from(truncate_attr(strip_nul(m).as_ref(), message_max).as_ref()),
        ));
    }
    if let Some(t) = stacktrace.filter(|s| !s.is_empty()) {
        attributes.push((
            Arc::from("exception.stacktrace"),
            Arc::from(truncate_attr(strip_nul(t).as_ref(), stacktrace_max).as_ref()),
        ));
    }
    span.events.push(SpanEvent {
        name: "exception".into(),
        attributes,
        timestamp_ns: now_ns(),
        kind: SpanEventKind::Exception,
    });
}

/// Parse a byte-cap env var (falling back to `default`), publish it to `cell`
/// (the single source of truth read by the decorator and SDK on the exception
/// path), and expose it on the internal config endpoint. The root-span path of
/// the OTel plugin reads the same variables through the same parser.
fn read_cap(
    ctx: &mut PluginContext,
    env: &str,
    expose_key: &str,
    cell: &AtomicUsize,
    default: usize,
) {
    let value = crate::plugins::ox_otel::read_byte_cap("apm", env, default);
    cell.store(value, Ordering::Relaxed);
    ctx.expose_config(expose_key, value as u64);
}

/// Stable string tag for a span event's semantic kind. Emitted as the
/// `oxphp.event.kind` attribute on the exported OTel event so backends
/// (Jaeger / Tempo / Grafana) can distinguish `slow` / `memory_spike` /
/// `mark` / `exception` events that would otherwise differ only by name.
fn event_kind_str(kind: SpanEventKind) -> &'static str {
    match kind {
        SpanEventKind::Mark => "mark",
        SpanEventKind::Sql => "sql",
        SpanEventKind::Http => "http",
        SpanEventKind::Exception => "exception",
        SpanEventKind::Slow => "slow",
        SpanEventKind::MemorySpike => "memory_spike",
        SpanEventKind::Custom => "custom",
    }
}

/// Map a profiling [`SpanEvent`] to an OpenTelemetry span event. The
/// event's `kind` is preserved as the `oxphp.event.kind` attribute since
/// OTel events carry no kind field of their own; the timestamp is the
/// Unix-epoch nanosecond clock the profiler records.
fn map_span_event(ev: &SpanEvent) -> opentelemetry::trace::Event {
    let mut attributes: Vec<KeyValue> = ev
        .attributes
        .iter()
        .map(|(k, v)| KeyValue::new(k.clone(), v.clone()))
        .collect();
    attributes.push(KeyValue::new("oxphp.event.kind", event_kind_str(ev.kind)));
    let timestamp = UNIX_EPOCH + std::time::Duration::from_nanos(ev.timestamp_ns);
    opentelemetry::trace::Event::new(ev.name.clone(), timestamp, attributes, 0)
}

/// Completion handler that logs PHP errors and exports child spans to OTel.
struct ApmCompleteHandler {
    spans: Arc<OnceLock<SpanPipeline>>,
}

impl PluginCompleteHandler for ApmCompleteHandler {
    fn handle(&self, view: &PluginCompleteView) {
        // ── Log PHP errors synchronously (lightweight, just tracing) ──
        for err in view.php_errors {
            tracing::info!(
                plugin = "apm",
                request_id = view.request_id,
                php_error_level = err.level,
                php_error_type = err.error_type,
                php_file = %err.file,
                php_line = err.line,
                has_stacktrace = err.stacktrace.is_some(),
                "PHP error captured: {}", err.message
            );
        }

        // ── Export child spans off the hot path via tokio::spawn ──
        // Only for a request the sampler kept when its context was created:
        // the root of the others is not exported, so their children would
        // arrive as orphans.
        if !view
            .metadata(keys::TRACE_FLAGS)
            .and_then(flags_sampled)
            .unwrap_or(false)
        {
            return;
        }
        let tree = match view.span_tree() {
            Some(CompletedSpanTree::Ready(t)) if t.is_empty() => return,
            Some(tree) => tree,
            None => return,
        };
        if self.spans.get().is_none() {
            return;
        }

        let spans = self.spans.clone();
        let request_id = view.request_id.to_string();
        let trace_state =
            crate::plugins::ox_otel::spans::trace_state(view.metadata(keys::TRACESTATE));

        tokio::spawn(async move {
            // A response sent before its script ended: its spans are known
            // once the script ends.
            let Some(tree) = tree.get().await else {
                return;
            };
            let spans = spans.get().unwrap(); // safe: checked above
            let scope = InstrumentationScope::builder("oxphp-apm").build();

            let mut exported = 0u32;

            for span in tree.finished_spans() {
                let trace_id = match TraceId::from_hex(&span.trace_id) {
                    Ok(id) => id,
                    Err(_) => continue,
                };
                let span_id = match SpanId::from_hex(&span.span_id) {
                    Ok(id) => id,
                    Err(_) => continue,
                };
                // Every parent an APM span has is a span of this process:
                // the request's own, or another APM span.
                let parent = SpanId::from_hex(&span.parent_span_id)
                    .ok()
                    .map(SpanParent::Local);

                let start_time = UNIX_EPOCH + std::time::Duration::from_nanos(span.start_ns);
                let end_time = UNIX_EPOCH + std::time::Duration::from_nanos(span.end_ns);

                let mut attributes: Vec<KeyValue> = span
                    .attributes
                    .iter()
                    .map(|(k, v)| KeyValue::new(k.clone(), v.clone()))
                    .collect();
                if span.leaked {
                    attributes.push(KeyValue::new("oxphp.span.leaked", true));
                }

                let status = match span.status_code {
                    2 => Status::error(
                        span.status_message
                            .as_deref()
                            .unwrap_or("error")
                            .to_string(),
                    ),
                    1 => Status::Ok,
                    _ => Status::Unset,
                };

                // Span events (slow / memory_spike / mark / exception /
                // custom) carry the threshold and label data attached by
                // the profiler decorators and the APM hooks. Map them to
                // OTel span events so they surface in Jaeger / Tempo /
                // Grafana instead of being dropped on export.
                let events: Vec<opentelemetry::trace::Event> =
                    span.events.iter().map(map_span_event).collect();

                spans.end(
                    &scope,
                    EndedSpan {
                        name: span.name.to_string().into(),
                        trace_id,
                        span_id,
                        parent,
                        trace_state: trace_state.clone(),
                        kind: SpanKind::Internal,
                        start_time,
                        end_time,
                        attributes,
                        events,
                        status,
                    },
                );
                exported += 1;
            }

            if exported > 0 {
                tracing::debug!(
                    plugin = "apm",
                    exported,
                    request_id,
                    "Exported APM child spans"
                );
            }
        });
    }

    fn priority(&self) -> Priority {
        -70
    }
}

impl Plugin for ApmPlugin {
    fn name(&self) -> &'static str {
        "apm"
    }

    fn version(&self) -> &'static str {
        "0.1.0"
    }

    fn dependencies(&self) -> PluginDeps {
        PluginDeps {
            required: vec!["otel"],
            ..Default::default()
        }
    }

    fn init(&mut self, ctx: &mut PluginContext) -> Result<(), PluginError> {
        let enabled_raw = ctx
            .config("ENABLED")
            .or_else(|| ctx.config("OTEL_APM_ENABLED"));
        self.enabled =
            crate::config::parse_bool_opt("OTEL_APM_ENABLED", enabled_raw.as_deref(), false)
                .map_err(|e| PluginError::Config(e.to_string()))?;
        ENABLED.store(self.enabled, Ordering::Relaxed);
        let db_capture_raw = ctx.config("OTEL_APM_DB_CAPTURE_PARAMS_ENABLED");
        let db_capture_params = crate::config::parse_bool_opt(
            "OTEL_APM_DB_CAPTURE_PARAMS_ENABLED",
            db_capture_raw.as_deref(),
            false,
        )
        .map_err(|e| PluginError::Config(e.to_string()))?;

        if !self.enabled {
            tracing::info!(
                plugin = "apm",
                "APM plugin disabled (OTEL_APM_ENABLED is falsy or unset)"
            );
            ctx.expose_config("enabled", false);

            // Register no-op PHP SDK functions even when disabled
            php_sdk::register_functions(ctx, false)?;

            // Register attribute class so #[Trace] doesn't fatal even when APM is off
            use crate::plugin::builders::attribute::{ATTR_TARGET_FUNCTION, ATTR_TARGET_METHOD};
            ctx.register_attribute("OxPHP\\Apm\\Trace")
                .target(ATTR_TARGET_FUNCTION | ATTR_TARGET_METHOD)
                .optional_param(
                    "name",
                    crate::plugin::types::PhpType::Nullable(Box::new(
                        crate::plugin::types::PhpType::String,
                    )),
                    crate::plugin::types::PhpValue::Null,
                )
                .build()?;

            return Ok(());
        }

        // Read additional config
        self.config.slow_query_ms = ctx
            .config("OTEL_APM_SLOW_QUERY_MS")
            .and_then(|v| v.parse().ok())
            .unwrap_or(100);

        self.config.db_capture_params = db_capture_params;

        // Publish to the process-global cells the static hook callbacks read
        // (they have no access to `self`).
        SLOW_QUERY_MS.store(self.config.slow_query_ms, Ordering::Relaxed);
        DB_CAPTURE_PARAMS.store(self.config.db_capture_params, Ordering::Relaxed);

        read_cap(
            ctx,
            "OTEL_APM_STACKTRACE_MAX_BYTES",
            "stacktrace_max_bytes",
            &STACKTRACE_MAX_BYTES,
            DEFAULT_STACKTRACE_MAX_BYTES,
        );
        read_cap(
            ctx,
            "OTEL_APM_MESSAGE_MAX_BYTES",
            "message_max_bytes",
            &MESSAGE_MAX_BYTES,
            DEFAULT_MESSAGE_MAX_BYTES,
        );

        // Expose config
        ctx.expose_config("enabled", true);
        ctx.expose_config("slow_query_ms", self.config.slow_query_ms);
        ctx.expose_config("db_capture_params", self.config.db_capture_params);

        php_sdk::register_functions(ctx, true)?;

        // Register the #[OxPHP\Apm\Trace] PHP attribute class
        {
            use crate::plugin::builders::attribute::{ATTR_TARGET_FUNCTION, ATTR_TARGET_METHOD};
            ctx.register_attribute("OxPHP\\Apm\\Trace")
                .target(ATTR_TARGET_FUNCTION | ATTR_TARGET_METHOD)
                .optional_param(
                    "name",
                    crate::plugin::types::PhpType::Nullable(Box::new(
                        crate::plugin::types::PhpType::String,
                    )),
                    crate::plugin::types::PhpValue::Null,
                )
                .build()?;
        }

        let spans: Arc<OnceLock<SpanPipeline>> = ctx
            .service::<Arc<OnceLock<SpanPipeline>>>("otel.spans")
            .cloned()
            .unwrap_or_else(|| Arc::new(OnceLock::new()));

        ctx.on_request(ApmRequestHandler);
        ctx.on_complete(ApmCompleteHandler { spans });
        ctx.register_decorator(TraceDecorator { name: None });
        ctx.on_php_thread(ApmThreadHooks);

        // Register internal PHP function hooks for automatic span creation.
        // register_all() populates the C bridge's pending list.
        // install_callbacks() sets the Rust before/after callbacks.
        // Actual hook installation happens per-thread during RINIT.
        let registered = hooks::register_all();
        hooks::install_callbacks();
        // Note: approved_count() would return 0 here because MINIT hasn't run yet.
        // Report the registration count instead — actual approval happens during MINIT.
        ctx.expose_config("hooks_registered", registered as u64);

        tracing::info!(
            plugin = "apm",
            slow_query_ms = self.config.slow_query_ms,
            db_capture_params = self.config.db_capture_params,
            hooks_registered = registered,
            "APM plugin initialized"
        );

        Ok(())
    }

    fn shutdown(&mut self) {
        if !self.enabled {
            return;
        }
        tracing::info!(plugin = "apm", "APM plugin shutdown complete");
    }

    fn health(&self) -> PluginHealth {
        PluginHealth::Ok
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::events::EventDispatcher;
    use crate::plugin::context::PluginDecoratorDef;
    use crate::plugin::handler::{PluginInternalHandler, PluginMetricsCollector};
    use crate::plugin::php::PluginNativeFunctionDef;
    use std::collections::HashMap;

    fn trace_ctx(target: &str) -> DecoratorCallContext {
        DecoratorCallContext {
            target: Arc::from(target),
            class: None,
            method: None,
            function: Some(Arc::from(target)),
            object_id: 0,
            request_id: String::new(),
            trace_id: String::new(),
            timestamp_ns: 0,
        }
    }

    fn trace_result(success: bool) -> DecoratorCallResult {
        DecoratorCallResult {
            success,
            elapsed_ns: 0,
            exception_class: None,
            exception_message: None,
            exception_stacktrace: None,
        }
    }

    /// Two `#[Trace]` calls that end in the order they began, as a call
    /// suspended in a fiber does when a call on another stack resumes it: each
    /// end closes the span its own begin opened.
    #[test]
    fn trace_calls_ending_in_the_order_they_began_close_their_own_spans() {
        PROFILING_CONTEXT.with(|c| {
            c.borrow_mut().reset(
                crate::profiling::ProfilingMode::ApmOnly,
                "t".into(),
                "r".into(),
                true,
            )
        });
        let trace = TraceDecorator { name: None };

        let (mut a, mut b) = (0, 0);
        trace.on_begin(&trace_ctx("a"), &mut a);
        trace.on_begin(&trace_ctx("b"), &mut b);
        trace.on_end(&trace_ctx("a"), &trace_result(false), a);
        trace.on_end(&trace_ctx("b"), &trace_result(true), b);

        let finished = PROFILING_CONTEXT.with(|c| c.borrow_mut().take_finished());
        let status = |name: &str| {
            finished
                .iter()
                .find(|s| &*s.name == name)
                .map(|s| s.status_code)
        };
        assert_eq!(finished.len(), 2);
        assert_eq!(
            status("a"),
            Some(2),
            "the call that failed is the one marked"
        );
        assert_eq!(status("b"), Some(0));
        assert_eq!(&*finished[0].name, "a", "a's end closes a's span");
    }

    /// A call suspended in a fiber that outlives its request, as one kept in a
    /// static property does in worker mode, ends in a later request. Its span
    /// closed with the first one, and span ids start over in the second.
    #[test]
    fn a_trace_call_ending_in_a_later_request_leaves_its_spans_alone() {
        let next_request = || {
            PROFILING_CONTEXT.with(|c| {
                c.borrow_mut().reset(
                    crate::profiling::ProfilingMode::ApmOnly,
                    "t".into(),
                    "r".into(),
                    true,
                )
            })
        };
        let trace = TraceDecorator { name: None };
        let (mut kept, mut own) = (0, 0);

        next_request();
        trace.on_begin(&trace_ctx("kept"), &mut kept);
        next_request();
        trace.on_begin(&trace_ctx("own"), &mut own);
        trace.on_end(&trace_ctx("kept"), &trace_result(false), kept);
        assert_eq!(
            PROFILING_CONTEXT.with(|c| c.borrow().open_count()),
            1,
            "the second request's span is still open"
        );

        trace.on_end(&trace_ctx("own"), &trace_result(true), own);
        let finished = PROFILING_CONTEXT.with(|c| c.borrow_mut().take_finished());
        assert_eq!(finished.len(), 1);
        assert_eq!(&*finished[0].name, "own");
        assert_eq!(finished[0].status_code, 0);
    }

    fn frame(span_local_id: u32) -> hooks::HookFrame {
        hooks::HookFrame {
            span_local_id,
            start: std::time::Instant::now(),
            slow_eligible: false,
        }
    }

    /// The hook frames of this thread, emptied, as their span ids.
    fn take_frames() -> Vec<u32> {
        hooks::take_hook_frames()
            .iter()
            .map(|f| f.span_local_id)
            .collect()
    }

    /// The handler an enabled plugin subscribes is the one that carries a
    /// request's open hook frames with its fiber: what it parks leaves the
    /// thread empty for the request admitted in the meantime, and comes back
    /// only to the fiber it was parked for.
    #[test]
    fn enabled_apm_parks_the_hook_frames_with_their_fiber() {
        let mut plugin = ApmPlugin::new();
        let (_, handlers) = init_apm_plugin(
            &mut plugin,
            &[("APM_ENABLED", None), ("OTEL_APM_ENABLED", Some("true"))],
        );
        assert_eq!(handlers.len(), 1);
        let hooks = &handlers[0];
        let _ = take_frames();

        hooks::push_frame(frame(7));
        hooks.fiber_parked(1);
        assert_eq!(take_frames(), Vec::<u32>::new());

        // A neighbour parks its own, and the first fiber comes back to its own.
        hooks::push_frame(frame(1));
        hooks.fiber_parked(2);
        hooks.fiber_resumed(1);
        assert_eq!(take_frames(), vec![7]);

        // A fiber destroyed while parked takes its frames with it.
        hooks.fiber_dropped(2);
        hooks.fiber_resumed(2);
        assert_eq!(take_frames(), Vec::<u32>::new());
    }

    /// A resume with nothing parked for the fiber leaves the thread's frames
    /// as they are.
    #[test]
    fn resuming_a_fiber_never_parked_leaves_the_frames_alone() {
        let mut plugin = ApmPlugin::new();
        let (_, handlers) = init_apm_plugin(
            &mut plugin,
            &[("APM_ENABLED", None), ("OTEL_APM_ENABLED", Some("true"))],
        );
        let _ = take_frames();

        hooks::push_frame(frame(6));
        handlers[0].fiber_resumed(42);
        assert_eq!(take_frames(), vec![6]);
    }

    /// Connection metadata is keyed by object handle, and the next request on
    /// the thread hands the same handles out again: it starts without the
    /// last request's.
    #[test]
    fn a_request_opening_forgets_the_connections_of_the_last_one() {
        let mut plugin = ApmPlugin::new();
        let (_, handlers) = init_apm_plugin(
            &mut plugin,
            &[("APM_ENABLED", None), ("OTEL_APM_ENABLED", Some("true"))],
        );
        connection_meta::store(
            9,
            connection_meta::parse_pdo_dsn("mysql:host=db;dbname=app"),
        );
        assert!(connection_meta::get(9, true).is_some());

        handlers[0].request_frame_opening(RequestScope::EachRequest);
        assert!(connection_meta::get(9, true).is_none());
    }

    /// The startup can open connections of its own (a session's objects wake
    /// up inside it), and they belong to the request that has just opened.
    #[test]
    fn a_request_opened_keeps_the_connections_its_startup_made() {
        let mut plugin = ApmPlugin::new();
        let (_, handlers) = init_apm_plugin(
            &mut plugin,
            &[("APM_ENABLED", None), ("OTEL_APM_ENABLED", Some("true"))],
        );
        handlers[0].request_frame_opening(RequestScope::EachRequest);
        connection_meta::store(
            10,
            connection_meta::parse_pdo_dsn("mysql:host=db;dbname=app"),
        );

        handlers[0].request_frame_opened(RequestScope::EachRequest);
        assert!(connection_meta::get(10, true).is_some());
    }

    /// With APM off nothing pushes onto these stacks or that map, so nothing
    /// has to follow PHP threads either.
    #[test]
    fn disabled_apm_subscribes_to_no_php_thread_event() {
        let mut plugin = ApmPlugin::new();
        let (_, handlers) = init_apm_plugin(
            &mut plugin,
            &[("APM_ENABLED", None), ("OTEL_APM_ENABLED", None)],
        );
        assert!(handlers.is_empty());
    }

    /// Initialise the plugin with `vars` applied to the environment for the
    /// duration of `init`, under the crate-wide env lock. Plugin init is the
    /// only step in these tests that reads the environment, so scoping the
    /// lock to this call is enough. The setup lives inside the closure rather
    /// than in a helper of its own so that this module has no callable path
    /// that runs `init` outside the lock — running it outside is how these
    /// tests used to see each other's `APM_ENABLED` / `OTEL_APM_*` writes when
    /// the harness ran them in parallel.
    fn init_apm_plugin(
        plugin: &mut ApmPlugin,
        vars: &[(&str, Option<&str>)],
    ) -> (
        HashMap<String, serde_json::Value>,
        Vec<Box<dyn PluginPhpThreadHandler>>,
    ) {
        // `PluginContext::config` falls back to the unprefixed key, so an
        // ambient `ENABLED=1` would turn the plugin on in the tests that
        // assert it stays off. Pinned ahead of the caller's own variables,
        // which still win if a test ever needs to set it.
        let mut pinned: Vec<(&str, Option<&str>)> = vec![("ENABLED", None)];
        pinned.extend_from_slice(vars);
        crate::config::test_env::with_env(&pinned, || {
            let mut dispatcher = EventDispatcher::new();
            let mut services: HashMap<String, Box<dyn std::any::Any + Send + Sync>> =
                HashMap::new();
            let mut config_values = HashMap::new();
            let mut metrics_collectors: Vec<Box<dyn PluginMetricsCollector>> = Vec::new();
            let mut internal_routes: HashMap<String, Box<dyn PluginInternalHandler>> =
                HashMap::new();
            let mut internal_route_prefixes: Vec<(String, Box<dyn PluginInternalHandler>)> =
                Vec::new();
            let mut native_php_functions: Vec<PluginNativeFunctionDef> = Vec::new();
            let mut decorators: Vec<PluginDecoratorDef> = Vec::new();
            let mut php_classes = Vec::new();
            let mut php_interfaces = Vec::new();
            let mut php_enums = Vec::new();
            let mut php_attributes = Vec::new();
            let mut php_functions = Vec::new();
            let mut trace_sampler = None;
            let mut php_thread_handlers = Vec::new();

            let mut ctx = PluginContext::new(
                "apm".into(),
                "__oxp_apm_".into(),
                &mut dispatcher,
                &mut services,
                &mut config_values,
                &mut metrics_collectors,
                &mut internal_routes,
                &mut internal_route_prefixes,
                &mut native_php_functions,
                &mut decorators,
                &mut php_classes,
                &mut php_interfaces,
                &mut php_enums,
                &mut php_attributes,
                &mut php_functions,
                &mut trace_sampler,
                &mut php_thread_handlers,
            );
            plugin.init(&mut ctx).unwrap();
            drop(ctx);
            (config_values, php_thread_handlers)
        })
    }

    #[test]
    fn test_apm_plugin_disabled_by_default() {
        let mut plugin = ApmPlugin::new();
        let (config, _) = init_apm_plugin(
            &mut plugin,
            &[("APM_ENABLED", None), ("OTEL_APM_ENABLED", None)],
        );

        assert_eq!(plugin.name(), "apm");
        assert_eq!(plugin.version(), "0.1.0");
        assert!(!plugin.enabled);
        assert_eq!(config.get("enabled"), Some(&serde_json::json!(false)));
        assert_eq!(plugin.health(), PluginHealth::Ok);
    }

    #[test]
    fn test_apm_plugin_depends_on_otel() {
        let plugin = ApmPlugin::new();
        let deps = plugin.dependencies();
        assert_eq!(deps.required, vec!["otel"]);
        assert!(deps.optional.is_empty());
        assert!(deps.services.is_empty());
    }

    #[test]
    fn test_apm_plugin_health_ok() {
        let plugin = ApmPlugin::new();
        assert_eq!(plugin.health(), PluginHealth::Ok);
    }

    #[test]
    fn test_apm_plugin_name_and_version() {
        let plugin = ApmPlugin::new();
        assert_eq!(plugin.name(), "apm");
        assert_eq!(plugin.version(), "0.1.0");
    }

    #[test]
    fn test_apm_plugin_enabled_via_env() {
        let mut plugin = ApmPlugin::new();
        let (config, _) = init_apm_plugin(
            &mut plugin,
            &[("APM_ENABLED", None), ("OTEL_APM_ENABLED", Some("true"))],
        );

        assert!(plugin.enabled);
        assert_eq!(config.get("enabled"), Some(&serde_json::json!(true)));
    }

    #[test]
    fn test_apm_plugin_enabled_via_prefixed_env() {
        let mut plugin = ApmPlugin::new();
        let (config, _) = init_apm_plugin(
            &mut plugin,
            &[("OTEL_APM_ENABLED", None), ("APM_ENABLED", Some("1"))],
        );

        assert!(plugin.enabled);
        assert_eq!(config.get("enabled"), Some(&serde_json::json!(true)));
    }

    #[test]
    fn test_apm_plugin_shutdown_disabled() {
        let mut plugin = ApmPlugin::new();
        plugin.shutdown(); // should not panic
    }

    #[test]
    fn test_apm_plugin_shutdown_enabled() {
        let mut plugin = ApmPlugin::new();
        init_apm_plugin(
            &mut plugin,
            &[("APM_ENABLED", None), ("OTEL_APM_ENABLED", Some("true"))],
        );
        plugin.shutdown(); // should not panic
    }

    #[test]
    fn test_apm_plugin_default_trait() {
        let plugin = ApmPlugin::default();
        assert_eq!(plugin.name(), "apm");
        assert!(!plugin.enabled);
    }

    #[test]
    fn test_custom_config() {
        let mut plugin = ApmPlugin::new();
        let (config, _) = init_apm_plugin(
            &mut plugin,
            &[
                ("APM_ENABLED", None),
                ("OTEL_APM_ENABLED", Some("true")),
                ("OTEL_APM_SLOW_QUERY_MS", Some("250")),
                ("OTEL_APM_DB_CAPTURE_PARAMS_ENABLED", Some("true")),
            ],
        );

        assert_eq!(plugin.config.slow_query_ms, 250);
        assert!(plugin.config.db_capture_params);
        assert_eq!(config.get("slow_query_ms"), Some(&serde_json::json!(250)));
        assert_eq!(
            config.get("db_capture_params"),
            Some(&serde_json::json!(true))
        );
    }

    #[test]
    fn test_request_handler_is_noop() {
        // ApmRequestHandler is a no-op on Tokio thread.
        // Actual span stack reset happens on PHP worker thread in execute_request().
        let handler = ApmRequestHandler;
        let method = http::Method::GET;
        let uri: http::Uri = "/test".parse().unwrap();
        let addr: std::net::SocketAddr = "127.0.0.1:8080".parse().unwrap();
        let headers = http::HeaderMap::new();
        let cookies = crate::plugin::cookies::PluginCookies { cookies: vec![] };
        let view = PluginRequestView::new(&method, &uri, addr, "req-1", &headers, cookies, &[]);
        let mut actions = PluginRequestActions::new();
        handler.handle(&view, &mut actions); // should not panic
    }

    #[test]
    fn test_request_handler_priority() {
        let handler = ApmRequestHandler;
        assert_eq!(handler.priority(), -70);
    }

    #[test]
    fn test_complete_handler_priority() {
        let handler = ApmCompleteHandler {
            spans: Arc::new(OnceLock::new()),
        };
        assert_eq!(handler.priority(), -70);
    }

    #[test]
    fn test_complete_handler_with_profile_tree() {
        use crate::profiling::{FinishedSpan, ProfilingMode, SpanTree};

        let finished = vec![FinishedSpan {
            local_id: 1,
            trace_id: "aaaaaaaaaaaaaaaabbbbbbbbbbbbbbbb".into(),
            span_id: "1111111111111111".into(),
            parent_span_id: "2222222222222222".into(),
            name: "test.span".into(),
            start_ns: 1700000000000000,
            end_ns: 1700000000000500,
            cpu_ns: 0,
            mem_enter: 0,
            mem_exit: 0,
            mem_peak: 0,
            attributes: vec![("key".into(), "val".into())],
            events: vec![],
            status_code: 0,
            status_message: None,
            leaked: false,
        }];
        let tree = Arc::new(SpanTree {
            finished,
            trace_id: "aaaaaaaaaaaaaaaabbbbbbbbbbbbbbbb".into(),
            root_span_id: "2222222222222222".into(),
            mode: ProfilingMode::ApmOnly,
            truncated: false,
            depth_dropped: 0,
        });

        let handler = ApmCompleteHandler {
            spans: Arc::new(OnceLock::new()),
        };

        let addr: std::net::SocketAddr = "127.0.0.1:8080".parse().unwrap();
        let view = PluginCompleteView::new(
            "req-1",
            "GET",
            "/test",
            200,
            std::time::Duration::from_millis(10),
            addr,
            0,
            0,
            &[],
            &[],
            Some(&tree),
            None,
            None,
            None,
            None,
        );

        handler.handle(&view); // should not panic even without a span pipeline
    }

    /// The child spans of a request its trace flags mark unsampled are not
    /// exported: their root is not either, so they would arrive as orphans.
    #[test]
    fn a_request_that_was_not_sampled_exports_no_child_spans() {
        use crate::profiling::{FinishedSpan, ProfilingMode, SpanTree};

        let span = |span_id: &str, parent_span_id: &str| FinishedSpan {
            local_id: 1,
            trace_id: "aaaaaaaaaaaaaaaabbbbbbbbbbbbbbbb".into(),
            span_id: span_id.into(),
            parent_span_id: parent_span_id.into(),
            name: "test.span".into(),
            start_ns: 1700000000000000,
            end_ns: 1700000000000500,
            cpu_ns: 0,
            mem_enter: 0,
            mem_exit: 0,
            mem_peak: 0,
            attributes: vec![],
            events: vec![],
            status_code: 0,
            status_message: None,
            leaked: false,
        };
        let tree = Arc::new(SpanTree {
            finished: vec![
                span("1111111111111111", "2222222222222222"),
                span("3333333333333333", ""),
            ],
            trace_id: "aaaaaaaaaaaaaaaabbbbbbbbbbbbbbbb".into(),
            root_span_id: "2222222222222222".into(),
            mode: ProfilingMode::ApmOnly,
            truncated: false,
            depth_dropped: 0,
        });
        let captured = crate::plugins::ox_otel::spans::testing::Captured::default();
        let handler = ApmCompleteHandler {
            spans: Arc::new(OnceLock::from(captured.pipeline())),
        };
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        let _guard = rt.enter();
        // Flags that say not sampled, and none at all: a request nobody
        // decided on is not exported either.
        for flags in [Some("00"), None] {
            let mut metadata: Vec<crate::events::MetadataEntry> = vec![
                ("trace_id".into(), "aaaaaaaaaaaaaaaabbbbbbbbbbbbbbbb".into()),
                ("span_id".into(), "2222222222222222".into()),
            ];
            if let Some(flags) = flags {
                metadata.push(("trace_flags".into(), flags.into()));
            }
            let view = PluginCompleteView::new(
                "req-1",
                "GET",
                "/test",
                200,
                std::time::Duration::from_millis(10),
                "127.0.0.1:8080".parse().unwrap(),
                0,
                0,
                &metadata,
                &[],
                Some(&tree),
                None,
                None,
                None,
                None,
            );
            handler.handle(&view);
            // On this runtime a task the handler spawned runs while the loop
            // yields, and exporting takes it no await of its own.
            rt.block_on(async {
                for _ in 0..20 {
                    tokio::task::yield_now().await;
                }
            });

            let spans = captured.spans.lock().unwrap().clone();
            assert!(spans.is_empty(), "flags {flags:?}: {spans:?}");
        }
    }

    /// The child spans of a request the sampler kept are exported with their
    /// parent, built in this process, and with the request's incoming
    /// tracestate.
    #[test]
    fn child_spans_of_a_sampled_request_keep_their_parent_and_tracestate() {
        use crate::profiling::{FinishedSpan, ProfilingMode, SpanTree};

        let span = |span_id: &str, parent_span_id: &str| FinishedSpan {
            local_id: 1,
            trace_id: "aaaaaaaaaaaaaaaabbbbbbbbbbbbbbbb".into(),
            span_id: span_id.into(),
            parent_span_id: parent_span_id.into(),
            name: "test.span".into(),
            start_ns: 1700000000000000,
            end_ns: 1700000000000500,
            cpu_ns: 0,
            mem_enter: 0,
            mem_exit: 0,
            mem_peak: 0,
            attributes: vec![],
            events: vec![],
            status_code: 0,
            status_message: None,
            leaked: false,
        };
        let tree = Arc::new(SpanTree {
            finished: vec![
                span("1111111111111111", "2222222222222222"),
                span("3333333333333333", ""),
            ],
            trace_id: "aaaaaaaaaaaaaaaabbbbbbbbbbbbbbbb".into(),
            root_span_id: "2222222222222222".into(),
            mode: ProfilingMode::ApmOnly,
            truncated: false,
            depth_dropped: 0,
        });
        let captured = crate::plugins::ox_otel::spans::testing::Captured::default();
        let handler = ApmCompleteHandler {
            spans: Arc::new(OnceLock::from(captured.pipeline())),
        };
        let metadata: Vec<crate::events::MetadataEntry> = vec![
            ("trace_id".into(), "aaaaaaaaaaaaaaaabbbbbbbbbbbbbbbb".into()),
            ("span_id".into(), "2222222222222222".into()),
            ("trace_flags".into(), "01".into()),
            ("tracestate".into(), "a=1,b=2".into()),
        ];
        let view = PluginCompleteView::new(
            "req-1",
            "GET",
            "/test",
            200,
            std::time::Duration::from_millis(10),
            "127.0.0.1:8080".parse().unwrap(),
            0,
            0,
            &metadata,
            &[],
            Some(&tree),
            None,
            None,
            None,
            None,
        );

        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        let _guard = rt.enter();
        handler.handle(&view);
        rt.block_on(async {
            for _ in 0..200 {
                if captured.spans.lock().unwrap().len() >= 2 {
                    break;
                }
                tokio::time::sleep(std::time::Duration::from_millis(10)).await;
            }
        });

        let mut spans = captured.spans.lock().unwrap().clone();
        spans.sort_by_key(|span| span.span_context.span_id().to_bytes());
        assert_eq!(spans.len(), 2, "{spans:?}");
        for span in &spans {
            assert!(span.span_context.is_sampled());
            assert_eq!(span.instrumentation_scope.name(), "oxphp-apm");
            assert_eq!(span.span_kind, SpanKind::Internal);
            assert_eq!(span.span_context.trace_state().header(), "a=1,b=2");
        }
        assert_eq!(
            spans[0].parent_span_id,
            SpanId::from_hex("2222222222222222").unwrap()
        );
        // Its parent is the request's span, built in this process.
        assert!(!spans[0].parent_span_is_remote);
        assert_eq!(spans[1].parent_span_id, SpanId::INVALID);
        assert!(!spans[1].parent_span_is_remote);
    }

    #[test]
    fn map_span_event_preserves_name_attributes_kind_and_timestamp() {
        use crate::profiling::SpanEvent;

        let ev = SpanEvent {
            name: "slow".into(),
            attributes: vec![
                (Arc::from("threshold_ms"), Arc::from("1")),
                (Arc::from("elapsed_ms"), Arc::from("150")),
            ],
            timestamp_ns: 1_700_000_000_000_000_000,
            kind: SpanEventKind::Slow,
        };

        let otel = map_span_event(&ev);

        assert_eq!(otel.name.as_ref(), "slow");
        // threshold_ms + elapsed_ms + the synthesised oxphp.event.kind.
        assert_eq!(otel.attributes.len(), 3);

        let attr = |key: &str| {
            otel.attributes
                .iter()
                .find(|kv| kv.key.as_str() == key)
                .map(|kv| kv.value.as_str().into_owned())
        };
        assert_eq!(attr("threshold_ms").as_deref(), Some("1"));
        assert_eq!(attr("elapsed_ms").as_deref(), Some("150"));
        assert_eq!(attr("oxphp.event.kind").as_deref(), Some("slow"));

        assert_eq!(
            otel.timestamp,
            UNIX_EPOCH + std::time::Duration::from_nanos(1_700_000_000_000_000_000)
        );
    }

    #[test]
    fn event_kind_str_covers_every_variant() {
        assert_eq!(event_kind_str(SpanEventKind::Mark), "mark");
        assert_eq!(event_kind_str(SpanEventKind::Sql), "sql");
        assert_eq!(event_kind_str(SpanEventKind::Http), "http");
        assert_eq!(event_kind_str(SpanEventKind::Exception), "exception");
        assert_eq!(event_kind_str(SpanEventKind::Slow), "slow");
        assert_eq!(event_kind_str(SpanEventKind::MemorySpike), "memory_spike");
        assert_eq!(event_kind_str(SpanEventKind::Custom), "custom");
    }

    #[test]
    fn test_default_config_values() {
        let mut plugin = ApmPlugin::new();
        let (config, _) = init_apm_plugin(
            &mut plugin,
            &[
                ("APM_ENABLED", None),
                ("OTEL_APM_ENABLED", Some("true")),
                ("OTEL_APM_SLOW_QUERY_MS", None),
                ("OTEL_APM_DB_CAPTURE_PARAMS_ENABLED", None),
            ],
        );

        assert_eq!(plugin.config.slow_query_ms, 100);
        assert!(!plugin.config.db_capture_params);
        assert_eq!(config.get("slow_query_ms"), Some(&serde_json::json!(100)));
        assert_eq!(
            config.get("db_capture_params"),
            Some(&serde_json::json!(false))
        );
    }

    // -----------------------------------------------------------------------
    // TraceDecorator tests
    // -----------------------------------------------------------------------

    use crate::decorator::Decorator;

    fn make_call_context(target: &str) -> DecoratorCallContext {
        DecoratorCallContext {
            target: Arc::from(target),
            class: None,
            method: None,
            function: Some(Arc::from(target)),
            object_id: 0,
            request_id: "req-test".into(),
            trace_id: "trace-test".into(),
            timestamp_ns: 1000,
        }
    }

    #[test]
    fn test_trace_decorator_attribute_name() {
        let decorator = TraceDecorator { name: None };
        assert_eq!(decorator.attribute_name(), "OxPHP\\Apm\\Trace");
    }

    #[test]
    fn test_trace_decorator_targets() {
        let decorator = TraceDecorator { name: None };
        let targets = decorator.targets();
        assert!(targets.contains(AttributeTargets::FUNCTION));
        assert!(targets.contains(AttributeTargets::METHOD));
        assert!(!targets.contains(AttributeTargets::CLASS));
    }

    /// The attribute's `name`, given either way, names the span.
    #[test]
    fn trace_decorator_names_the_span_after_its_argument() {
        use crate::decorator::types::AttrArg;

        let string = |s: &str| AttrArg::Str(Arc::from(s));
        for (args, want) in [
            (AttrArgs::positional(vec![string("checkout")]), "checkout"),
            (
                AttrArgs::from_pairs(vec![(Some(Arc::from("name")), string("checkout"))]),
                "checkout",
            ),
            (AttrArgs::positional(vec![string("")]), "App\\Cart::pay"),
            (AttrArgs::positional(vec![AttrArg::Null]), "App\\Cart::pay"),
            (AttrArgs::default(), "App\\Cart::pay"),
        ] {
            PROFILING_CONTEXT.with(|s| {
                s.borrow_mut().reset(
                    crate::profiling::ProfilingMode::ApmOnly,
                    "trace-1".into(),
                    "root-1".into(),
                    true,
                )
            });
            let template: Arc<dyn Decorator> = Arc::new(TraceDecorator { name: None });
            let decorator = template.configure(&args).unwrap_or(template);
            decorator.on_begin(&make_call_context("App\\Cart::pay"), &mut 0);
            PROFILING_CONTEXT.with(|s| {
                assert_eq!(s.borrow().current().unwrap().name.as_ref(), want);
            });
        }
    }

    #[test]
    fn test_trace_decorator_on_begin_creates_span() {
        // Reset the span stack
        PROFILING_CONTEXT.with(|s| {
            s.borrow_mut().reset(
                crate::profiling::ProfilingMode::ApmOnly,
                "trace-1".into(),
                "root-1".into(),
                true,
            )
        });

        let decorator = TraceDecorator { name: None };
        let ctx = make_call_context("App\\Service::findById");

        let mut call = 0;
        let action = decorator.on_begin(&ctx, &mut call);
        assert_eq!(action, DecoratorAction::Continue);

        // Verify a span was pushed onto the stack
        PROFILING_CONTEXT.with(|s| {
            let stack = s.borrow();
            assert_eq!(stack.open_count(), 1);
            let current = stack.current().unwrap();
            assert_eq!(current.name.as_ref(), "App\\Service::findById");
        });

        // The call carries the token of the span it opened.
        PROFILING_CONTEXT.with(|s| {
            let stack = s.borrow();
            let opened = stack.current().unwrap().local_id;
            assert_eq!(stack.local_id_of(call), Some(opened));
        });
    }

    #[test]
    fn test_trace_decorator_on_end_closes_span() {
        // Reset the span stack
        PROFILING_CONTEXT.with(|s| {
            s.borrow_mut().reset(
                crate::profiling::ProfilingMode::ApmOnly,
                "trace-2".into(),
                "root-2".into(),
                true,
            )
        });

        let decorator = TraceDecorator { name: None };
        let ctx = make_call_context("my_function");

        // Begin
        let mut call = 0;
        decorator.on_begin(&ctx, &mut call);
        assert_eq!(PROFILING_CONTEXT.with(|s| s.borrow().open_count()), 1);

        // End (success)
        let result = DecoratorCallResult {
            success: true,
            elapsed_ns: 5_000_000,
            exception_class: None,
            exception_message: None,
            exception_stacktrace: None,
        };
        decorator.on_end(&ctx, &result, call);

        // Span should be closed (moved to finished)
        PROFILING_CONTEXT.with(|s| {
            let stack = s.borrow();
            assert_eq!(stack.open_count(), 0);
            assert_eq!(stack.finished_count(), 1);
        });

        // Verify the finished span
        PROFILING_CONTEXT.with(|s| {
            let mut stack = s.borrow_mut();
            let finished = stack.take_finished();
            assert_eq!(finished.len(), 1);
            assert_eq!(finished[0].name.as_ref(), "my_function");
            assert_eq!(finished[0].status_code, 0); // Unset (success)
            assert!(finished[0].events.is_empty());
            assert!(!finished[0].leaked);
        });
    }

    #[test]
    fn test_trace_decorator_on_end_records_exception() {
        // Reset the span stack
        PROFILING_CONTEXT.with(|s| {
            s.borrow_mut().reset(
                crate::profiling::ProfilingMode::ApmOnly,
                "trace-3".into(),
                "root-3".into(),
                true,
            )
        });

        let decorator = TraceDecorator { name: None };
        let ctx = make_call_context("App\\PaymentService::charge");

        // Begin
        let mut call = 0;
        decorator.on_begin(&ctx, &mut call);

        // End with exception
        let result = DecoratorCallResult {
            success: false,
            elapsed_ns: 1_000,
            exception_class: Some("RuntimeException".into()),
            exception_message: Some("connection refused".into()),
            exception_stacktrace: Some("#0 /app/Db.php(9): connect()\n#1 {main}".into()),
        };
        decorator.on_end(&ctx, &result, call);

        // Span should be closed with error status
        PROFILING_CONTEXT.with(|s| {
            let mut stack = s.borrow_mut();
            let finished = stack.take_finished();
            assert_eq!(finished.len(), 1);
            assert_eq!(finished[0].name.as_ref(), "App\\PaymentService::charge");
            assert_eq!(finished[0].status_code, 2); // Error

            // Should have an exception event with full OTel data
            assert_eq!(finished[0].events.len(), 1);
            let ev = &finished[0].events[0];
            assert_eq!(ev.name, "exception");
            assert_eq!(ev.attributes.len(), 3);
            assert_eq!(ev.attributes[0].0.as_ref(), "exception.type");
            assert_eq!(ev.attributes[0].1.as_ref(), "RuntimeException");
            assert_eq!(ev.attributes[1].0.as_ref(), "exception.message");
            assert_eq!(ev.attributes[1].1.as_ref(), "connection refused");
            assert_eq!(ev.attributes[2].0.as_ref(), "exception.stacktrace");
            assert!(ev.attributes[2].1.as_ref().contains("#0 /app/Db.php(9)"));
        });
    }

    // `truncate_attr` unit tests live next to the implementation in `ox_otel`
    // (this plugin only re-exports it); its APM-specific use is covered by
    // `push_exception_event_truncates_message` below.

    #[test]
    fn push_exception_event_full_set() {
        PROFILING_CONTEXT.with(|s| {
            s.borrow_mut().reset(
                crate::profiling::ProfilingMode::ApmOnly,
                "trace-x".into(),
                "root-x".into(),
                true,
            )
        });
        let id = PROFILING_CONTEXT.with(|s| s.borrow_mut().push(Arc::from("f"), vec![]));

        PROFILING_CONTEXT.with(|s| {
            let mut stack = s.borrow_mut();
            let span = stack.get_mut(id).unwrap();
            push_exception_event(
                span,
                "RuntimeException",
                Some("Payment declined"),
                Some("#0 /app/Pay.php(42): charge()\n#1 {main}"),
                4096,
                8192,
            );
            let ev = &span.events[0];
            assert_eq!(ev.name, "exception");
            assert_eq!(ev.attributes.len(), 3);
            assert_eq!(
                ev.attributes[0],
                (Arc::from("exception.type"), Arc::from("RuntimeException"))
            );
            assert_eq!(ev.attributes[1].0.as_ref(), "exception.message");
            assert_eq!(ev.attributes[1].1.as_ref(), "Payment declined");
            assert_eq!(ev.attributes[2].0.as_ref(), "exception.stacktrace");
        });
    }

    #[test]
    fn push_exception_event_skips_empty_optionals() {
        PROFILING_CONTEXT.with(|s| {
            s.borrow_mut().reset(
                crate::profiling::ProfilingMode::ApmOnly,
                "trace-y".into(),
                "root-y".into(),
                true,
            )
        });
        let id = PROFILING_CONTEXT.with(|s| s.borrow_mut().push(Arc::from("g"), vec![]));
        PROFILING_CONTEXT.with(|s| {
            let mut stack = s.borrow_mut();
            let span = stack.get_mut(id).unwrap();
            push_exception_event(span, "LogicException", None, Some(""), 4096, 8192);
            assert_eq!(span.events[0].attributes.len(), 1); // only exception.type
        });
    }

    #[test]
    fn push_exception_event_message_only_when_type_empty() {
        // A bare string reason (oxphp_apm_error('...')) has no class: the event
        // carries exception.message with no exception.type.
        PROFILING_CONTEXT.with(|s| {
            s.borrow_mut().reset(
                crate::profiling::ProfilingMode::ApmOnly,
                "trace-w".into(),
                "root-w".into(),
                true,
            )
        });
        let id = PROFILING_CONTEXT.with(|s| s.borrow_mut().push(Arc::from("i"), vec![]));
        PROFILING_CONTEXT.with(|s| {
            let mut stack = s.borrow_mut();
            let span = stack.get_mut(id).unwrap();
            push_exception_event(span, "", Some("gateway timeout"), None, 4096, 8192);
            let ev = &span.events[0];
            assert_eq!(ev.attributes.len(), 1);
            assert_eq!(ev.attributes[0].0.as_ref(), "exception.message");
            assert_eq!(ev.attributes[0].1.as_ref(), "gateway timeout");
        });
    }

    #[test]
    fn push_exception_event_truncates_message() {
        // Caps are passed in, so the test never mutates the process-wide globals
        // (which parallel tests read).
        PROFILING_CONTEXT.with(|s| {
            s.borrow_mut().reset(
                crate::profiling::ProfilingMode::ApmOnly,
                "trace-z".into(),
                "root-z".into(),
                true,
            )
        });
        let id = PROFILING_CONTEXT.with(|s| s.borrow_mut().push(Arc::from("h"), vec![]));
        let big_message = "SQL error: ".to_string() + &"A".repeat(10_000);
        PROFILING_CONTEXT.with(|s| {
            let mut stack = s.borrow_mut();
            let span = stack.get_mut(id).unwrap();
            push_exception_event(span, "PDOException", Some(&big_message), None, 128, 8192);
            let msg = &span.events[0].attributes[1];
            assert_eq!(msg.0.as_ref(), "exception.message");
            assert!(
                msg.1.as_ref().len() <= 128,
                "len was {}",
                msg.1.as_ref().len()
            );
            assert!(msg.1.as_ref().ends_with("…(truncated)"));
        });
    }
}
