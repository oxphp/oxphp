use std::borrow::Cow;
use std::num::NonZeroUsize;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use lru::LruCache;
use percent_encoding::percent_decode_str;

use crate::config::{
    DeniedMeta, DenyAction, DenyFallback, DenyFile, DenySource, RoutingModeKind, ServerConfig,
};
use crate::server::response::static_file::{FileCache, FileType};

mod framework;
mod spa;
mod traditional;
mod worker;

#[cfg(test)]
mod tests;

use framework::FrameworkRouter;
use spa::SpaRouter;
use traditional::TraditionalRouter;
use worker::WorkerRouter;

/// Routing mode dispatch. An enum rather than `Box<dyn ModeRouter>` so
/// each call site becomes a static `match` that rustc can inline, and
/// async methods return opaque `impl Future` instead of `BoxFuture` —
/// no heap allocation per request on the cache-miss path.
pub(crate) enum Mode {
    Traditional(TraditionalRouter),
    Framework(FrameworkRouter),
    Spa(SpaRouter),
    Worker(WorkerRouter),
}

impl Mode {
    async fn resolve_no_extension(&self, sanitized: &str, ctx: &ResolveCtx<'_>) -> RouteResult {
        match self {
            Mode::Traditional(r) => r.resolve_no_extension(sanitized, ctx).await,
            Mode::Framework(r) => r.resolve_no_extension(sanitized, ctx).await,
            Mode::Spa(r) => r.resolve_no_extension(ctx).await,
            Mode::Worker(r) => r.resolve_no_extension(ctx).await,
        }
    }

    async fn resolve_php(&self, sanitized: &str, ctx: &ResolveCtx<'_>) -> RouteResult {
        match self {
            Mode::Traditional(r) => r.resolve_php(sanitized, ctx).await,
            Mode::Framework(r) => r.resolve_php(sanitized, ctx).await,
            Mode::Spa(r) => r.resolve_php(sanitized, ctx).await,
            Mode::Worker(r) => r.resolve_php(ctx).await,
        }
    }

    async fn resolve_static_miss(&self, sanitized: &str, ctx: &ResolveCtx<'_>) -> RouteResult {
        match self {
            Mode::Traditional(r) => r.resolve_static_miss(ctx).await,
            Mode::Framework(r) => r.resolve_static_miss(sanitized, ctx).await,
            Mode::Spa(_) => RouteResult::NotFound,
            Mode::Worker(r) => r.resolve_static_miss(ctx).await,
        }
    }
}

const ROUTE_CACHE_CAPACITY: usize = 10_000;

/// How long a route that rests on a missing file is reused before the disk is
/// asked again: the longest a file created after the first request for it stays
/// unseen. Not zero, because in Traditional mode most application URLs are such
/// routes, and on a slow mount each request would then pay for the lookup.
const MISS_TTL: Duration = Duration::from_secs(3);

/// The same for a route that rests on a file deleted a moment ago. Much shorter,
/// because a deploy that deletes files and writes them again would otherwise
/// leave their URLs on the fallback for seconds after they are back.
const GONE_TTL: Duration = Duration::from_millis(200);

struct CachedRoute {
    route: Arc<RouteResult>,
    /// Set when a path the route was chosen over did not exist. Counted from the
    /// moment before the disk was asked.
    expires_at: Option<Instant>,
}

/// Result of route resolution.
#[derive(Debug, Clone)]
pub enum RouteResult {
    /// Execute a PHP script. `path_info` carries the extra path after the
    /// `.php` segment (PATH_INFO splitting). On the deny-fallback path
    /// `path_info` is always `None` — the original URI lives in
    /// `denied_meta.path` so it is not duplicated.
    /// `denied_meta` is `Some` only when this `Execute` is the PHP-script
    /// fallback for a denied request — `PHP_DENY_PATHS` or `.oxphpdeny` —
    /// and drives `$_SERVER` enrichment.
    /// `Arc` keeps the variant 8-byte-tagged in the common (None) case and
    /// turns the rare-path clone into one atomic increment.
    Execute(
        Arc<Path>,
        Option<String>,
        Option<Arc<crate::config::DeniedMeta>>,
    ),
    /// Serve a static file.
    Serve(PathBuf),
    /// File not found.
    NotFound,
    /// Request was denied — by `PHP_DENY_PATHS` or a `.oxphpdeny` rule — with
    /// an HTTP-status fallback. `ErrorPagesHandler` may substitute a body.
    /// Kept as a dedicated variant (not a generic `StatusCode`) so
    /// `connection.rs` can count the denial under the feature that made it.
    Denied { status: u16, source: DenySource },
}

