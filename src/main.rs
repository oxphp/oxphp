#[global_allocator]
static GLOBAL: mimalloc::MiMalloc = mimalloc::MiMalloc;

mod logging;
mod privdrop;
mod startup_identity;

use std::io::Write;
use std::path::Path;
use std::process::ExitCode;
use std::sync::atomic::AtomicBool;
use std::sync::Arc;
use std::sync::OnceLock;
use tokio::net::TcpListener;
use tokio::runtime::Handle;
use tokio::signal;
use tokio::sync::Semaphore;
use tracing_appender::non_blocking::WorkerGuard;

/// Process-global Tokio runtime handle for async promise await operations.
/// Set once in async_main(), read by PHP worker threads for block_on().
pub static TOKIO_HANDLE: OnceLock<Handle> = OnceLock::new();

use oxphp::cli;
use oxphp::config;
use oxphp::events::EventDispatcher;
use oxphp::executor;
use oxphp::handlers;
use oxphp::metrics::Metrics;
use oxphp::plugin::PluginManager;
use oxphp::server;
use oxphp::types;

/// Why the server did not start, and the names its log line goes by.
struct StartupError {
    event: &'static str,
    message: &'static str,
    error: types::BoxError,
}

impl<E: Into<types::BoxError>> From<E> for StartupError {
    fn from(error: E) -> Self {
        Self {
            event: "startup_failed",
            message: "startup failed",
            error: error.into(),
        }
    }
}

fn main() -> ExitCode {
    // Before anything else: an extension or a preload script can abort while PHP
    // starts, and the server installs its crash handlers only after that.
    install_abort_exit_code();

    // Handle CLI flags before any expensive startup (plugin init, PHP MINIT,
    // Tokio runtime). Terminal commands (--help, --version, `config --check`,
    // bad args) exit directly from inside dispatch() with plain-text UX output.
    // The returned role selects what `main` does next: `serve` falls through to
    // the HTTP startup below; `run` executes a single PHP script under CLI
    // semantics and exits with the script's code — entirely separate from the
    // HTTP path (no JSON logging on stdout, no listener).
    let serve_opts = match cli::dispatch() {
        cli::Role::Serve(opts) => opts,
        cli::Role::Run(opts) => {
            // Drop privileges before MINIT / script execution. The one-shot path
            // is single-threaded and binds no socket, so the drop is simpler than
            // serve's. Logging is not initialised — the run role uses plain stderr
            // UX, not JSON logs — so a warning comes back as text.
            match privdrop::apply_drop(&opts.user) {
                // A direct child of a `run` does not warn: a library that starts
                // PHP_BINARY can take any stderr output for a failure, as
                // PHPUnit's process isolation does (11.5).
                Ok(Some(warning)) if !cli::is_run_child() => eprintln!("oxphp: {warning}"),
                Ok(_) => {}
                Err(e) => {
                    eprintln!("oxphp: {e}");
                    std::process::exit(1);
                }
            }
            std::process::exit(oxphp::frontend::run_cli(opts))
        }
    };

    // Log lines are written by a thread of their own, and only dropping the
    // guard waits for it. So from here on errors are returned to this function:
    // `process::exit` would discard the lines not written yet.
    let mut log_guard = match logging::init() {
        Ok(guard) => Some(guard),
        Err(error) => {
            print_startup_error(&error);
            return ExitCode::FAILURE;
        }
    };

    if let Err(StartupError {
        event,
        message,
        error,
    }) = serve(serve_opts, &mut log_guard)
    {
        tracing::error!(event, %error, "{message}");
        // At any log level: with the log off this is all the operator gets.
        print_startup_error(&error);
        return ExitCode::FAILURE;
    }
    ExitCode::SUCCESS
}

/// Not `eprintln!`, which panics when stderr is a closed pipe: the exit code
/// would be the panic's.
fn print_startup_error(error: &types::BoxError) {
    let _ = writeln!(std::io::stderr(), "oxphp: {error}");
}

