//! The `ox_profiler` plugin — per-request profiling activation.
//!
//! Reads `PROFILER_*` env vars at startup, inspects each incoming request for
//! the trigger header (or random sampling), and — when
//! activation is decided — sets `ProfilingMode::ProfileAll` so the PHP worker
//! runs its request under full profiling.

pub mod config;
pub mod php_sdk;
pub mod routes;
pub mod storage;
pub mod trigger;

pub use self::trigger::{ActivationDecision, ActivationSource};

use crate::events::Priority;
use crate::plugin::handler::{
    PluginCompleteHandler, PluginCompleteView, PluginRequestActions, PluginRequestHandler,
    PluginRequestView,
};
use crate::plugin::{Plugin, PluginContext, PluginDeps, PluginError, PluginHealth};
use crate::profiling::{CompletedSpanTree, ProfilingMode};

use self::config::ProfilerConfig;
use self::trigger::should_profile;

/// Request-metadata key carrying the trigger's decision from the request
/// handler, which runs before routing, to the complete handler, which runs
/// after the response is sent. The metadata vector is the channel that spans
/// both: it is taken off `RequestReceived`, carried through dispatch and
/// `ResponseBuilding`, and moved into `RequestComplete`. Entries are read by
/// key and no handler in the tree rewrites another's, so what is written here
/// is what comes back — a convention, not something the type enforces.
/// Prefixed so the key stays this plugin's, as `ox_otel`'s `otel.` ones are.
///
/// Only the source travels. The run id is minted at completion instead, where
/// the request id is final.
const META_SOURCE: &str = "profiler.source";

/// Per-request profiling activation plugin.
///
/// Feature-gated behind `plugin-profiler`. Standalone — does not depend on
/// `ox_apm` or `ox_otel`.
pub struct ProfilerPlugin {
    enabled: bool,
    config: ProfilerConfig,
}

/// The writer for profile files, or `None` when this configuration writes
/// none. An empty `PROFILER_OUTPUT_FORMATS` is how disk output is turned off,
/// and a writer with nothing to write would still spend the disk rate limit
/// and list every run in `index.json`.
fn build_disk_writer(
    config: &ProfilerConfig,
    output_formats: &[storage::OutputFormat],
    metrics: &std::sync::Arc<storage::StorageMetrics>,
    index_lock: &std::sync::Arc<tokio::sync::Mutex<()>>,
) -> Option<storage::DiskWriter> {
    if config.output_dir.as_os_str().is_empty() || output_formats.is_empty() {
        return None;
    }
    let rate = config.disk_max_per_sec.max(1) as f64;
    Some(storage::DiskWriter::with_index_lock(
        config.output_dir.clone(),
        rate,
        rate, // capacity == burst budget
        std::sync::Arc::clone(metrics),
        std::sync::Arc::clone(index_lock),
    ))
}

impl Default for ProfilerPlugin {
    fn default() -> Self {
        Self::new()
    }
}

impl ProfilerPlugin {
    pub fn new() -> Self {
        Self {
            enabled: false,
            config: ProfilerConfig::default(),
        }
    }
}

/// Runs on the Tokio thread. Checks the trigger; if activated, publishes the
/// decision in two directions, because it is read in two places: the mode
/// forward to the worker, which reads it at RINIT, and which trigger matched
/// sideways to this plugin's own complete handler, which reads it after the
/// response is sent. Nothing about the trigger reaches RINIT.
struct ProfilerRequestHandler {
    config: ProfilerConfig,
}

impl PluginRequestHandler for ProfilerRequestHandler {
    fn handle(&self, view: &PluginRequestView, actions: &mut PluginRequestActions) {
        // `rand::rng()` is a TLS-backed handle — zero lock
        // contention across Tokio workers and no allocation. Each
        // worker gets its own auto-seeded generator on first use.
        let mut rng = rand::rng();
        if let Some(decision) = should_profile(view, &self.config, &mut rng) {
            tracing::debug!(
                plugin = "profiler",
                source = ?decision.source,
                request_id = view.request_id,
                "Profiling activated"
            );
            // Two channels, because they are read in two places. The mode is a
            // core concept the worker thread reads before RINIT; the source is
            // this plugin's own and is read back by its complete handler, so it
            // rides the request metadata that already carries the trace ids
            // across the same three events.
            actions.set_metadata(META_SOURCE, decision.source.as_wire());
            actions.set_profiling_mode(decision.mode);
        }
    }

    fn priority(&self) -> Priority {
        // After `trace_context` (-95) and before `ox_otel` (-80), which
        // replaces `request_id` outright when tracing is on. That gap is why
        // the run's name is minted at completion rather than here, and the
        // order is pinned by a test that puts a stand-in for that handler
        // behind this one:
        // `a_later_handler_still_gets_to_change_the_id_the_run_will_be_filed_under`
        // in tests/profiler_trigger_tests.rs.
        //
        // Nothing else constrains the number. `should_profile` reads only the
        // request itself (header, path) and the config, so it
        // depends on no other handler's output, and the one hard requirement
        // is that it run before the worker thread reads the mode.
        -85
    }
}