/// Classification of a sanitized URI path performed once in the common layer
/// before delegating to a mode router.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum UriKind {
    /// URI has no filename extension at all (`/foo`, `/api/users`, `/`).
    NoExtension,
    /// URI refers to a PHP script — either ends in `.php` or contains a
    /// `.php/` segment (PATH_INFO style). Matched case-insensitively.
    Php,
    /// URI has any other alphanumeric extension (`/style.css`, `/logo.png`).
    OtherExtension,
}

/// Context passed to every mode router on dispatch.
pub(crate) struct ResolveCtx<'a> {
    pub document_root: &'a Path,
    /// Read through [`file_type`](Self::file_type), which records misses.
    file_cache: &'a Arc<FileCache>,
    /// Worker entry dispatch target — consumed by `WorkerRouter` only.
    pub worker_route: Option<&'a RouteResult>,
    /// Whether a lookup found nothing. Atomic only because the context is
    /// borrowed across `.await` in a `Send` future.
    missed: AtomicBool,
    /// Whether one of those paths was a file until a moment ago.
    gone: AtomicBool,
}

impl ResolveCtx<'_> {
    pub async fn file_type(&self, path: &str) -> Option<FileType> {
        let file_type = self.file_cache.check(path).await.0;
        if file_type.is_none() {
            self.missed.store(true, Ordering::Relaxed);
            if self.file_cache.recently_gone(path) {
                self.gone.store(true, Ordering::Relaxed);
            }
        }
        file_type
    }

    pub async fn is_file(&self, path: &str) -> bool {
        matches!(self.file_type(path).await, Some(FileType::File))
    }
}

/// Routing configuration with mode dispatch and caching layers.
pub struct RouteConfig {
    document_root: Arc<PathBuf>,
    /// Canonical root plus allowed symlink targets. Shared with every request
    /// handed to PHP, so the check made when the script is opened is this one.
    policy: Arc<crate::path_guard::PathPolicy>,
    mode: Mode,
    worker_route: Option<RouteResult>,
    php_deny: Option<crate::config::PhpDeny>,
    /// `.oxphpdeny` rules, matched against the sanitized URI before any disk
    /// I/O.
    deny_file: Option<Arc<DenyFile>>,
    /// `PHP_DENY_FALLBACK` for `.oxphpdeny` deny rules; `None` when the file
    /// has none (`>` and `!` rules never answer with it).
    deny_file_fallback: Option<DenyFallback>,
    /// Cache of resolved routes keyed by URI path. `Mutex` rather than
    /// `RwLock` because `std::sync::RwLock` wraps `pthread_rwlock_t` on
    /// Linux and is ~2–3× slower than a futex-based `Mutex` in the
    /// uncontended case — which dominates the cache-hit hot path. Reads
    /// use `peek()` to skip LRU promotion so lock hold time stays O(1)
    /// with no linked-list splice. LRU ordering is only updated on
    /// insert; popular entries stay resident because they are re-inserted
    /// after any eviction. The route is behind an `Arc` so hits are a
    /// single atomic increment rather than a `PathBuf::clone()`.
    route_cache: Mutex<LruCache<String, CachedRoute>>,
    /// The route every request takes when `DOCUMENT_ROOT` is switched off,
    /// ahead of every pipeline step. `policy` and `document_root` still apply:
    /// the entry is opened and served against them.
    entry_route: Option<Arc<RouteResult>>,
}