/// Run the HTTP server until it stops. Every error is one of startup: once the
/// server accepts connections, nothing here returns one.
///
/// `log_guard` is taken only where the process ends without returning.
fn serve(
    serve_opts: cli::ServeOptions,
    log_guard: &mut Option<WorkerGuard>,
) -> Result<(), StartupError> {
    let mut config = Arc::new(config::Config::from_env().map_err(|error| StartupError {
        message: "config error",
        ..error.into()
    })?);

    // A container held back only by a cgroup weight, or by a sandbox enforcing
    // its plan from outside, sizes these defaults from every CPU visible to it.
    // The pool's own startup line shows only the result; `cpu_source = "host"`
    // is what tells that case apart.
    tracing::info!(
        cpus = config.cpu.cpus,
        cpu_source = config.cpu.source.as_str(),
        host_cpus = config.cpu.online,
        php_workers = %config.php_workers_display(),
        tokio_workers = %config.tokio_workers_display(),
        "CPU count for default sizing"
    );

    // ── Bind + privilege drop, while still single-threaded ──
    // Bind every listener now, before spawning anything (supervisor, executor
    // workers, Tokio runtime, async pool), so a privileged port (:80/:443) can
    // be bound under the starting user's privileges and the process can then
    // drop to a non-root user. The sockets are non-blocking std sockets that
    // the Tokio runtime re-attaches via `from_std` once it is built. With only
    // the main thread (plus the logging writer) alive, the drop sidesteps the
    // cross-thread `setuid` broadcast. `serve --user` requires starting as
    // root; the drop is irreversible and happens before any request-handling
    // thread exists, so after a drop nothing in the request path runs as root.
    let http_listener = oxphp::server::listen::bind_listener(&config.server.listen_addr)
        .map_err(|e| format!("failed to bind {}: {e}", config.server.listen_addr))?;

    let internal_listener = match &config.internal_addr {
        Some(addr) => {
            let listener = oxphp::server::listen::bind_listener(addr)
                .map_err(|e| format!("failed to bind internal address {addr}: {e}"))?;
            Some(listener)
        }
        None => None,
    };

    // Warn when the internal server is reachable off-host without an allow-list.
    // The warning is private-aware and suppressed once INTERNAL_ALLOW_IPS is set,
    // so it signals real exposure instead of firing for every deployment.
    if let Some(listener) = &internal_listener {
        if config.internal_allow_ips.is_none() {
            let bound = listener.local_addr()?;
            match config::classify_bind_exposure(bound.ip()) {
                config::BindExposure::Loopback => {}
                config::BindExposure::Private => tracing::info!(
                    addr = %bound,
                    "Internal server bound to a private address; set INTERNAL_ALLOW_IPS to restrict which hosts may reach /metrics and /config"
                ),
                config::BindExposure::Exposed => tracing::warn!(
                    addr = %bound,
                    "Internal server is reachable off-host with no INTERNAL_ALLOW_IPS set — /metrics and /config are exposed; set INTERNAL_ALLOW_IPS or bind a loopback address"
                ),
            }
        }
    }

    let unlogged = privdrop::apply_drop(&serve_opts.drop_to).map_err(|error| StartupError {
        event: "privilege_drop_failed",
        message: "privilege drop failed",
        error,
    })?;
    if let Some(warning) = unlogged {
        eprintln!("WARN {warning}");
    }

    // Report effective uid/gid + supplementary groups AFTER any privilege drop,
    // so the log reflects the post-drop identity and the "running as root"
    // warning stays silent once we have dropped.
    startup_identity::log_startup_identity();

    // Probed as the identity that will create the spool files, so after the
    // drop. Not fatal: a server whose responses all fit in memory never
    // touches the directory.
    let spool = oxphp::php::response_spool::configure(
        config.response_buffer_bytes,
        config.response_spool_max_bytes,
    );
    if let Err(error) = oxphp::php::response_spool::probe_dir(spool) {
        tracing::warn!(
            dir = %spool.dir.display(),
            %error,
            buffer_bytes = spool.buffer_bytes,
            "response spool directory is not writable: every response holding more than \
             RESPONSE_BUFFER_BYTES before it is sent (a stream: before its first flush) \
             will be answered with 503. Point TMPDIR at a writable directory"
        );
    }

    // Create metrics early — needed by executor for worker metrics. Sized
    // by `max_worker_count()` rather than the initial pool size: dynamic-mode
    // scale-ups and traditional-mode respawns hand out IDs up to this limit
    // (see executor::sapi::pool — IDs are recycled within the same range so
    // they never exceed it), and the supervisor's per-slot observe_* helpers
    // need a slot for every possible live worker.
    let metrics = Arc::new(Metrics::new_with_workers(
        config.worker_mode.max_worker_count(),
    ));

    // Initialize plugins BEFORE PHP startup so MINIT can register plugin
    // functions with Zend (OPcache needs them at compile time).
    let mut dispatcher = EventDispatcher::new();
    let mut plugin_manager = PluginManager::new();
    oxphp::plugins::add_serve_plugins(&mut plugin_manager);
    plugin_manager.init_all(&mut dispatcher)?;

    // A plugin that turned trace context on during init (OTel) decides
    // whether each request is sampled.
    if plugin_manager.trace_sampler().is_some() && !config.trace_context {
        Arc::get_mut(&mut config)
            .expect("config Arc not yet shared")
            .trace_context = true;
    }

    #[cfg(feature = "php")]
    {
        // Register request accessor callbacks for the HTTP Object API. This is
        // an HTTP-frontend concern (not a plugin artifact), so it lives here
        // rather than in the shared pre-MINIT bootstrap below.
        oxphp::php::sapi::register_request_accessors();
        oxphp::php::sapi::publish_document_root(&config.server.document_root);

        // Register plugin functions / classes / decorators with Zend before
        // MINIT (shared with the `oxphp run` frontend, single source of order).
        let registry = oxphp::php::bootstrap::register_plugin_artifacts(
            &mut plugin_manager,
            config.superglobals_enabled,
            config.async_workers > 0,
        );
        tracing::info!(
            rust_decorators = registry.rust_decorator_count(),
            "Decorator registry initialized"
        );
    }

    // Initialise worker registry before workers are spawned so slots exist
    // when workers register their EG(vm_interrupt) address. Sized by the
    // maximum worker count so dynamic-mode scale-ups and respawned IDs
    // (recycled within `0..max`) all map to a real slot.
    oxphp::php::worker_registry::init_workers(config.worker_mode.max_worker_count());

    // Spawn the per-second observability supervisor (no automatic
    // intervention — operators react to the exposed metrics).
    let supervisor_shutdown = Arc::new(std::sync::atomic::AtomicBool::new(false));
    let supervisor_handle = oxphp::php::supervisor::Supervisor::production(Arc::clone(&metrics))
        .spawn(Arc::clone(&supervisor_shutdown));

    // Create executor AFTER plugin functions are on the bridge —
    // php_module_startup() (MINIT) registers them with Zend.
    let executor: Arc<dyn executor::ScriptExecutor> =
        Arc::from(executor::create_executor(&config, Arc::clone(&metrics)));

    // Install crash signal handlers AFTER php_module_startup() to override
    // PHP's zend_signal handlers. Writes diagnostic to stderr + /tmp/oxphp-crash.log.
    install_crash_handlers();

    let async_pool = oxphp::executor::async_pool::AsyncWorkerPool::new(
        config.async_workers,
        config.async_queue_capacity,
        Some(Arc::clone(&metrics)),
    );

    let cpu = config.cpu.cpus;
    // Half the CPUs. The PHP worker pool's threads are not the runtime's and
    // compete with it for the same cores, so a wider runtime takes cycles from
    // the pool: on a 4-core box serving compressed responses with a 4-worker
    // pool, going from 2 runtime threads to 4 cost 13% on a 1.6 KB JSON body
    // and 26% on a 5 KB one, while burning more CPU for the lower rate. At half
    // it limited no pool-size sweep: on 16 vCPUs it kept 1.3–1.4 cores busy
    // whatever its width. Raise it only where the pool is small relative to the
    // machine, or where the work is I/O-bound rather than PHP-bound, and
    // measure the pool when you do.
    let tokio_workers: usize = std::env::var("TOKIO_WORKERS")
        .ok()
        .and_then(|v| v.parse().ok())
        .unwrap_or((cpu / 2).max(1));

    let runtime = if tokio_workers > 1 {
        tokio::runtime::Builder::new_multi_thread()
            .worker_threads(tokio_workers)
            // Tokio workers only do I/O + channel ops (PHP runs on OS threads),
            // so 512KB stack is sufficient. Reduces memory per worker from 2MB.
            .thread_stack_size(512 * 1024)
            // A fixed interval turns off Tokio's own tuning, which checks the
            // global queue about every 200 µs of task polling (tokio 1.53,
            // runtime/scheduler/multi_thread/stats.rs). Against that tuning
            // and against 8, the fixed 32 measured the same; 2 lost rate
            // under saturation.
            .global_queue_interval(32)
            .enable_all()
            .build()?
    } else {
        tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()?
    };
    let result = runtime.block_on(async_main(
        config,
        Arc::clone(&executor),
        metrics,
        dispatcher,
        plugin_manager,
        async_pool,
        http_listener,
        internal_listener,
    ));

    // The supervisor watches the drain too — a request stuck past its deadline
    // is still classified — and stops once the server has. A scan caught in a
    // call that does not return must not hold the stop, so the wait is bounded
    // and the thread is left to the process exit past it.
    supervisor_shutdown.store(true, std::sync::atomic::Ordering::Release);
    supervisor_handle.thread().unpark();
    let supervisor_deadline = std::time::Instant::now() + std::time::Duration::from_secs(2);
    while !supervisor_handle.is_finished() && std::time::Instant::now() < supervisor_deadline {
        std::thread::sleep(std::time::Duration::from_millis(5));
    }
    if supervisor_handle.is_finished() {
        let _ = supervisor_handle.join();
    } else {
        tracing::warn!("Worker supervisor did not stop within 2 seconds; leaving it to the exit");
    }

    // Shutdown ordering is load-bearing. The PHP engine teardown
    // (php_module_shutdown/sapi_shutdown/tsrm_shutdown) lives in
    // SapiExecutor::drop and MUST run on the main thread — the same thread
    // that called php_module_startup. Tokio tasks (HTTP serving + internal
    // server) hold Arc<dyn ScriptExecutor> clones; if a task dropped the last
    // reference on a worker thread, sapi_flush() would dereference a NULL SAPI
    // context and crash the process during a graceful stop. Dropping the
    // runtime first releases every task-held clone while this thread still
    // owns one strong reference, so the executor's Drop is guaranteed to fire
    // below, on the main thread.
    //
    // Unless the async pool left a thread behind: it still runs a task, the
    // pool never counts itself stopped, and the waits on that task's answer
    // poll this runtime's timer until it does (`block_on_answer`). Shut down
    // under them, the timer panics inside a PHP callback and aborts the
    // process. So the runtime stays up, and with it the tasks holding the
    // executor: the workers are stopped without dropping it, and the process
    // exits below with the engine as it is.
    if executor::thread_exit::left_behind() == 0 {
        drop(runtime);
        drop(executor);
    } else {
        executor.stop_workers();
    }

    let left_behind = executor::thread_exit::left_behind();
    if left_behind > 0 {
        tracing::error!(
            threads = left_behind,
            "Exiting with threads still running: the PHP engine was not shut down"
        );
        // Flush the log writer, which `_exit` would not.
        drop(log_guard.take());
        // SAFETY: `_exit` ends the process without running anything further.
        // That is what it is for here: returning from `main` calls `exit`,
        // which runs the exit handlers the C libraries registered, under
        // threads still inside PHP.
        unsafe { libc::_exit(1) };
    }

    Ok(result?)
}