/// Runs on the Tokio thread. Builds a `RunMeta` from the view +
/// tree, populates the in-memory cache eagerly, and tokio::spawns
/// the disk write + HTTP push tasks so they run in parallel
/// without blocking the request flow.
///
/// Falls back to the previous log-and-drop behaviour when the
/// profiler is not enabled or the tree's mode != ProfileAll.
/// Admission bound for each backend's spawn fan-out. Picked so a
/// single backend stall (say, the push target down for 30 s while profiles
/// arrive at ~10/s) can't accumulate arbitrarily many in-flight
/// tasks each carrying an Arc<SpanTree> + rendered bytes. 64 is
/// generous enough that healthy backends never see backpressure
/// and small enough that a stall caps memory at tens of MB of
/// profile payloads rather than hundreds.
const DISK_SPAWN_LIMIT: usize = 64;
const HTTP_SPAWN_LIMIT: usize = 64;
/// Log rate-limit for saturation warnings: emit one warn! per N
/// drops so a backend outage doesn't spam the log at ingress rate.
const SATURATED_WARN_EVERY: u64 = 100;

struct ProfilerCompleteHandler(std::sync::Arc<RunDispatch>);

/// Where a finished run goes: counted, cached, written, pushed.
struct RunDispatch {
    storage: std::sync::Arc<storage::Storage>,
    output_formats: Vec<storage::OutputFormat>,
    disk_spawn_sem: std::sync::Arc<tokio::sync::Semaphore>,
    http_spawn_sem: std::sync::Arc<tokio::sync::Semaphore>,
}

impl PluginCompleteHandler for ProfilerCompleteHandler {
    fn handle(&self, view: &PluginCompleteView) {
        match view.span_tree() {
            Some(CompletedSpanTree::Ready(tree)) => {
                if tree.mode != ProfilingMode::ProfileAll {
                    return;
                }
                let meta = run_meta_for(view, &tree);
                self.0.dispatch(meta, tree);
            }
            // The response left before the script ended, and the run is the
            // whole script: it is stored once the script ends.
            Some(CompletedSpanTree::Late(late)) => {
                let seed = run_seed_for(view);
                let answered = std::time::Instant::now();
                let dispatch = std::sync::Arc::clone(&self.0);
                tokio::spawn(async move {
                    let Some(tree) = late.get().await else {
                        return;
                    };
                    if tree.mode != ProfilingMode::ProfileAll {
                        return;
                    }
                    let meta = seed.into_meta(&tree, answered.elapsed());
                    dispatch.dispatch(meta, tree);
                });
            }
            None => {}
        }
    }

    fn priority(&self) -> Priority {
        // Between apm (-70) and metrics-collection priority band.
        -65
    }
}

impl RunDispatch {
    fn dispatch(&self, meta: storage::RunMeta, tree: std::sync::Arc<crate::profiling::SpanTree>) {
        // Counter bumps before the fan-out so metrics reflect every
        // dispatched run regardless of disk/http success.
        self.storage.metrics.inc_runs(meta.source);
        self.storage.metrics.add_spans(tree.finished.len() as u64);
        if meta.truncated {
            self.storage.metrics.inc_truncated();
        }

        // Cache eagerly so internal routes can read the freshest
        // tree without waiting for the async disk write.
        self.storage
            .cache
            .put(meta.run_id.clone(), std::sync::Arc::clone(&tree));

        if let Some(disk) = self.storage.disk.clone() {
            // Admission gate: try_acquire_owned returns immediately.
            // On success the permit rides into the task; its Drop at
            // task end releases the slot. On failure the backend is
            // saturated and we shed load by dropping the run.
            match std::sync::Arc::clone(&self.disk_spawn_sem).try_acquire_owned() {
                Ok(permit) => {
                    let m = meta.clone();
                    let t = std::sync::Arc::clone(&tree);
                    let formats = self.output_formats.clone();
                    tokio::spawn(async move {
                        // `_permit` is intentionally unused — its Drop
                        // on task end releases the admission slot.
                        let _permit = permit;
                        disk.write_run(&m, &t, &formats).await;
                    });
                }
                Err(_) => {
                    let count = self.storage.metrics.inc_disk_saturated_drop();
                    if count.is_multiple_of(SATURATED_WARN_EVERY) {
                        tracing::warn!(
                            plugin = "profiler",
                            run_id = %meta.run_id,
                            drops = count,
                            limit = DISK_SPAWN_LIMIT,
                            "disk spawn admission saturated; dropping profile run"
                        );
                    }
                }
            }
        }

        if let Some(http) = self.storage.http.clone() {
            match std::sync::Arc::clone(&self.http_spawn_sem).try_acquire_owned() {
                Ok(permit) => {
                    let m = meta.clone();
                    let t = std::sync::Arc::clone(&tree);
                    tokio::spawn(async move {
                        let _permit = permit;
                        http.push(&m, &t).await;
                    });
                }
                Err(_) => {
                    let count = self.storage.metrics.inc_http_saturated_drop();
                    if count.is_multiple_of(SATURATED_WARN_EVERY) {
                        tracing::warn!(
                            plugin = "profiler",
                            run_id = %meta.run_id,
                            drops = count,
                            limit = HTTP_SPAWN_LIMIT,
                            "http spawn admission saturated; dropping profile push"
                        );
                    }
                }
            }
        }

        tracing::info!(
            plugin = "profiler",
            run_id = %meta.run_id,
            request_id = %meta.request_id,
            spans = tree.len(),
            "profile dispatched to storage"
        );
    }
}