impl RouteConfig {
    /// Create route config.
    ///
    /// Router selection is driven by `(worker_mode_enabled, entry_file extension)`:
    /// - worker mode → `WorkerRouter`; static assets are served from disk,
    ///   every other request is dispatched to the worker entry (set later
    ///   via [`set_worker_route`]),
    /// - non-worker mode + `*.php` entry → `FrameworkRouter` (front controller),
    /// - non-worker mode + non-`.php` entry → `SpaRouter` (static fallback),
    /// - non-worker mode + no entry → `TraditionalRouter` (direct file mapping).
    ///
    /// With `DOCUMENT_ROOT` switched off, every request takes the entry
    /// file's route instead, whatever the mode.
    ///
    /// Panics if the document root cannot be canonicalized, since symlink
    /// escape protection requires a valid, resolvable document root path.
    /// Also panics on deny settings the server must not start with: an
    /// invalid `PHP_DENY_*` or `SYMLINK_ALLOW_PATHS`, or a `PHP_DENY_FALLBACK`
    /// the `.oxphpdeny` deny rules cannot use.
    pub fn new(
        config: &ServerConfig,
        entry_file: Option<&Path>,
        worker_mode_enabled: bool,
    ) -> Self {
        let canonical_root = std::fs::canonicalize(&config.document_root).unwrap_or_else(|e| {
            panic!(
                "Fatal: cannot canonicalize document_root '{}': {}. \
                 Symlink escape protection requires a valid document root path.",
                config.document_root.display(),
                e
            );
        });

        let document_root = Arc::new(config.document_root.clone());

        let kind = RoutingModeKind::resolve(entry_file, worker_mode_enabled);
        // `resolve` picks Framework and SPA only off an entry file with a
        // UTF-8 name.
        let entry_name = || {
            entry_file
                .and_then(|p| p.file_name()?.to_str())
                .expect("Framework and SPA modes have a UTF-8 entry file name")
        };
        let mode = match kind {
            RoutingModeKind::Worker => Mode::Worker(WorkerRouter),
            RoutingModeKind::Traditional => {
                Mode::Traditional(TraditionalRouter::new(&document_root))
            }
            RoutingModeKind::Framework => {
                Mode::Framework(FrameworkRouter::new(&document_root, entry_name()))
            }
            RoutingModeKind::Spa => Mode::Spa(SpaRouter::new(&document_root, entry_name())),
        };
        if config.entry_only {
            return Self::entry_only(document_root, canonical_root, mode, entry_file);
        }

        let php_deny =
            crate::config::PhpDeny::from_env(&canonical_root, kind).unwrap_or_else(|e| {
                panic!("Fatal: invalid PHP_DENY_* configuration: {e}");
            });

        // A file that can exclude nothing — empty, comments, `!` rules —
        // routes as no file does, depth cap included.
        let deny_file = config
            .deny_file
            .clone()
            .filter(|file| file.excludes_anything());
        // A deny rule answers with `PHP_DENY_FALLBACK`, as a `PHP_DENY_PATHS`
        // match does: reuse what that already parsed, else parse it here.
        let deny_file_fallback = match &deny_file {
            Some(file) if file.has_deny_rules() => Some(match &php_deny {
                Some(deny) => deny.fallback().clone(),
                None => {
                    crate::config::deny_fallback_from_env(&canonical_root).unwrap_or_else(|e| {
                        panic!("Fatal: invalid PHP_DENY_FALLBACK for .oxphpdeny: {e}");
                    })
                }
            }),
            _ => None,
        };
        // A worker thread runs nothing but the worker entry, so it cannot run
        // a fallback script in a denied request's place.
        if kind == RoutingModeKind::Worker
            && matches!(deny_file_fallback, Some(DenyFallback::Script { .. }))
        {
            panic!(
                "Fatal: PHP_DENY_FALLBACK is a script, but in worker mode every request runs \
                 the worker entry — .oxphpdeny deny rules need a status code here \
                 (e.g. PHP_DENY_FALLBACK=404)"
            );
        }

        let symlink_allow = crate::config::SymlinkAllowList::from_env(&canonical_root)
            .unwrap_or_else(|e| {
                panic!("Fatal: invalid SYMLINK_ALLOW_PATHS configuration: {e}");
            });

        Self {
            document_root,
            policy: Arc::new(crate::path_guard::PathPolicy::new(
                canonical_root,
                symlink_allow,
            )),
            mode,
            worker_route: None,
            php_deny,
            deny_file,
            deny_file_fallback,
            route_cache: Mutex::new(LruCache::new(
                NonZeroUsize::new(ROUTE_CACHE_CAPACITY).unwrap(),
            )),
            entry_route: None,
        }
    }