#[allow(clippy::too_many_arguments)]
async fn async_main(
    config: Arc<config::Config>,
    executor: Arc<dyn executor::ScriptExecutor>,
    metrics: Arc<Metrics>,
    mut dispatcher: EventDispatcher,
    plugin_manager: PluginManager,
    mut async_pool: Option<executor::async_pool::AsyncWorkerPool>,
    http_listener: std::net::TcpListener,
    internal_listener: Option<std::net::TcpListener>,
) -> Result<(), types::BoxError> {
    TOKIO_HANDLE
        .set(Handle::current())
        .expect("TOKIO_HANDLE already set");
    #[cfg(feature = "php")]
    if let Some(ref mut pool) = async_pool {
        pool.start();
        oxphp::php::sapi::set_global_async_tx(pool.task_sender());
        let inflight_cap = config.async_max_fibers.saturating_mul(pool.worker_count());
        let inflight = Arc::new(oxphp::executor::async_fiber::InFlightCounter::new(
            inflight_cap,
        ));
        metrics.set_async_inflight(Arc::clone(&inflight));
        oxphp::php::sapi::set_global_async_inflight(inflight);
        oxphp::php::sapi::set_async_tokio_handle(Handle::current());
        oxphp::php::sapi::register_async_callbacks();
        oxphp::php::sapi::set_async_metrics(Arc::clone(&metrics));
    }

    // Register fiber scheduler callbacks (try_recv, prepare_request)
    #[cfg(feature = "php")]
    oxphp::php::sapi::register_fiber_callbacks();

    let entry_extension = config
        .entry_file
        .as_ref()
        .and_then(|p| p.extension().and_then(|s| s.to_str()))
        .map(|s| s.to_ascii_lowercase());

    let mode = match (config.worker_mode_enabled, entry_extension.as_deref()) {
        (true, Some("php")) => "worker",
        (false, Some("php")) => "framework",
        (false, Some(_)) => "static-fallback",
        (false, None) => "direct-mapping",
        // (true, _) without a `.php` ENTRY_FILE is rejected by Config::validate
        // before we get here.
        _ => unreachable!("worker mode + non-php entry_file should be rejected by validate"),
    };

    let entry_file_display = config.entry_file.as_ref().map(|p| p.display().to_string());
    tracing::info!(
        event = "mode_decided",
        mode = mode,
        entry = entry_file_display.as_deref(),
        workers = config.worker_mode.worker_count(),
        "OxPHP routing mode decided"
    );

    tracing::info!(
        version = env!("CARGO_PKG_VERSION"),
        listen_addr = %config.server.listen_addr,
        document_root = %config.server.document_root.display(),
        entry_only = config.server.entry_only,
        executor = %config.executor_type,
        mode = mode,
        "OxPHP HTTP server starting"
    );

    // Start the pool's own background tasks: the scale manager where the
    // pool is dynamic, and the wait-budget controller wherever there is a
    // wait to adjust, which is every configuration but fail-fast.
    executor.start_scale_manager();

    // Initialize optional rate limiter
    let rate_limiter = if config.rate_limit > 0 {
        let limiter = Arc::new(server::rate_limit::RateLimiter::new(
            config.rate_limit,
            config.rate_window_seconds,
        ));
        tracing::info!(
            rate_limit = config.rate_limit,
            rate_window_seconds = config.rate_window_seconds,
            "Rate limiting enabled"
        );
        // Spawn background cleanup task
        let limiter_ref = Arc::clone(&limiter);
        tokio::spawn(async move {
            let mut interval = tokio::time::interval(std::time::Duration::from_secs(60));
            loop {
                interval.tick().await;
                limiter_ref.cleanup();
            }
        });
        Some(limiter)
    } else {
        None
    };

    // Initialize optional TLS
    let tls_acceptor = match (&config.tls_cert, &config.tls_key) {
        (Some(cert), Some(key)) => {
            let acceptor = server::tls::load_tls_config(
                Path::new(cert),
                Path::new(key),
                config.tls_min_version,
            )?;
            tracing::info!(min_version = %config.tls_min_version, "TLS enabled");
            Some(acceptor)
        }
        _ => {
            // A half-configured pair is almost always a typo'd variable name.
            // Refuse to start rather than silently serve plain HTTP on a port
            // meant for HTTPS — fail-closed. Empty values count as unset, so
            // `${VAR:-}`-style substitutions of the whole pair still mean
            // "no TLS" rather than an error.
            if let Some(err) = config.half_configured_tls_error() {
                return Err(err.into());
            }
            if config.tls_min_version != oxphp::config::TlsMinVersion::V12 {
                tracing::warn!(
                    min_version = %config.tls_min_version,
                    "TLS_MIN_VERSION is set but TLS is not enabled — the floor has no effect"
                );
            }
            None
        }
    };

    // Initialize optional error pages
    let error_pages = match &config.error_pages_dir {
        Some(dir) => match server::error_pages::ErrorPages::load(Path::new(dir)) {
            Ok(pages) => {
                tracing::info!(dir = dir, "Custom error pages loaded");
                Some(Arc::new(pages))
            }
            Err(e) => {
                tracing::warn!(dir = dir, error = %e, "Failed to load error pages");
                None
            }
        },
        None => None,
    };

    // ── Register built-in event handlers ──

    // Always registered handlers
    dispatcher.on(handlers::request_id::RequestIdGenerator);
    dispatcher.on(handlers::metrics::MetricsRequestHandler::new(Arc::clone(
        &metrics,
    )));
    dispatcher.on(handlers::metrics::MetricsResponseHandler::new(Arc::clone(
        &metrics,
    )));
    dispatcher.on(handlers::server_header::ServerHeaderHandler);
    dispatcher.on(handlers::security_headers::SecurityHeadersHandler::new(
        &std::env::var("FRAME_OPTIONS").unwrap_or_else(|_| "SAMEORIGIN".to_string()),
    ));
    if config.access_log != oxphp::config::AccessLogLevel::Off {
        dispatcher.on(handlers::access_log::AccessLogHandler::new(
            config.access_log,
        ));
    }

    // Conditional handlers
    if let Some(ref limiter) = rate_limiter {
        dispatcher.on(handlers::rate_limit::RateLimitHandler::new(
            Arc::clone(limiter),
            Arc::clone(&metrics),
        ));
        tracing::info!("Rate limit handler registered");
    }
    if let Some(ref pages) = error_pages {
        dispatcher.on(handlers::error_pages::ErrorPagesHandler::new(Arc::clone(
            pages,
        )));
        tracing::info!("Error pages handler registered");
    }

    dispatcher.on(handlers::trace_context::TraceContextRequestHandler::new(
        config.trace_context,
        plugin_manager.trace_sampler(),
    ));
    dispatcher.on(handlers::trace_context::TraceContextResponseHandler::new(
        config.trace_context,
    ));
    if config.trace_context {
        tracing::info!("Trace context handler registered");
    }

    if let Some(ref tp_config) = config.trusted_proxies {
        dispatcher.on(handlers::trusted_proxy::TrustedProxyHandler::new(Arc::new(
            tp_config.clone(),
        )));
        tracing::info!("Trusted proxy handler registered");
    }

    dispatcher.freeze();
    let dispatcher = Arc::new(dispatcher);
    let plugin_manager = Arc::new(plugin_manager);

    // Re-attach the listener bound in serve() (before the privilege drop) to the
    // Tokio reactor. It is already non-blocking, as `from_std` requires.
    let listener = TcpListener::from_std(http_listener)?;
    let local_addr = listener.local_addr()?;

    tracing::info!(addr = %local_addr, "Server listening");

    let shutdown_flag = Arc::new(AtomicBool::new(false));

    // Spawn internal server if configured (before Server::new consumes
    // executor). The listener was bound in serve(), before the privilege drop.
    let internal_handle = if let Some(internal_listener) = internal_listener {
        let metrics_ref = Arc::clone(&metrics);
        let config_ref = Arc::clone(&config);
        let executor_ref = Arc::clone(&executor);
        let pm_ref = Arc::clone(&plugin_manager);
        let shutdown_ref = Arc::clone(&shutdown_flag);
        Some(tokio::spawn(async move {
            if let Err(e) = server::internal::run_internal_server(
                internal_listener,
                metrics_ref,
                config_ref,
                executor_ref,
                pm_ref,
                shutdown_ref,
            )
            .await
            {
                tracing::error!(error = %e, "Internal server error");
            }
        }))
    } else {
        None
    };

    match config.compression {
        server::compression::Levels {
            brotli: 0,
            gzip: 0,
            zstd: 0,
        } => tracing::info!("Compression disabled"),
        server::compression::Levels { brotli, gzip, zstd } => {
            tracing::info!(brotli, gzip, zstd, "Compression enabled (0 = not offered)")
        }
    }

    if config.static_revalidate {
        tracing::info!(
            "Static file content cache: mtime revalidation enabled (STATIC_REVALIDATE=on)"
        );
    }

    if config.static_max_age.is_none() {
        tracing::info!("Cache-Control header for static files disabled (STATIC_MAX_AGE=off)");
    }

    tracing::info!(
        max_concurrent_streams = config.h2.max_concurrent_streams,
        max_pending_reset = config.h2.max_pending_accept_reset,
        max_header_list_bytes = config.h2.max_header_list_bytes,
        keepalive_interval_secs = config.h2.keepalive_interval.map(|d| d.as_secs()),
        keepalive_timeout_secs = config.h2.keepalive_timeout.as_secs(),
        "HTTP/2 limits"
    );

    let server = Arc::new(server::Server::new(
        &config.server,
        &config.h2,
        Arc::clone(&executor),
        Arc::clone(&metrics),
        dispatcher,
        tls_acceptor,
        config.compression,
        config.max_query_body,
        config.entry_file.clone(),
        config.worker_mode_enabled,
        config.static_max_age.map(|secs| {
            http::HeaderValue::from_str(&format!("public, max-age={secs}"))
                .expect("a number of seconds is a valid header value")
        }),
        config.static_revalidate,
        Arc::clone(&shutdown_flag),
    ));
    let semaphore = Arc::new(Semaphore::new(config.max_connections));

    // Notify plugins that server is ready
    plugin_manager.on_ready_all();

    // Spawn graceful shutdown handler
    let shutdown_notify = Arc::new(tokio::sync::Notify::new());
    let server_ref = Arc::clone(&server);
    let shutdown_ref = Arc::clone(&shutdown_notify);
    tokio::spawn(async move {
        shutdown_signal().await;
        tracing::info!("Received shutdown signal, draining connections");
        // Stop accepting, latch the drain flag, and wake every connection so
        // it winds down (GOAWAY on h2, Connection: close on idle h1
        // keep-alives). Long-lived streams are cancelled promptly by the
        // drain latch itself — the stream-flush path and the worker-mode
        // fiber sweep observe it; ordinary in-flight requests keep running
        // and get the whole drain window to finish. Requests still running
        // at the deadline are hard-cancelled by the drain loop below.
        server_ref.shutdown();
        shutdown_ref.notify_one();
    });

    // Accept-stall log state. A reported stall is bracketed by two lines — a
    // WARN when the loop parks, an INFO when the permit arrives — and both are
    // written from inside the park, so the pair is complete whether or not any
    // connection ever arrives afterwards. The WARN is held back when a recent
    // stall was already reported, so flapping around the ceiling cannot flood
    // the log; a stall passed over in silence gets no INFO either, and is
    // accounted for by `oxphp_accept_stalls_total` instead.
    const STALL_LOG_INTERVAL: std::time::Duration = std::time::Duration::from_secs(5);
    let mut stall_warned = false;
    let mut last_stall_warn: Option<std::time::Instant> = None;

    // Accept loop
    loop {
        if server.is_shutdown() {
            break;
        }

        let accept_result = tokio::select! {
            result = listener.accept() => result,
            _ = shutdown_notify.notified() => break,
        };

        let (stream, remote_addr) = match accept_result {
            Ok(conn) => conn,
            Err(e) if is_connection_error(&e) => {
                tracing::debug!(error = %e, "Connection gone before it was accepted");
                continue;
            }
            Err(e) if is_resource_exhausted(&e) => {
                // The connection stays queued and the listener ready, so
                // accepting again at once fails the same way, in a loop that
                // logs a line each time round. Wait for descriptors or memory
                // to free.
                tracing::error!(error = %e, "Failed to accept connection, retrying in 1s");
                tokio::select! {
                    _ = tokio::time::sleep(std::time::Duration::from_secs(1)) => {}
                    _ = shutdown_notify.notified() => break,
                }
                continue;
            }
            Err(e) => {
                tracing::error!(error = %e, "Failed to accept connection");
                continue;
            }
        };

        // Fast path first: one non-atomic branch while permits are free. When
        // they are not, the loop is about to park with `stream` already
        // accepted and nothing new being served — from the outside that is
        // indistinguishable from a dead node (the health probe on
        // INTERNAL_ADDR does not go through this budget), so the state is
        // logged and counted before parking.
        let permit = match semaphore.clone().try_acquire_owned() {
            Ok(permit) => permit,
            // Nothing closes the semaphore, so this is always no permits.
            Err(_) => {
                metrics.accept_stall_begin();
                let parked_at = std::time::Instant::now();
                // A line per waiting connection would make the log its own
                // outage at high connection rates, so a recent report holds
                // the next one back. That suppression cannot be decided here
                // and then forgotten, though: nothing re-enters this branch
                // while the loop is parked, so a stall starting inside the
                // window would stay unreported for as long as it lasts — the
                // very silence this reports on. Wait out what is left of the
                // window against the permit instead, and report the stall if
                // it is still going when the window closes.
                let suppressed_for = last_stall_warn
                    .map(|warned_at| {
                        STALL_LOG_INTERVAL
                            .saturating_sub(parked_at.saturating_duration_since(warned_at))
                    })
                    .filter(|remaining| !remaining.is_zero());
                // Raced against the signal: the permit comes free only when a
                // connection holding one ends, which can take as long as its
                // request does, and until the loop stops the drain has not
                // begun and no deadline is counting.
                let permit = tokio::select! {
                    permit = async {
                        let acquire = semaphore.clone().acquire_owned();
                        tokio::pin!(acquire);
                        let acquired = match suppressed_for {
                            Some(remaining) => tokio::select! {
                                permit = &mut acquire => Some(permit),
                                _ = tokio::time::sleep(remaining) => None,
                            },
                            None => None,
                        };
                        match acquired {
                            Some(permit) => permit,
                            None => {
                                tracing::warn!(
                                    max_connections = config.max_connections,
                                    "MAX_CONNECTIONS exhausted, accept loop parked until a connection closes"
                                );
                                last_stall_warn = Some(std::time::Instant::now());
                                stall_warned = true;
                                acquire.await
                            }
                        }
                    } => permit.ok(),
                    _ = shutdown_notify.notified() => None,
                };
                metrics.accept_stall_end();
                let Some(permit) = permit else {
                    break;
                };
                // Written where the stall ends rather than on the next accept.
                // An overload usually subsides because the load went away, so
                // the next connection may be minutes later or never — a line
                // waiting for one would date the end of the stall to whenever
                // traffic happened to return, and on an instance stopped while
                // quiet it would never be written at all, leaving the log
                // saying the loop was parked until the process died.
                if stall_warned {
                    tracing::info!(
                        stalled_secs = parked_at.elapsed().as_secs_f64(),
                        "connection permits available again, accept loop resumed"
                    );
                    stall_warned = false;
                }
                permit
            }
        };

        let server_clone = Arc::clone(&server);
        tokio::spawn(async move {
            let _permit = permit; // held until task completes
            if let Err(e) = server_clone.handle_connection(stream, remote_addr).await {
                use oxphp::server::ConnectionEnd;
                match oxphp::server::classify_connection_end(e.as_ref()) {
                    // A client that stops waiting is normal traffic, not an
                    // incident, and on a public listener it is the commonest
                    // thing that happens: left at ERROR it buries the
                    // failures worth reading.
                    ConnectionEnd::ClientGone => tracing::debug!(
                        remote_addr = %remote_addr,
                        error = %e,
                        "Client closed the connection"
                    ),
                    ConnectionEnd::Cut => tracing::debug!(
                        remote_addr = %remote_addr,
                        error = %e,
                        "Response cut short"
                    ),
                    ConnectionEnd::Timeout => tracing::warn!(
                        remote_addr = %remote_addr,
                        error = %e,
                        "Connection timeout"
                    ),
                    ConnectionEnd::Fault => tracing::error!(
                        remote_addr = %remote_addr,
                        error = %e,
                        "Connection error"
                    ),
                }
            }
        });
    }

    // Closed before the drain rather than with the process: left open, the
    // kernel goes on completing handshakes into its backlog, and those clients
    // wait unanswered for the whole drain. Closed, on Linux, what is queued
    // there is reset and what comes after is refused. Connections already
    // accepted have sockets of their own and are not touched.
    drop(listener);

    // Graceful drain: wait for in-flight connections to finish. Two phases:
    // until the deadline, in-flight requests run undisturbed (streams were
    // already cancelled by the drain latch); at the deadline, everything
    // still running is hard-cancelled and given a short beat to unwind its
    // bailout (shutdown handlers, final bytes) before the process exits.
    let drain_deadline =
        tokio::time::Instant::now() + std::time::Duration::from_secs(config.drain_timeout_seconds);
    let hard_exit = drain_deadline + std::time::Duration::from_secs(2);
    // Also bounds what runs after the drain: a worker thread inside a blocking
    // call at the deadline is not waited for past it (see `thread_exit`).
    executor::thread_exit::set_deadline(hard_exit.into_std());
    let active = server.active_connections();
    let active_in_flight = oxphp::php::worker_registry::total_in_flight();
    if active + active_in_flight > 0 {
        tracing::info!(
            active_connections = active,
            in_flight_requests = active_in_flight,
            "Draining in-flight connections"
        );
        let mut hard_cancelled = false;
        loop {
            let remaining = server.active_connections();
            // Requests that ended their response early (`oxphp_finish_request()`)
            // drop their connection while their background work keeps running on
            // the worker. Connections alone therefore report nothing left to wait
            // for: the drain does not cover that work at all — it is cut short
            // when the workers are torn down, never getting the window, and
            // nothing would bound it if it did survive.
            let in_flight = oxphp::php::worker_registry::total_in_flight();
            if remaining + in_flight == 0 {
                tracing::info!("All connections drained");
                break;
            }
            let now = tokio::time::Instant::now();
            if now >= drain_deadline && !hard_cancelled {
                hard_cancelled = true;
                tracing::warn!(
                    remaining_connections = remaining,
                    in_flight_requests = in_flight,
                    "Drain timeout reached, cancelling in-flight requests"
                );
                // Requests still waiting for a queue slot are in no worker, so
                // the sweep below cannot reach them. Close the gate first so
                // they are answered (503) inside the two-second unwind beat
                // instead of losing their connection when the runtime is
                // dropped.
                executor.close_admission();
                oxphp::php::worker_registry::hard_cancel_all(
                    oxphp::php::worker_registry::CancelReason::Shutdown,
                );
            }
            if now >= hard_exit {
                tracing::warn!(
                    remaining_connections = remaining,
                    in_flight_requests = in_flight,
                    "Forcing shutdown"
                );
                break;
            }
            tokio::time::sleep(std::time::Duration::from_millis(100)).await;
        }
    }

    // Flush plugins after the (bounded) drain so RequestComplete / access-log
    // / APM events from requests finishing inside the drain window still
    // reach live plugins. Worst case this runs DRAIN_TIMEOUT_SECONDS + 2s
    // after SIGTERM — the orchestrator's grace period must exceed that.
    Arc::clone(&plugin_manager).shutdown_all_async().await;

    // Shutdown async worker pool
    if let Some(ref mut pool) = async_pool {
        pool.shutdown();
    }

    // Abort internal server task
    if let Some(handle) = internal_handle {
        handle.abort();
    }

    tracing::info!("Server stopped");
    Ok(())
}