fn now_ms() -> u64 {
    use std::time::{SystemTime, UNIX_EPOCH};
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_millis() as u64
}

/// Recover which trigger admitted this request from the request metadata.
///
/// An absent entry means this plugin's trigger did not admit it and something
/// else turned profiling on: PHP mid-request with `OxPHP\Profile\start()`, or
/// another plugin calling `set_profiling_mode`. Both land on `Sdk`, which is
/// what that variant names. An entry that does not name a variant is treated
/// the same way, rather than falling through to whichever variant happens to
/// be first.
fn source_from_metadata(view: &PluginCompleteView) -> ActivationSource {
    view.metadata(META_SOURCE)
        .and_then(ActivationSource::from_wire)
        .unwrap_or(ActivationSource::Sdk)
}

/// The stored run's metadata for a request whose tree came with its response.
fn run_meta_for(
    view: &PluginCompleteView,
    tree: &std::sync::Arc<crate::profiling::SpanTree>,
) -> storage::RunMeta {
    run_seed_for(view).into_meta(tree, std::time::Duration::ZERO)
}

/// Read what a stored run keeps of the completed request: its name and the
/// trigger that admitted it, besides the request's own fields.
///
/// The one place the two facts are decided, so that the handler and its tests
/// cannot drift apart: a test that reached them by repeating these calls would
/// keep passing while the handler derived them differently.
///
/// The name is minted here rather than at admission because `view.request_id`
/// is final only once every `RequestReceived` handler has run: under
/// `OTEL_ENABLED=true`, `ox_otel` replaces it with one derived from the trace
/// context, from a handler that runs after this plugin's. Minting once per
/// stored run also keeps one name shape on disk whatever turned profiling on.
fn run_seed_for(view: &PluginCompleteView) -> RunSeed {
    let source = source_from_metadata(view);
    let run_id = trigger::generate_run_id(view.request_id, &mut rand::rng());
    debug_assert!(
        storage::disk::run_id_is_safe(&run_id),
        "run id {run_id} names no file the disk writer accepts"
    );
    RunSeed::new(view, run_id, source)
}

/// What a stored run takes from the completed request, read while the view is
/// alive: a run whose response left before its script ended is stored only
/// once the script ends.
struct RunSeed {
    run_id: String,
    request_id: String,
    method: String,
    url: String,
    status: u16,
    duration: std::time::Duration,
    user_agent: Option<String>,
    client_ip: String,
    source: ActivationSource,
}

impl RunSeed {
    fn new(view: &PluginCompleteView, run_id: String, source: ActivationSource) -> Self {
        Self {
            run_id,
            request_id: view.request_id.to_string(),
            method: view.method.to_string(),
            url: view.path.to_string(),
            status: view.status,
            duration: view.duration,
            user_agent: view.user_agent().map(std::borrow::Cow::into_owned),
            client_ip: view.remote_addr.ip().to_string(),
            source,
        }
    }

    /// `after_response` is how long the script ran past a response that left
    /// before it ended; the run's duration is the script's.
    fn into_meta(
        self,
        tree: &std::sync::Arc<crate::profiling::SpanTree>,
        after_response: std::time::Duration,
    ) -> storage::RunMeta {
        let trace_id = if tree.trace_id.is_empty() {
            None
        } else {
            Some(tree.trace_id.to_string())
        };
        let span_count = tree.finished.len() as u32;
        let event_count: u32 = tree.finished.iter().map(|s| s.events.len() as u32).sum();
        let error_count = tree
            .finished
            .iter()
            .filter(|s| s.status_code == 2)
            .count()
            .min(u16::MAX as usize) as u16;
        let leaked_count = tree
            .finished
            .iter()
            .filter(|s| s.leaked)
            .count()
            .min(u16::MAX as usize) as u16;

        storage::RunMeta {
            run_id: self.run_id,
            request_id: self.request_id,
            trace_id,
            timestamp_ms: now_ms(),
            duration_ms: (self.duration + after_response)
                .as_millis()
                .min(u32::MAX as u128) as u32,
            method: self.method,
            url: self.url,
            status: self.status,
            user_agent: self.user_agent,
            client_ip: Some(self.client_ip),
            source: self.source,
            span_count,
            event_count,
            error_count,
            leaked_count,
            truncated: tree.truncated,
            depth_dropped: tree.depth_dropped,
            oxphp_version: env!("CARGO_PKG_VERSION").into(),
            formats: vec![],
        }
    }
}

#[cfg(test)]
fn build_run_meta(
    view: &PluginCompleteView,
    tree: &std::sync::Arc<crate::profiling::SpanTree>,
    run_id: &str,
    source: ActivationSource,
) -> storage::RunMeta {
    RunSeed::new(view, run_id.to_string(), source).into_meta(tree, std::time::Duration::ZERO)
}