    /// `DOCUMENT_ROOT` switched off: the deny and symlink settings guard files
    /// under a root, and with none to map a URI onto they are dropped.
    fn entry_only(
        document_root: Arc<PathBuf>,
        canonical_root: PathBuf,
        mode: Mode,
        entry_file: Option<&Path>,
    ) -> Self {
        let ignored = Self::ignored_without_root(&canonical_root);
        if !ignored.is_empty() {
            tracing::warn!(
                settings = ignored.join(", "),
                "DOCUMENT_ROOT is switched off and every request goes to ENTRY_FILE — ignoring these settings"
            );
        }
        let entry = entry_file
            .expect("Config::from_env requires ENTRY_FILE without a root")
            .to_path_buf();
        // By the extension alone, not by `RoutingModeKind`: that reads a name
        // without one, or one that is not UTF-8, as direct file mapping.
        let route = if entry
            .extension()
            .is_some_and(|e| e.eq_ignore_ascii_case("php"))
        {
            RouteResult::Execute(entry.into(), None, None)
        } else {
            RouteResult::Serve(entry)
        };
        Self {
            document_root,
            policy: Arc::new(crate::path_guard::PathPolicy::new(
                canonical_root,
                crate::config::SymlinkAllowList::default(),
            )),
            mode,
            worker_route: None,
            php_deny: None,
            deny_file: None,
            deny_file_fallback: None,
            route_cache: Mutex::new(LruCache::new(NonZeroUsize::MIN)),
            entry_route: Some(Arc::new(route)),
        }
    }