/// An accept that failed over the connection it was taking, not over the
/// server: the next one may well succeed.
fn is_connection_error(e: &std::io::Error) -> bool {
    matches!(
        e.kind(),
        std::io::ErrorKind::ConnectionAborted
            | std::io::ErrorKind::ConnectionReset
            | std::io::ErrorKind::ConnectionRefused
    )
}

/// An accept that failed for want of descriptors or memory, which the next
/// one finds just as short until some are freed.
fn is_resource_exhausted(e: &std::io::Error) -> bool {
    matches!(
        e.raw_os_error(),
        Some(libc::EMFILE | libc::ENFILE | libc::ENOBUFS | libc::ENOMEM)
    )
}

async fn shutdown_signal() {
    let ctrl_c = async {
        signal::ctrl_c()
            .await
            .expect("failed to install Ctrl+C handler");
    };

    #[cfg(unix)]
    let terminate = async {
        signal::unix::signal(signal::unix::SignalKind::terminate())
            .expect("failed to install SIGTERM handler")
            .recv()
            .await;
    };

    #[cfg(not(unix))]
    let terminate = std::future::pending::<()>();

    tokio::select! {
        _ = ctrl_c => {},
        _ = terminate => {},
    }
}

/// Ends the process by `sig`, from the handler of that signal. The handler must
/// be installed with `SA_RESETHAND`, for the raise to meet the default action.
///
/// The kernel drops a signal that a container's first process sends itself and
/// has no handler for, so there the raise does nothing. A segmentation fault or
/// a bus error then happens again once the handler returns, and ends the process
/// as it should. abort() instead goes on to fault on purpose, and the exit code
/// would name SIGSEGV; so the process exits with the code of an abort.
#[cfg(unix)]
extern "C" fn end_by_signal(sig: libc::c_int) {
    // SAFETY: none of the three has a precondition, and each may be called in a
    // signal handler.
    unsafe {
        if sig == libc::SIGABRT && libc::getpid() == 1 {
            libc::_exit(128 + sig);
        }
        libc::raise(sig);
    }
}