impl Plugin for ProfilerPlugin {
    fn name(&self) -> &'static str {
        "profiler"
    }

    fn version(&self) -> &'static str {
        "0.1.0"
    }

    fn dependencies(&self) -> PluginDeps {
        PluginDeps::default()
    }

    fn init(&mut self, ctx: &mut PluginContext) -> Result<(), PluginError> {
        self.config = ProfilerConfig::from_ctx(ctx)?;
        self.enabled = self.config.enabled;

        // Register the OxPHP\Profile\* PHP SDK unconditionally, so PHP code can
        // call it whether or not the profiler is enabled: while it is disabled,
        // start() does nothing and the rest find no profile to act on.
        php_sdk::register_functions(ctx, self.enabled)?;

        // ── Test-only decorator (feature `decorator-test`) ──
        // Registered before the enabled-guard so it is independent of profiler
        // config: a repeatable, ALL-target decorator whose per-occurrence label
        // is drained back to PHP via `OxPHP\Test\decorator_labels`, letting the
        // integration suite verify per-(name, scope) attribute resolution.
        // Never compiled into shipped images.
        #[cfg(feature = "decorator-test")]
        {
            use crate::plugin::builders::attribute::{
                ATTR_TARGET_CLASS, ATTR_TARGET_FUNCTION, ATTR_TARGET_METHOD,
            };
            use crate::plugin::types::PhpType;

            ctx.register_attribute("OxPHP\\Test\\Mark")
                .target(ATTR_TARGET_FUNCTION | ATTR_TARGET_METHOD | ATTR_TARGET_CLASS)
                .repeatable()
                .optional_param(
                    "label",
                    PhpType::Nullable(Box::new(PhpType::String)),
                    crate::plugin::types::PhpValue::Null,
                )
                .build()?;
            ctx.register_decorator(crate::profiling::decorators::TestMarkDecorator { label: None });
            ctx.function("OxPHP\\Test\\decorator_labels")
                .returns(PhpType::String)
                .handler(|call: &mut crate::bridge::call::NativeCall| {
                    let labels = crate::profiling::decorators::drain_test_decorator_labels();
                    call.ret_str(&labels);
                    Ok(())
                })?;
            ctx.function("OxPHP\\Test\\decorator_outcomes")
                .returns(PhpType::String)
                .handler(|call: &mut crate::bridge::call::NativeCall| {
                    let outcomes = crate::profiling::decorators::drain_test_decorator_outcomes();
                    call.ret_str(&outcomes);
                    Ok(())
                })?;
        }

        if !self.enabled {
            tracing::info!(
                plugin = "profiler",
                "Profiler plugin disabled (PROFILER_ENABLED != true)"
            );
            ctx.expose_config("enabled", false);
            return Ok(());
        }

        ctx.expose_config("enabled", true);
        ctx.expose_config("sample_rate", self.config.sample_rate);
        ctx.expose_config("auth_token_configured", self.config.auth_token.is_some());
        ctx.expose_config("exclude_paths", self.config.exclude_patterns.clone());

        // The observer is registered as PHP starts, after this, and only when
        // the plugin is on by its own reading of PROFILER_ENABLED.
        #[cfg(feature = "php")]
        // SAFETY: a plain value setter, called at init on the startup thread.
        unsafe {
            crate::php::bindings::oxphp_bridge_set_profiler_enabled(true);
        }

        // Apply the per-request span cap to the C observer. Runs
        // only when the profiler is enabled — otherwise no spans are
        // ever captured and the cap is moot. 0 → unlimited (mapped
        // to UINT32_MAX inside the bridge).
        #[cfg(feature = "php")]
        // SAFETY: plain value setters on the bridge's process-wide profiler
        // settings, called at init before any worker thread records a span.
        unsafe {
            crate::php::bindings::oxphp_bridge_set_profiler_max_spans(self.config.max_spans);
            crate::php::bindings::oxphp_bridge_set_profiler_capture(
                u8::from(self.config.capture_mem),
                u8::from(self.config.capture_cpu),
            );
        }

        // Apply the span-depth cap to the Rust aggregator. Unlike
        // max_spans it is not a bound on the observer's work: the
        // engine hook still fires for deeper frames and the events
        // still reach `apply_events`, which drops them before they
        // enter the tree. Set here rather than per request so the
        // aggregator reads a value that never changes under it.
        crate::profiling::set_max_span_depth(self.config.max_depth);

        ctx.on_request(ProfilerRequestHandler {
            config: self.config.clone(),
        });

        // Build the storage handle (cache always; disk + http
        // optional) and wire the complete handler to it.
        // Retention background task runs only when disk is enabled.
        let (output_formats, unknown_formats) =
            storage::disk::parse_output_formats(&self.config.output_formats);
        for name in &unknown_formats {
            tracing::warn!(
                plugin = "profiler",
                format = %name,
                "PROFILER_OUTPUT_FORMATS names an unknown format; skipped"
            );
        }
        if !unknown_formats.is_empty() && unknown_formats.len() == self.config.output_formats.len()
        {
            tracing::warn!(
                plugin = "profiler",
                "PROFILER_OUTPUT_FORMATS names no known format; writing xhprof and collapsed"
            );
        }

        let metrics = storage::StorageMetrics::new();

        // One lock shared by the DiskWriter append path and the
        // retention sweep so the two are totally ordered on index.json.
        let index_lock = std::sync::Arc::new(tokio::sync::Mutex::new(()));

        let disk = build_disk_writer(&self.config, &output_formats, &metrics, &index_lock);

        let http = self.config.export_url.as_ref().and_then(|url| {
            let format = storage::OutputFormat::from_str_opt(&self.config.export_format)
                .unwrap_or_else(|| {
                    tracing::warn!(
                        plugin = "profiler",
                        format = %self.config.export_format,
                        "PROFILER_EXPORT_FORMAT names an unknown format; using xhprof"
                    );
                    storage::OutputFormat::Xhprof
                });
            let token = self
                .config
                .export_auth_token
                .as_ref()
                .map(|t| t.to_string());
            match storage::HttpPusher::new(
                url.to_string(),
                format,
                token,
                std::sync::Arc::clone(&metrics),
            ) {
                Ok(p) => Some(p),
                Err(e) => {
                    tracing::error!(
                        plugin = "profiler",
                        error = %e,
                        "failed to build reqwest client; HTTP push disabled"
                    );
                    None
                }
            }
        });

        let storage = std::sync::Arc::new(storage::Storage {
            cache: std::sync::Arc::new(storage::ProfileCache::new(
                self.config.retention_count as usize,
            )),
            disk: disk.map(std::sync::Arc::new),
            http: http.map(std::sync::Arc::new),
            metrics,
        });

        if storage.disk.is_some() {
            storage::retention::spawn(
                self.config.output_dir.clone(),
                self.config.retention_count as usize,
                std::sync::Arc::clone(&index_lock),
            );
        }

        let config_view = serde_json::json!({
            "enabled": true,
            "auth_token_configured": self.config.auth_token.is_some(),
            "sample_rate": self.config.sample_rate,
            "max_spans": self.config.max_spans,
            "max_depth": self.config.max_depth,
            "capture_mem": self.config.capture_mem,
            "capture_cpu": self.config.capture_cpu,
            "output_dir": self.config.output_dir.display().to_string(),
            "output_formats": self.config.output_formats.clone(),
            "disk_max_per_sec": self.config.disk_max_per_sec,
            "retention_count": self.config.retention_count,
            "export_url_configured": self.config.export_url.is_some(),
            "export_format": self.config.export_format.clone(),
        });

        routes::register(
            ctx,
            std::sync::Arc::clone(&storage),
            self.config.auth_token.clone(),
            config_view,
        );

        // Register the Prometheus collector so `/metrics` includes the
        // `oxphp_profiler_*` counters + the `in_memory_runs` gauge
        // (read live from the cache at collection time).
        let storage_for_metrics = std::sync::Arc::clone(&storage);
        ctx.register_metrics(move |out: &mut String| {
            let in_memory = storage_for_metrics.cache.len() as u64;
            storage_for_metrics.metrics.collect(out, in_memory);
        });

        ctx.on_complete(ProfilerCompleteHandler(std::sync::Arc::new(RunDispatch {
            storage,
            output_formats,
            disk_spawn_sem: std::sync::Arc::new(tokio::sync::Semaphore::new(DISK_SPAWN_LIMIT)),
            http_spawn_sem: std::sync::Arc::new(tokio::sync::Semaphore::new(HTTP_SPAWN_LIMIT)),
        })));

        // Decorator attributes; they act on spans that already exist.
        {
            use crate::plugin::builders::attribute::{ATTR_TARGET_FUNCTION, ATTR_TARGET_METHOD};
            use crate::plugin::types::{PhpType, PhpValue};

            ctx.register_attribute("OxPHP\\Profile\\Mark")
                .target(ATTR_TARGET_FUNCTION | ATTR_TARGET_METHOD)
                .optional_param(
                    "label",
                    PhpType::Nullable(Box::new(PhpType::String)),
                    PhpValue::Null,
                )
                .build()?;

            ctx.register_attribute("OxPHP\\Profile\\SlowThreshold")
                .target(ATTR_TARGET_FUNCTION | ATTR_TARGET_METHOD)
                .param("ms", PhpType::Int)
                .build()?;

            ctx.register_attribute("OxPHP\\Profile\\MemoryThreshold")
                .target(ATTR_TARGET_FUNCTION | ATTR_TARGET_METHOD)
                .param("kb", PhpType::Int)
                .build()?;
        }
        ctx.register_decorator(crate::profiling::decorators::MarkDecorator { label: None });
        ctx.register_decorator(crate::profiling::decorators::SlowThresholdDecorator { ms: 100 });
        ctx.register_decorator(crate::profiling::decorators::MemoryThresholdDecorator { kb: 64 });

        if self.config.auth_token.is_none() {
            tracing::warn!(
                plugin = "profiler",
                "PROFILER_AUTH_TOKEN not set — any non-empty token will activate profiling \
                 (OK for dev, DANGER in prod)"
            );
        }

        tracing::info!(
            plugin = "profiler",
            sample_rate = self.config.sample_rate,
            max_spans = self.config.max_spans,
            max_depth = self.config.max_depth,
            auth_token_configured = self.config.auth_token.is_some(),
            export_url_configured = self.config.export_url.is_some(),
            output_formats = ?self.config.output_formats,
            "Profiler plugin initialized"
        );

        Ok(())
    }

    fn shutdown(&mut self) {
        if !self.enabled {
            return;
        }
        tracing::info!(plugin = "profiler", "Profiler plugin shutdown complete");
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
    use crate::plugin::handler::PluginCompleteView;
    use crate::plugin::handler::{PluginInternalHandler, PluginMetricsCollector};
    use crate::plugin::php::PluginNativeFunctionDef;
    use std::collections::HashMap;

    fn try_init_profiler_plugin(
        plugin: &mut ProfilerPlugin,
    ) -> Result<HashMap<String, serde_json::Value>, crate::plugin::PluginError> {
        let mut dispatcher = EventDispatcher::new();
        let mut services: HashMap<String, Box<dyn std::any::Any + Send + Sync>> = HashMap::new();
        let mut config_values = HashMap::new();
        let mut metrics_collectors: Vec<Box<dyn PluginMetricsCollector>> = Vec::new();
        let mut internal_routes: HashMap<String, Box<dyn PluginInternalHandler>> = HashMap::new();
        let mut internal_route_prefixes: Vec<(String, Box<dyn PluginInternalHandler>)> = Vec::new();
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
            "profiler".into(),
            "__oxp_profiler_".into(),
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
        let result = plugin.init(&mut ctx);
        drop(ctx);
        result.map(|()| config_values)
    }

    fn init_profiler_plugin(plugin: &mut ProfilerPlugin) -> HashMap<String, serde_json::Value> {
        try_init_profiler_plugin(plugin).unwrap()
    }

    /// Env vars whose stray presence could perturb a hermetic `init`.
    /// `PROFILER_ENABLED` makes `ProfilerConfig::from_ctx` *reject* a bad value;
    /// `PROFILER_EXPORT_URL` / `PROFILER_EXPORT_FORMAT` do not abort but decide
    /// whether and what the plugin pushes. All are restored on exit so a value
    /// leaked from another test or the host environment can't affect an
    /// unrelated `init`.
    const BOOL_VARS: &[&str] = &[
        "PROFILER_ENABLED",
        "PROFILER_CAPTURE_MEM",
        "PROFILER_CAPTURE_CPU",
        "PROFILER_EXPORT_URL",
        "PROFILER_EXPORT_FORMAT",
    ];

    /// Run `f` with the given env-var overrides applied, serialized by the
    /// crate-wide env-test harness (`cargo test` runs tests in parallel, and
    /// the strict bool parser rejects garbage values — without the lock a
    /// test that *sets* a bad value would make every other concurrent
    /// `init_profiler_plugin` panic on `unwrap()`). All [`BOOL_VARS`] that
    /// aren't explicitly listed in `overrides` are cleared, so a leaked value
    /// from another test or the host environment cannot bleed in.
    fn with_env<F, R>(overrides: &[(&str, &str)], f: F) -> R
    where
        F: FnOnce() -> R,
    {
        let vars: Vec<(&str, Option<&str>)> = BOOL_VARS
            .iter()
            .map(|k| (*k, None))
            .chain(overrides.iter().map(|(k, v)| (*k, Some(*v))))
            .collect();
        crate::config::test_env::with_env(&vars, f)
    }

    /// `PROFILER_MAX_DEPTH` has to reach the span aggregator, not just
    /// the config page and the startup log. Without this the cap could
    /// be parsed, reported and never installed — which is exactly the
    /// state this test was written against — and every test of the cap
    /// itself would still be green, because they set the static
    /// directly.
    #[test]
    fn init_installs_max_depth_on_the_aggregator() {
        with_env(
            &[("PROFILER_ENABLED", "true"), ("PROFILER_MAX_DEPTH", "7")],
            || {
                crate::profiling::set_max_span_depth(0);
                let mut plugin = ProfilerPlugin::new();
                let _config = init_profiler_plugin(&mut plugin);
                let installed = crate::profiling::max_span_depth();
                crate::profiling::set_max_span_depth(0);
                assert_eq!(installed, 7);
            },
        );
    }

    #[test]
    fn an_empty_format_list_builds_no_disk_writer() {
        let metrics = storage::StorageMetrics::new();
        let index_lock = std::sync::Arc::new(tokio::sync::Mutex::new(()));
        let writer = build_disk_writer(&ProfilerConfig::default(), &[], &metrics, &index_lock);
        assert!(writer.is_none());
    }

    #[test]
    fn a_selected_format_builds_a_disk_writer() {
        let metrics = storage::StorageMetrics::new();
        let index_lock = std::sync::Arc::new(tokio::sync::Mutex::new(()));
        let formats = [storage::OutputFormat::Collapsed];
        let writer = build_disk_writer(&ProfilerConfig::default(), &formats, &metrics, &index_lock);
        assert!(writer.is_some());
    }

    /// Unset means unbounded. The knob was inert for its whole life,
    /// so a deployment that never set it must keep the profiles it
    /// has always had.
    #[test]
    fn init_defaults_to_no_cap() {
        with_env(&[("PROFILER_ENABLED", "true")], || {
            crate::profiling::set_max_span_depth(9);
            let mut plugin = ProfilerPlugin::new();
            let _ = init_profiler_plugin(&mut plugin);
            let installed = crate::profiling::max_span_depth();
            crate::profiling::set_max_span_depth(0);
            assert_eq!(installed, 0);
            assert_eq!(plugin.config.max_depth, 0);
        });
    }

    /// A cap the observer cannot reach must not be installed as written:
    /// it records no call past its open-call limit, so the config view and
    /// the startup log would report a depth no run is cut at.
    #[test]
    fn init_clamps_max_depth_to_what_the_observer_can_track() {
        with_env(
            &[("PROFILER_ENABLED", "true"), ("PROFILER_MAX_DEPTH", "1000")],
            || {
                crate::profiling::set_max_span_depth(0);
                let mut plugin = ProfilerPlugin::new();
                let _ = init_profiler_plugin(&mut plugin);
                let installed = crate::profiling::max_span_depth();
                crate::profiling::set_max_span_depth(0);
                let limit = crate::profiling::flush::OBSERVER_OPEN_FRAMES_MAX;
                assert_eq!(installed, limit);
                assert_eq!(
                    plugin.config.max_depth, limit,
                    "the config view and the startup log report the cap in force, \
                     not the one that was asked for"
                );
            },
        );
    }

    /// A disabled profiler never records a span, so it must not leave a
    /// cap behind for whatever else shares the aggregator.
    #[test]
    fn init_leaves_max_depth_alone_when_disabled() {
        with_env(&[("PROFILER_ENABLED", "false")], || {
            // Pre-set to something the disabled plugin would have to
            // overwrite to fail this: starting from 0 the assertion
            // would hold whether init left the value alone or wrote
            // its own 0 over it.
            crate::profiling::set_max_span_depth(9);
            let mut plugin = ProfilerPlugin::new();
            let _config = init_profiler_plugin(&mut plugin);
            let installed = crate::profiling::max_span_depth();
            crate::profiling::set_max_span_depth(0);
            assert_eq!(installed, 9);
        });
    }

    /// Collects what the formatter writes, so a test can read the log lines
    /// an `init` produced.
    #[derive(Clone, Default)]
    struct Captured(std::sync::Arc<std::sync::Mutex<Vec<u8>>>);

    impl std::io::Write for Captured {
        fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
            self.0.lock().unwrap().extend_from_slice(buf);
            Ok(buf.len())
        }

        fn flush(&mut self) -> std::io::Result<()> {
            Ok(())
        }
    }

    impl<'a> tracing_subscriber::fmt::MakeWriter<'a> for Captured {
        type Writer = Captured;

        fn make_writer(&'a self) -> Self::Writer {
            self.clone()
        }
    }

    fn logged_by<F: FnOnce()>(f: F) -> String {
        let captured = Captured::default();
        let subscriber = tracing_subscriber::fmt()
            .with_writer(captured.clone())
            .with_ansi(false)
            .finish();
        tracing::subscriber::with_default(subscriber, f);
        let out = captured.0.lock().unwrap().clone();
        String::from_utf8(out).unwrap()
    }

    /// The clamp warning names the depth the aggregator runs with, and a
    /// disabled plugin installs none: the warning is written only when the
    /// plugin is on.
    #[test]
    fn clamp_warning_is_written_only_when_the_cap_is_installed() {
        for (enabled, expect_warning) in [("true", true), ("false", false)] {
            let logged = with_env(
                &[
                    ("PROFILER_ENABLED", enabled),
                    ("PROFILER_MAX_DEPTH", "100000"),
                ],
                || {
                    let saved = crate::profiling::max_span_depth();
                    let logged = logged_by(|| {
                        let mut plugin = ProfilerPlugin::new();
                        let _ = init_profiler_plugin(&mut plugin);
                    });
                    crate::profiling::set_max_span_depth(saved);
                    logged
                },
            );
            assert_eq!(
                logged.contains("PROFILER_MAX_DEPTH is above"),
                expect_warning,
                "PROFILER_ENABLED={enabled}: {logged}"
            );
        }
    }

    /// The config view reports the cap that would be in force, whether or not
    /// the plugin is on.
    #[test]
    fn max_depth_is_clamped_in_the_config_when_disabled_too() {
        with_env(
            &[
                ("PROFILER_ENABLED", "false"),
                ("PROFILER_MAX_DEPTH", "100000"),
            ],
            || {
                let mut plugin = ProfilerPlugin::new();
                let _ = init_profiler_plugin(&mut plugin);
                assert_eq!(
                    plugin.config.max_depth,
                    crate::profiling::flush::OBSERVER_OPEN_FRAMES_MAX
                );
            },
        );
    }

    /// A typo in a capture switch is refused at startup like every other
    /// boolean the plugin reads, rather than read as "off".
    #[test]
    fn capture_switches_refuse_a_value_that_is_not_a_boolean() {
        for var in ["PROFILER_CAPTURE_MEM", "PROFILER_CAPTURE_CPU"] {
            let result = with_env(&[(var, "yse")], || {
                let mut plugin = ProfilerPlugin::new();
                try_init_profiler_plugin(&mut plugin).map(|_| ())
            });
            assert!(result.is_err(), "{var}=yse must refuse to start");
        }
    }

    #[test]
    fn test_profiler_plugin_disabled_by_default() {
        with_env(&[], || {
            let mut plugin = ProfilerPlugin::new();
            let config = init_profiler_plugin(&mut plugin);
            assert_eq!(plugin.name(), "profiler");
            assert_eq!(plugin.version(), "0.1.0");
            assert!(!plugin.enabled);
            assert_eq!(config.get("enabled"), Some(&serde_json::json!(false)));
            assert_eq!(plugin.health(), PluginHealth::Ok);
        });
    }

    #[test]
    fn test_profiler_plugin_has_no_required_dependencies() {
        let plugin = ProfilerPlugin::new();
        let deps = plugin.dependencies();
        assert!(deps.required.is_empty());
        assert!(deps.optional.is_empty());
        assert!(deps.services.is_empty());
    }

    #[test]
    fn test_profiler_plugin_shutdown_disabled() {
        let mut plugin = ProfilerPlugin::new();
        plugin.shutdown();
    }

    #[test]
    fn run_meta_reports_the_trees_truncation() {
        use crate::profiling::{ProfilingMode, SpanTree};
        use std::sync::Arc;

        let addr: std::net::SocketAddr = "127.0.0.1:8080".parse().unwrap();

        for (truncated, depth_dropped) in [(false, 0), (true, 7)] {
            let tree = Arc::new(SpanTree {
                finished: vec![],
                trace_id: "aaaaaaaaaaaaaaaabbbbbbbbbbbbbbbb".into(),
                root_span_id: "2222222222222222".into(),
                mode: ProfilingMode::ProfileAll,
                truncated,
                depth_dropped,
            });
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

            let meta = build_run_meta(&view, &tree, "req-1", ActivationSource::Header);
            assert_eq!(
                meta.truncated, truncated,
                "run meta must mirror the tree's truncated flag"
            );
            assert_eq!(meta.depth_dropped, depth_dropped);
        }
    }

    // ── build_run_meta: what the trigger decided reaches the stored run ──

    fn empty_tree() -> std::sync::Arc<crate::profiling::SpanTree> {
        std::sync::Arc::new(crate::profiling::SpanTree {
            finished: Vec::new(),
            trace_id: "".into(),
            root_span_id: "".into(),
            mode: ProfilingMode::ProfileAll,
            truncated: false,
            depth_dropped: 0,
        })
    }

    fn meta_from(metadata: &[crate::events::MetadataEntry]) -> storage::RunMeta {
        meta_from_request(metadata, None)
    }

    fn meta_from_request(
        metadata: &[crate::events::MetadataEntry],
        user_agent: Option<&http::HeaderValue>,
    ) -> storage::RunMeta {
        let tree = empty_tree();
        let view = PluginCompleteView::new(
            "6aad6572c21c00000014",
            "GET",
            "/checkout",
            200,
            std::time::Duration::from_millis(3),
            "127.0.0.1:0".parse().unwrap(),
            0,
            0,
            metadata,
            &[],
            Some(&tree),
            None,
            None,
            None,
            user_agent,
        );
        // The function the complete handler calls, not a copy of its body:
        // a copy would keep these tests green while the handler changed.
        run_meta_for(&view, &tree)
    }

    #[test]
    fn run_meta_takes_the_source_the_trigger_recorded() {
        for (wire, expected) in [
            ("header", ActivationSource::Header),
            ("sample", ActivationSource::SampleRate),
        ] {
            let metadata = vec![(META_SOURCE.into(), wire.into())];
            let meta = meta_from(&metadata);
            assert_eq!(meta.source, expected, "source for {wire}");
            // Two fields, two facts: the request id in full, and a run id of
            // the documented shape minted from it.
            assert_eq!(meta.request_id, "6aad6572c21c00000014");
            assert_eq!(meta.run_id.split('-').nth(1), Some("00000014"));
        }
    }

    #[test]
    fn run_meta_without_a_decision_is_an_sdk_run_with_a_minted_id() {
        // No trigger ran, so nothing was recorded — this is `Profile\start()`.
        let meta = meta_from(&[]);
        assert_eq!(meta.source, ActivationSource::Sdk);
        assert_ne!(
            meta.run_id, meta.request_id,
            "a minted id must not be the request id under a second name"
        );
        let parts: Vec<&str> = meta.run_id.split('-').collect();
        assert_eq!(
            parts.len(),
            3,
            "run_id {} is not the documented shape",
            meta.run_id
        );
        assert_eq!(
            parts[1], "00000014",
            "run_id should embed this request's id"
        );
        assert!(storage::disk::run_id_is_safe(&meta.run_id));
    }

    /// Every stored run records the client that made the request — the one a
    /// trigger admitted and, with nothing recorded by a trigger, the one that
    /// turned profiling on for itself.
    #[test]
    fn run_meta_records_the_user_agent() {
        let ua = http::HeaderValue::from_static("test-bot/1.0");
        let header: [crate::events::MetadataEntry; 1] = [(META_SOURCE.into(), "header".into())];
        for metadata in [&header[..], &[]] {
            let meta = meta_from_request(metadata, Some(&ua));
            assert_eq!(
                meta.user_agent.as_deref(),
                Some("test-bot/1.0"),
                "{:?} run",
                meta.source
            );
        }
        assert_eq!(meta_from_request(&[], None).user_agent, None);
    }

    #[test]
    fn an_unreadable_source_entry_does_not_masquerade_as_a_trigger() {
        // Only the entry the request handler writes is trusted. One that does
        // not name a source falls back to the same place a missing one does,
        // rather than to the first variant.
        let metadata = vec![(META_SOURCE.into(), "Header".into())];
        assert_eq!(meta_from(&metadata).source, ActivationSource::Sdk);
    }
}