    /// The settings `entry_only` drops that the operator gave all the same.
    fn ignored_without_root(entry_dir: &Path) -> Vec<&'static str> {
        let mut ignored: Vec<&str> = ["PHP_DENY_PATHS", "PHP_DENY_FALLBACK", "SYMLINK_ALLOW_PATHS"]
            .into_iter()
            .filter(|var| std::env::var(var).is_ok_and(|v| !v.trim().is_empty()))
            .collect();
        let deny_file = crate::config::DENY_FILE_NAME;
        if entry_dir.join(deny_file).exists() {
            ignored.push(deny_file);
        }
        ignored
    }

    /// Returns the canonical document root.
    pub fn canonical_root(&self) -> &Path {
        self.policy.canonical_root()
    }

    /// Returns the document root path.
    pub fn document_root(&self) -> &Path {
        &self.document_root
    }

    /// Returns a shared reference to the document root (cheap clone via Arc).
    pub fn document_root_arc(&self) -> Arc<PathBuf> {
        Arc::clone(&self.document_root)
    }

    /// Set the worker entry script for worker-mode routing. When set, every
    /// request that does not resolve to a static file is dispatched to this
    /// PHP file.
    pub fn set_worker_route(&mut self, path: PathBuf) {
        self.worker_route = Some(RouteResult::Execute(path.into(), None, None));
    }

    /// Apply `PHP_DENY_PATHS` to a candidate path and build the deny route on
    /// a match. `candidate` is what the globs run against — the sanitized URI
    /// on the pre-dispatch screen, or the resolved script path relative to
    /// the document root on the post-dispatch screen. `original_uri` is the
    /// sanitized request URI, preserved in `DeniedMeta` for `$_SERVER`.
    fn deny_check(&self, candidate: &str, original_uri: &str) -> Option<RouteResult> {
        let deny = self.php_deny.as_ref()?;
        let pattern = deny.matches(candidate)?;
        tracing::info!(
            path = %original_uri,
            matched = %candidate,
            pattern = %pattern,
            "PHP execution denied by PHP_DENY_PATHS"
        );
        Some(denied_route(
            deny.fallback(),
            DenySource::PhpDenyPaths,
            original_uri,
            pattern,
        ))
    }

    /// Resolve a URI path to a route result using the file cache.
    ///
    /// Pipeline: dot-path block → route cache → decode → sanitize →
    /// `.oxphpdeny` → well-known PHP block → classify → mode dispatch →
    /// symlink validation → cache.
    pub async fn resolve_request(
        &self,
        uri_path: &str,
        file_cache: &Arc<FileCache>,
    ) -> Arc<RouteResult> {
        // Every URI takes the entry's route as sent: with no other file to
        // serve, the pipeline has nothing to guard.
        if let Some(route) = &self.entry_route {
            return Arc::clone(route);
        }

        // Block dot-paths before cache (keeps junk out of LRU). Fast-path:
        // byte scan lets clean URIs (`/api/users`, `/style.css`, `/`) skip
        // percent-decoding entirely. When markers are present we decode once
        // and hand the decoded string down the pipeline so the post-cache
        // decode step can reuse it.
        let pre_decoded: Option<String> = if has_dot_segment_markers(uri_path) {
            let decoded = match percent_decode_str(uri_path).decode_utf8() {
                Ok(s) => s,
                Err(_) => return Arc::new(RouteResult::NotFound),
            };
            if contains_blocked_dot_segment(&decoded) {
                return Arc::new(RouteResult::NotFound);
            }
            Some(decoded.into_owned())
        } else {
            None
        };

        // Fast path: route cache. `Mutex::lock()` + `peek()` — futex-backed
        // lock is cheaper uncontended than `RwLock::read()` on Linux, and
        // `peek()` keeps the critical section O(1) (no LRU promotion).
        {
            let cache = self.route_cache.lock().unwrap_or_else(|e| e.into_inner());
            if let Some(cached) = cache.peek(uri_path) {
                if cached.expires_at.is_none_or(|at| Instant::now() < at) {
                    return Arc::clone(&cached.route);
                }
            }
        }

        // Decode URI — reuse the buffer produced during the dot-path screen
        // when available; otherwise decode now.
        let decoded = match pre_decoded {
            Some(s) => s,
            None => match percent_decode_str(uri_path).decode_utf8() {
                Ok(s) => s.into_owned(),
                Err(_) => return Arc::new(RouteResult::NotFound),
            },
        };

        // Sanitize path (strip `..`, `.`, empty segments). Most URIs are
        // already clean and yield a borrowed slice — no allocation.
        let sanitized_cow = sanitize_path(&decoded);
        let sanitized: &str = &sanitized_cow;

        // `.oxphpdeny`, before any disk I/O: a denied path answers the same
        // whether it exists or not. Whether the request names a directory
        // comes from the decoded URI — sanitizing drops its trailing `/`.
        // Only Traditional runs whichever `.php` segment the path names;
        // Framework splits PATH_INFO off its entry script alone, which every
        // route runs anyway.
        let to_entry = match self.deny_file.as_deref() {
            None => false,
            Some(deny_file) => {
                // Matching re-checks every parent directory; past the cap a
                // request is refused instead of matched.
                if deny_file.too_costly(sanitized) {
                    tracing::debug!(
                        segments = sanitized.split('/').count(),
                        bytes = sanitized.len(),
                        "request refused: path too deep or too long to match against .oxphpdeny"
                    );
                    return Arc::new(RouteResult::NotFound);
                }
                let path_info = matches!(self.mode, Mode::Traditional(_));
                match deny_file.check(sanitized, decoded.ends_with('/'), path_info) {
                    None => false,
                    Some(rule) if rule.action == DenyAction::Entry => true,
                    Some(rule) => {
                        // debug, not info: scanners hit these by the thousand,
                        // and `oxphp_path_deny_total` already counts them.
                        tracing::debug!(
                            path = %sanitized,
                            line = rule.line,
                            rule = %rule.original,
                            "request denied by .oxphpdeny"
                        );
                        let fallback = self
                            .deny_file_fallback
                            .as_ref()
                            .expect("a file with deny rules is loaded with a fallback");
                        // Not cached, for the reason `should_cache` gives.
                        return Arc::new(denied_route(
                            fallback,
                            DenySource::DenyFile,
                            sanitized,
                            &rule.original,
                        ));
                    }
                }
            }
        };

        // Compute has_php_component() once and share it across the
        // .well-known defence-in-depth check and URI classification.
        let has_php = has_php_component(sanitized);

        // Defense-in-depth: never execute PHP inside `.well-known/`
        if has_php && sanitized.starts_with(".well-known/") {
            let arc = Arc::new(RouteResult::NotFound);
            self.cache_put(uri_path, &arc, None);
            return arc;
        }

        // Classify once and dispatch
        let ctx = ResolveCtx {
            document_root: &self.document_root,
            file_cache,
            worker_route: self.worker_route.as_ref(),
            missed: AtomicBool::new(false),
            gone: AtomicBool::new(false),
        };
        let asked_at = Instant::now();

        let result = if to_entry {
            // A `>` rule: the branch Framework and Worker take for a missing
            // static file, so the entry script gets the request whether or
            // not a file is there.
            self.mode.resolve_static_miss(sanitized, &ctx).await
        } else {
            match classify_uri_with_php(sanitized, has_php) {
                UriKind::NoExtension => self.mode.resolve_no_extension(sanitized, &ctx).await,
                // PHP_DENY_PATHS screen runs *before* disk I/O so denied paths
                // produce the same response whether the file exists or not
                // (no existence oracle).
                UriKind::Php => match self.deny_check(sanitized, sanitized) {
                    Some(denied) => denied,
                    None => self.mode.resolve_php(sanitized, &ctx).await,
                },
                UriKind::OtherExtension => {
                    // Common disk check for non-.php extensions — done once here,
                    // shared across all modes via file_cache.
                    let candidate = self.document_root.join(sanitized);
                    if ctx.is_file(&candidate.to_string_lossy()).await {
                        RouteResult::Serve(candidate)
                    } else {
                        self.mode.resolve_static_miss(sanitized, &ctx).await
                    }
                }
            }
        };

        // Post-dispatch deny screen: a router may resolve a URI to a PHP
        // script the URI-based pre-dispatch screen cannot see — directory
        // index (`/uploads/` → `uploads/index.php`), root fallback, or a
        // PATH_INFO split whose script part matches where the full URI did
        // not. Re-match the resolved script path relative to the document
        // root. Deny-fallback executions (`denied_meta` set) are exempt: the
        // fallback script is validated against the patterns at startup. The
        // worker entry is never denied — in worker mode `php_deny` is `None`
        // by construction. The `is_some()` guard keeps the hot path free of
        // the strip_prefix + UTF-8 walk when the feature is disabled.
        let result = match &result {
            RouteResult::Execute(path, _, None) if self.php_deny.is_some() => {
                match path.strip_prefix(&**self.document_root) {
                    Ok(rel) => match self.deny_check(&rel.to_string_lossy(), sanitized) {
                        Some(denied) => denied,
                        None => result,
                    },
                    // Outside DOCUMENT_ROOT (worker entry layout) — patterns
                    // are root-relative and cannot apply.
                    Err(_) => result,
                }
            }
            _ => result,
        };

        // Symlink-escape protection: the resolved path must live inside
        // the canonical document root. The worker file is an admin-configured
        // trusted path that may sit outside DOCUMENT_ROOT — skip it.
        let resolved: Option<&Path> = match &result {
            RouteResult::Serve(path) => Some(path),
            RouteResult::Execute(path, _, _) => Some(path),
            RouteResult::NotFound | RouteResult::Denied { .. } => None,
        };
        let result = match resolved {
            Some(path) => {
                let is_worker = self.worker_route.as_ref().is_some_and(
                    |wr| matches!(wr, RouteResult::Execute(wf, _, _) if **wf == *path),
                );
                if !is_worker && !self.validate_path(path, file_cache).await {
                    tracing::warn!(
                        path = %path.display(),
                        "Blocked request: resolved path escapes document root"
                    );
                    RouteResult::NotFound
                } else {
                    result
                }
            }
            None => result,
        };

        let arc = Arc::new(result);
        // Skip the route cache for denials — `PHP_DENY_PATHS` and
        // `.oxphpdeny` alike. Both `Denied` and `Execute(_, _, Some(_))` are
        // produced from attacker-controlled URIs with effectively unbounded
        // cardinality — caching them would let an attacker spraying random
        // `/uploads/{nonce}.php` evict hot legitimate entries from the LRU.
        // Re-running the resolution on a repeat denial costs the `globset` byte
        // scan and, where only the resolved script matched, a `stat` for each
        // missing path on the way to it.
        let should_cache = !matches!(
            &*arc,
            RouteResult::Denied { .. } | RouteResult::Execute(_, _, Some(_))
        );
        if should_cache {
            let ttl = if ctx.gone.load(Ordering::Relaxed) {
                GONE_TTL
            } else {
                MISS_TTL
            };
            let expires_at = ctx.missed.load(Ordering::Relaxed).then(|| asked_at + ttl);
            self.cache_put(uri_path, &arc, expires_at);
        }
        arc
    }

    /// Drop the cached route of `uri_path`, whose file turned out to be gone,
    /// so that the next [`resolve_request`](Self::resolve_request) looks at the
    /// disk. Without a document root there is nothing to drop: the route is
    /// fixed.
    pub fn forget(&self, uri_path: &str, gone: &Path, file_cache: &FileCache) {
        file_cache.mark_gone(&gone.to_string_lossy());
        let mut cache = self.route_cache.lock().unwrap_or_else(|e| e.into_inner());
        cache.pop(uri_path);
    }

    fn cache_put(&self, uri_path: &str, result: &Arc<RouteResult>, expires_at: Option<Instant>) {
        let cached = CachedRoute {
            route: Arc::clone(result),
            expires_at,
        };
        let mut cache = self.route_cache.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(expired) = cache.get_mut(uri_path) {
            *expired = cached;
        } else {
            cache.put(uri_path.to_string(), cached);
        }
    }

    /// Check that a resolved path stays within the canonical document root
    /// or any explicitly allowed symlink target. Results are cached in the
    /// file cache to avoid repeated `realpath(3)`.
    async fn validate_path(&self, path: &Path, file_cache: &Arc<FileCache>) -> bool {
        let cache_key = path.to_string_lossy();

        if let Some(cached) = file_cache.get_canonical(&cache_key) {
            return match cached {
                Some(canonical_path) => self.is_path_within_allowed(&canonical_path),
                None => true, // file didn't exist at cache time; serve() will 404
            };
        }

        let result = tokio::fs::canonicalize(path).await.ok();
        let valid = match &result {
            Some(canonical_path) => self.is_path_within_allowed(canonical_path),
            None => true,
        };

        file_cache.insert_canonical(cache_key.into_owned(), result);
        valid
    }

    fn is_path_within_allowed(&self, canonical_path: &Path) -> bool {
        self.policy.allows(canonical_path)
    }

    /// Allow the static-file serve path to consult the same allow-list
    /// without exposing the internal field.
    pub fn symlink_allow(&self) -> &crate::config::SymlinkAllowList {
        self.policy.symlink_allow()
    }

    /// The policy a script's location is checked against when it is opened.
    pub fn path_policy(&self) -> Arc<crate::path_guard::PathPolicy> {
        Arc::clone(&self.policy)
    }
}