/// Makes the exit code right when OxPHP aborts as a container's first process.
/// Only that: `oxphp run`, which keeps this handler, prints nothing about a
/// crash, as `php` does. [`install_crash_handlers`] replaces it in the server.
#[cfg(unix)]
fn install_abort_exit_code() {
    // SAFETY: all zeroes is a valid sigaction, and the fields it needs are set
    // before it is installed; the handler has the signature that goes without
    // SA_SIGINFO and calls async-signal-safe functions only.
    unsafe {
        let mut sa: libc::sigaction = std::mem::zeroed();
        sa.sa_flags = libc::SA_RESETHAND;
        sa.sa_sigaction = end_by_signal as *const () as usize;
        libc::sigemptyset(&mut sa.sa_mask);
        libc::sigaction(libc::SIGABRT, &sa, std::ptr::null_mut());
    }
}

#[cfg(not(unix))]
fn install_abort_exit_code() {}

/// Install signal handlers for SIGSEGV, SIGBUS, SIGABRT that write a minimal
/// diagnostic to stderr, then end the process with [`end_by_signal`]. Fully
/// signal-safe: no allocations, no std library calls that could deadlock.
///
/// Must be called AFTER php_module_startup() to override PHP's zend_signal handlers.
#[cfg(unix)]
fn install_crash_handlers() {
    use libc::{c_int, sigaction, SA_RESETHAND, SA_SIGINFO, SIGABRT, SIGBUS, SIGSEGV};
    use std::mem::MaybeUninit;

    extern "C" fn crash_handler(sig: c_int, info: *mut libc::siginfo_t, _ctx: *mut libc::c_void) {
        // SAFETY: only async-signal-safe calls — no allocations, no locks, no
        // std::thread::current() — on buffers of this frame and literals; `info`
        // is the kernel's, valid while the handler runs, and checked for null.
        unsafe {
            let stderr = 2;

            // Helper: write a u64 as hex to a fixed buffer, return slice
            fn u64_to_hex(val: u64, buf: &mut [u8; 18]) -> usize {
                buf[0] = b'0';
                buf[1] = b'x';
                let hex = b"0123456789abcdef";
                let mut v = val;
                let mut i = 18;
                if v == 0 {
                    buf[2] = b'0';
                    return 3;
                }
                while v > 0 && i > 2 {
                    i -= 1;
                    buf[i] = hex[(v & 0xf) as usize];
                    v >>= 4;
                }
                // Shift to start
                let len = 18 - i;
                for j in 0..len {
                    buf[2 + j] = buf[i + j];
                }
                2 + len
            }

            // Signal name
            let sig_name: &[u8] = match sig {
                libc::SIGSEGV => b"SIGSEGV",
                libc::SIGBUS => b"SIGBUS",
                libc::SIGABRT => b"SIGABRT",
                _ => b"SIG?",
            };

            libc::write(stderr, b"[CRASH] " as *const _ as _, 8);
            libc::write(stderr, sig_name.as_ptr() as _, sig_name.len());

            // Fault address from siginfo_t
            if !info.is_null() {
                let addr = (*info).si_addr() as u64;
                let code = (*info).si_code;
                let mut hex_buf = [0u8; 18];
                let hex_len = u64_to_hex(addr, &mut hex_buf);
                libc::write(stderr, b" addr=" as *const _ as _, 6);
                libc::write(stderr, hex_buf.as_ptr() as _, hex_len);
                let mut code_buf = [0u8; 4];
                let mut cn = if code < 0 {
                    (-code) as u32
                } else {
                    code as u32
                };
                let mut ci = code_buf.len();
                if cn == 0 {
                    ci -= 1;
                    code_buf[ci] = b'0';
                } else {
                    while cn > 0 && ci > 0 {
                        ci -= 1;
                        code_buf[ci] = b'0' + (cn % 10) as u8;
                        cn /= 10;
                    }
                }
                libc::write(stderr, b" code=" as *const _ as _, 6);
                if code < 0 {
                    libc::write(stderr, b"-" as *const _ as _, 1);
                }
                libc::write(stderr, code_buf[ci..].as_ptr() as _, (4 - ci) as _);
            }
            // Write thread ID (gettid syscall — signal safe, Linux only)
            #[cfg(target_os = "linux")]
            {
                let tid = libc::syscall(libc::SYS_gettid) as u64;
                let mut tid_buf = [0u8; 18];
                let tid_len = u64_to_hex(tid, &mut tid_buf);
                libc::write(stderr, b" tid=" as *const _ as _, 5);
                libc::write(stderr, tid_buf.as_ptr() as _, tid_len);
            }
            libc::write(stderr, b"\n" as *const _ as _, 1);

            // Persist to file
            let fd = libc::open(
                b"/tmp/oxphp-crash.log\0" as *const _ as _,
                libc::O_WRONLY | libc::O_CREAT | libc::O_APPEND,
                0o644,
            );
            if fd >= 0 {
                libc::write(fd, sig_name.as_ptr() as _, sig_name.len());
                if !info.is_null() {
                    let addr = (*info).si_addr() as u64;
                    let mut hex_buf = [0u8; 18];
                    let hex_len = u64_to_hex(addr, &mut hex_buf);
                    libc::write(fd, b" addr=" as *const _ as _, 6);
                    libc::write(fd, hex_buf.as_ptr() as _, hex_len);
                }
                #[cfg(target_os = "linux")]
                {
                    let tid = libc::syscall(libc::SYS_gettid) as u64;
                    let mut tid_buf = [0u8; 18];
                    let tid_len = u64_to_hex(tid, &mut tid_buf);
                    libc::write(fd, b" tid=" as *const _ as _, 5);
                    libc::write(fd, tid_buf.as_ptr() as _, tid_len);
                }
                libc::write(fd, b"\n" as *const _ as _, 1);
                libc::close(fd);
            }
            end_by_signal(sig);
        }
    }

    for sig in [SIGSEGV, SIGBUS, SIGABRT] {
        unsafe {
            let mut sa = MaybeUninit::<sigaction>::zeroed().assume_init();
            sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
            sa.sa_sigaction = crash_handler as *const () as usize;
            libc::sigemptyset(&mut sa.sa_mask);
            sigaction(sig, &sa, std::ptr::null_mut());
        }
    }
}

#[cfg(not(unix))]
fn install_crash_handlers() {}