/// The route for a denied request: `fallback`'s status, or its script run in
/// place of the one requested. `uri` (the sanitized request URI) and
/// `pattern` (what matched) reach the script through `$_SERVER`.
fn denied_route(
    fallback: &DenyFallback,
    source: DenySource,
    uri: &str,
    pattern: &str,
) -> RouteResult {
    match fallback {
        DenyFallback::Status(code) => RouteResult::Denied {
            status: *code,
            source,
        },
        DenyFallback::Script {
            path,
            uri: script_uri,
        } => RouteResult::Execute(
            path.as_path().into(),
            // path_info=None: SAPI reads the original URI from
            // `denied_meta.path` instead — avoids a duplicate
            // String allocation on the fallback path.
            None,
            Some(Arc::new(DeniedMeta {
                path: uri.to_string(),
                pattern: pattern.to_string(),
                fallback_script_uri: script_uri.clone(),
                source,
            })),
        ),
    }
}

/// Classify a sanitized URI path into one of three kinds.
///
/// Convenience wrapper that computes `has_php_component` internally. Callers
/// that already have the flag should use [`classify_uri_with_php`] instead
/// to avoid a redundant scan.
#[cfg(test)]
pub(crate) fn classify_uri(sanitized: &str) -> UriKind {
    classify_uri_with_php(sanitized, has_php_component(sanitized))
}

/// Classify a sanitized URI path into one of three kinds, reusing a
/// caller-computed `has_php_component` result.
pub(crate) fn classify_uri_with_php(sanitized: &str, has_php: bool) -> UriKind {
    // Any `.php` script component (end-of-string or followed by '/') wins.
    // Catches both `/about.php` and `/app.php/user/42` in one rule.
    if has_php {
        return UriKind::Php;
    }

    // Otherwise look at the last path segment's extension.
    let filename = match sanitized.rfind('/') {
        Some(pos) => &sanitized[pos + 1..],
        None => sanitized,
    };
    if filename.is_empty() {
        return UriKind::NoExtension;
    }
    let Some(dot) = filename.rfind('.') else {
        return UriKind::NoExtension;
    };
    if dot == 0 {
        // `.env`-like: dot-files are blocked upstream, but treat as no-ext
        // defensively so nothing slips through here.
        return UriKind::NoExtension;
    }
    let ext = &filename[dot + 1..];
    if !ext.is_empty() && ext.chars().all(|c| c.is_ascii_alphanumeric()) {
        UriKind::OtherExtension
    } else {
        UriKind::NoExtension
    }
}

/// Returns true if `sanitized` contains a `.php` script component —
/// either ends with `.php` or has `.php/` somewhere inside.
/// Case-insensitive to defend against `/admin.PHP` on case-insensitive FS.
///
/// Uses `memchr` to SIMD-scan for the leading `.` byte; each hit is
/// verified with an ASCII-case-insensitive byte compare against `php`
/// and a boundary check. On clean URIs with no `.` (`/`, `/api/users`)
/// memchr returns immediately on the first empty iteration.
pub(crate) fn has_php_component(sanitized: &str) -> bool {
    let bytes = sanitized.as_bytes();
    if bytes.len() < 4 {
        return false;
    }
    for dot in memchr::memchr_iter(b'.', bytes) {
        if dot + 3 >= bytes.len() {
            // Not enough room left for ".php" (needs 3 bytes after the dot).
            return false;
        }
        // ASCII case-insensitive compare: set bit 0x20 to force lowercase.
        if (bytes[dot + 1] | 0x20) == b'p'
            && (bytes[dot + 2] | 0x20) == b'h'
            && (bytes[dot + 3] | 0x20) == b'p'
        {
            let end = dot + 4;
            if end == bytes.len() || bytes[end] == b'/' {
                return true;
            }
        }
    }
    false
}

/// Byte-level screen: returns true when the URI is *provably clean* of any
/// dot-segment and percent-encoding, so the full decoded check can be skipped.
///
/// The vast majority of legitimate requests (`/api/users`, `/products/42`,
/// `/style.css`, `/`) trip none of these markers and skip the expensive
/// percent-decode + split path on the hot path.
#[inline]
fn has_dot_segment_markers(uri_path: &str) -> bool {
    let bytes = uri_path.as_bytes();
    if bytes.is_empty() {
        return false;
    }
    // Leading dot (e.g. `.env` passed without a slash prefix).
    if bytes[0] == b'.' {
        return true;
    }
    // Look for either `/.` (literal dot-segment start) or `%` (any percent-
    // encoded sequence — might hide a dot via %2e/%2E).
    for i in 0..bytes.len() {
        let b = bytes[i];
        if b == b'%' {
            return true;
        }
        if b == b'/' && i + 1 < bytes.len() && bytes[i + 1] == b'.' {
            return true;
        }
    }
    false
}

/// Returns true if the already-decoded path contains a blocked dot-segment.
///
/// A dot-segment is any path component starting with `.` (e.g. `.git`, `.env`).
/// Exception: `.well-known` as the **first** segment with a non-empty sub-path
/// (`/.well-known/foo`) is allowed per RFC 8615. Bare `/.well-known` and
/// `/.well-known/` are blocked.
///
/// Operates on already-decoded input — callers own the single percent-decode
/// step so the decoded string can be reused down the pipeline.
fn contains_blocked_dot_segment(decoded: &str) -> bool {
    let mut segments = decoded.split('/').filter(|s| !s.is_empty());
    let mut is_first = true;

    while let Some(seg) = segments.next() {
        if !seg.starts_with('.') {
            is_first = false;
            continue;
        }

        if seg == ".well-known" && is_first {
            match segments.next() {
                Some(next) if !next.is_empty() && !next.starts_with('.') => {
                    is_first = false;
                    continue;
                }
                _ => return true,
            }
        }

        return true;
    }

    false
}

/// Remove `..`, `.` and empty segments from a path to prevent directory traversal.
///
/// Returns a borrowed slice (leading `/` stripped) when the input is already
/// clean — no `..`/`.` segments, no `//`, no trailing `/`. Most legitimate
/// URIs hit the borrow path with zero allocations; only URIs that actually
/// need rewriting pay for the `String` build.
fn sanitize_path(path: &str) -> Cow<'_, str> {
    if let Some(clean) = already_sanitized(path) {
        return Cow::Borrowed(clean);
    }
    let mut result = String::with_capacity(path.len());
    for segment in path.split('/') {
        if !segment.is_empty() && segment != ".." && segment != "." {
            if !result.is_empty() {
                result.push('/');
            }
            result.push_str(segment);
        }
    }
    Cow::Owned(result)
}

/// Fast byte-level check for `sanitize_path`'s borrow fast path. Returns
/// `Some(&path[1..])` when `path` is already in canonical form (exactly one
/// leading `/`, no `//`, no trailing `/`, no `.` or `..` segments). The
/// returned slice matches what `sanitize_path` would build via allocation.
#[inline]
fn already_sanitized(path: &str) -> Option<&str> {
    let bytes = path.as_bytes();
    if bytes.len() < 2 || bytes[0] != b'/' || bytes[bytes.len() - 1] == b'/' {
        return None;
    }
    let mut at_segment_start = true;
    let mut i = 1;
    while i < bytes.len() {
        let b = bytes[i];
        if b == b'/' {
            // `//` → empty segment
            if at_segment_start {
                return None;
            }
            at_segment_start = true;
            i += 1;
            continue;
        }
        if at_segment_start && b == b'.' {
            // Check for `.` or `..` as complete segment (delimited by '/' or end)
            match bytes.get(i + 1) {
                None | Some(&b'/') => return None,
                Some(&b'.') => match bytes.get(i + 2) {
                    None | Some(&b'/') => return None,
                    _ => {}
                },
                _ => {}
            }
        }
        at_segment_start = false;
        i += 1;
    }
    Some(&path[1..])
}
