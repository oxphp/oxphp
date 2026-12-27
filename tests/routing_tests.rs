mod common;

use std::net::SocketAddr;
use std::sync::Arc;

use tokio::time::Duration;

use oxphp::events::EventDispatcher;

/// Start the server on a random port and return the bound address.
async fn start_server(document_root: &std::path::Path, entry_file: Option<&str>) -> SocketAddr {
    start_server_with_options(document_root, entry_file, None).await
}

/// Start the server with optional rate limiter and return the bound address.
async fn start_server_with_options(
    document_root: &std::path::Path,
    entry_file: Option<&str>,
    rate_limiter: Option<Arc<oxphp::server::rate_limit::RateLimiter>>,
) -> SocketAddr {
    let metrics = Arc::new(oxphp::metrics::Metrics::new());

    // Build dispatcher with standard handlers
    let mut dispatcher = EventDispatcher::new();
    dispatcher.on(oxphp::handlers::request_id::RequestIdGenerator);
    dispatcher.on(oxphp::handlers::metrics::MetricsRequestHandler::new(
        Arc::clone(&metrics),
    ));
    dispatcher.on(oxphp::handlers::metrics::MetricsResponseHandler::new(
        Arc::clone(&metrics),
    ));
    dispatcher.on(oxphp::handlers::server_header::ServerHeaderHandler);
    dispatcher.on(oxphp::handlers::security_headers::SecurityHeadersHandler::new("DENY"));
    dispatcher.on(oxphp::handlers::access_log::AccessLogHandler::new(
        oxphp::config::AccessLogLevel::All,
    ));
    if let Some(ref limiter) = rate_limiter {
        dispatcher.on(oxphp::handlers::rate_limit::RateLimitHandler::new(
            Arc::clone(limiter),
            Arc::clone(&metrics),
        ));
    }

    let (addr, _server) = common::start_test_server(
        document_root,
        &oxphp::config::H2Config::default(),
        entry_file,
        metrics,
        dispatcher,
    )
    .await;
    addr
}

#[tokio::test]
async fn test_static_file_serving() {
    let dir = tempfile::TempDir::new().unwrap();
    std::fs::write(dir.path().join("index.html"), "<html>Hello</html>").unwrap();

    let addr = start_server(dir.path(), None).await;
    let url = format!("http://{}/", addr);

    let resp = reqwest::get(&url).await.unwrap();
    assert_eq!(resp.status(), 200);
    let body = resp.text().await.unwrap();
    assert!(body.contains("Hello"));
}

#[tokio::test]
async fn test_css_content_type() {
    let dir = tempfile::TempDir::new().unwrap();
    std::fs::write(dir.path().join("style.css"), "body { color: red; }").unwrap();

    let addr = start_server(dir.path(), None).await;
    let url = format!("http://{}/style.css", addr);

    let resp = reqwest::get(&url).await.unwrap();
    assert_eq!(resp.status(), 200);
    let ct = resp
        .headers()
        .get("content-type")
        .unwrap()
        .to_str()
        .unwrap()
        .to_string();
    assert!(ct.contains("text/css"));
}

/// Status and body, with the body cut to what tells the answers apart.
async fn get(addr: SocketAddr, path: &str) -> (u16, String) {
    let resp = reqwest::get(format!("http://{addr}{path}")).await.unwrap();
    let status = resp.status().as_u16();
    let body = resp.bytes().await.unwrap();
    let head = &body[..body.len().min(16)];
    (status, String::from_utf8_lossy(head).into_owned())
}

/// Too large for the content cache, which would go on answering for a deleted
/// file.
fn uncached_file() -> Vec<u8> {
    vec![b'x'; 1024 * 1024 + 1]
}

#[tokio::test]
async fn test_deleted_static_file_goes_to_the_entry_script() {
    for entry_file in [None, Some("index.php")] {
        let dir = tempfile::TempDir::new().unwrap();
        std::fs::write(dir.path().join("index.php"), "<?php").unwrap();
        let file = dir.path().join("thumb.jpg");
        std::fs::write(&file, uncached_file()).unwrap();
        let addr = start_server(dir.path(), entry_file).await;
        let from_file = (200, "x".repeat(16));
        let from_script = (200, "OK".to_string());
        assert_eq!(get(addr, "/thumb.jpg").await, from_file);

        std::fs::remove_file(&file).unwrap();
        assert_eq!(get(addr, "/thumb.jpg").await, from_script, "{entry_file:?}");
        assert_eq!(get(addr, "/thumb.jpg").await, from_script, "{entry_file:?}");

        std::fs::write(&file, uncached_file()).unwrap();
        tokio::time::sleep(Duration::from_millis(3100)).await;
        assert_eq!(get(addr, "/thumb.jpg").await, from_file, "{entry_file:?}");
    }
}

/// A deploy that deletes a file and writes it again must not leave its URLs on
/// the fallback for the seconds an ordinary missing file is remembered.
#[tokio::test]
async fn test_file_put_back_soon_after_it_was_deleted_is_served_at_once() {
    for (entry_file, name, url, first_asked_in_the_gap) in [
        ("index.html", "index.html", "/", "/about"),
        ("index.html", "app.js", "/app.js", "//app.js"),
        ("index.php", "app.js", "/app.js", "//app.js"),
    ] {
        let dir = tempfile::TempDir::new().unwrap();
        std::fs::write(dir.path().join(entry_file), "entry").unwrap();
        let file = dir.path().join(name);
        std::fs::write(&file, uncached_file()).unwrap();
        let addr = start_server(dir.path(), Some(entry_file)).await;
        let from_file = (200, "x".repeat(16));
        assert_eq!(get(addr, url).await, from_file);

        std::fs::remove_file(&file).unwrap();
        // The second round comes after the first one's route has run out.
        for _ in 0..2 {
            assert_ne!(get(addr, url).await, from_file);
            assert_ne!(get(addr, first_asked_in_the_gap).await, from_file);
            tokio::time::sleep(Duration::from_millis(300)).await;
        }
        assert_ne!(get(addr, url).await, from_file);
        assert_ne!(get(addr, first_asked_in_the_gap).await, from_file);

        std::fs::write(&file, uncached_file()).unwrap();
        tokio::time::sleep(Duration::from_millis(300)).await;
        assert_eq!(get(addr, url).await, from_file, "{entry_file} {url}");
        assert_eq!(
            get(addr, first_asked_in_the_gap).await,
            from_file,
            "{entry_file} {first_asked_in_the_gap}"
        );
    }
}

#[tokio::test]
async fn test_deleted_directory_index_falls_back_to_the_root_index() {
    let dir = tempfile::TempDir::new().unwrap();
    std::fs::write(dir.path().join("index.html"), "root").unwrap();
    std::fs::create_dir(dir.path().join("d")).unwrap();
    let index = dir.path().join("d/index.html");
    std::fs::write(&index, uncached_file()).unwrap();
    let addr = start_server(dir.path(), None).await;
    assert_eq!(get(addr, "/d/").await, (200, "x".repeat(16)));

    std::fs::remove_file(&index).unwrap();
    assert_eq!(get(addr, "/d/").await, (200, "root".to_string()));
}

#[tokio::test]
async fn test_deleted_static_file_stays_a_404_in_spa_mode() {
    let dir = tempfile::TempDir::new().unwrap();
    std::fs::write(dir.path().join("index.html"), "app").unwrap();
    let file = dir.path().join("thumb.jpg");
    std::fs::write(&file, uncached_file()).unwrap();
    let addr = start_server(dir.path(), Some("index.html")).await;
    assert_eq!(get(addr, "/thumb.jpg").await.0, 200);

    std::fs::remove_file(&file).unwrap();
    assert_eq!(get(addr, "/thumb.jpg").await.0, 404);
}

/// The static cache counters are about files sent, and none was.
#[tokio::test]
async fn test_deleted_static_file_is_not_counted_as_a_cache_miss() {
    let dir = tempfile::TempDir::new().unwrap();
    std::fs::write(dir.path().join("index.php"), "<?php").unwrap();
    let file = dir.path().join("thumb.jpg");
    std::fs::write(&file, uncached_file()).unwrap();
    let metrics = Arc::new(oxphp::metrics::Metrics::new());
    let (addr, _server) = common::start_test_server(
        dir.path(),
        &oxphp::config::H2Config::default(),
        Some("index.php"),
        Arc::clone(&metrics),
        EventDispatcher::new(),
    )
    .await;
    get(addr, "/thumb.jpg").await;
    std::fs::remove_file(&file).unwrap();
    assert_eq!(get(addr, "/thumb.jpg").await.1, "OK");

    let output = metrics.to_prometheus();
    assert!(output.contains("oxphp_static_cache_misses_total 1\n"));
    assert!(output.contains("oxphp_static_cache_hits_total 0\n"));
}

/// Without a document root every request has the same route, so choosing again
/// gives the deleted file once more.
#[tokio::test]
async fn test_deleted_entry_file_without_a_document_root_is_a_404() {
    let dir = tempfile::TempDir::new().unwrap();
    let entry = dir.path().join("page.html");
    std::fs::write(&entry, uncached_file()).unwrap();
    let mut config =
        oxphp::config::ServerConfig::new("127.0.0.1:0".to_string(), dir.path().to_path_buf());
    config.entry_only = true;
    let mut dispatcher = EventDispatcher::new();
    dispatcher.freeze();
    let server = Arc::new(oxphp::server::Server::new(
        &config,
        &oxphp::config::H2Config::default(),
        Arc::new(oxphp::executor::stub::StubExecutor::new()),
        Arc::new(oxphp::metrics::Metrics::new()),
        Arc::new(dispatcher),
        None,
        oxphp::server::compression::Levels::default(),
        512 * 1024,
        Some(entry.clone()),
        false,
        None,
        false,
        Arc::new(std::sync::atomic::AtomicBool::new(false)),
    ));
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    tokio::spawn(async move {
        while let Ok((stream, peer)) = listener.accept().await {
            let server = Arc::clone(&server);
            tokio::spawn(async move {
                let _ = server.handle_connection(stream, peer).await;
            });
        }
    });
    assert_eq!(get(addr, "/any").await.0, 200);

    std::fs::remove_file(&entry).unwrap();
    let answer = tokio::time::timeout(Duration::from_secs(5), get(addr, "/any")).await;
    assert_eq!(answer.expect("the request never ends").0, 404);
}

/// The request's body is still unread when its file turns out to be gone.
#[tokio::test]
async fn test_post_to_a_deleted_static_file_reaches_the_entry_script() {
    let dir = tempfile::TempDir::new().unwrap();
    std::fs::write(dir.path().join("index.php"), "<?php").unwrap();
    let file = dir.path().join("form.bin");
    std::fs::write(&file, uncached_file()).unwrap();
    let addr = start_server(dir.path(), Some("index.php")).await;
    assert_eq!(get(addr, "/form.bin").await.0, 200);

    std::fs::remove_file(&file).unwrap();
    let resp = reqwest::Client::new()
        .post(format!("http://{addr}/form.bin"))
        .body("a=1")
        .send()
        .await
        .unwrap();
    assert_eq!(resp.status(), 200);
    assert_eq!(resp.text().await.unwrap(), "OK");
}

#[tokio::test]
async fn test_not_found() {
    let dir = tempfile::TempDir::new().unwrap();

    let addr = start_server(dir.path(), None).await;
    let url = format!("http://{}/nonexistent.txt", addr);

    let resp = reqwest::get(&url).await.unwrap();
    assert_eq!(resp.status(), 404);
}

#[tokio::test]
async fn test_path_traversal() {
    let dir = tempfile::TempDir::new().unwrap();

    let addr = start_server(dir.path(), None).await;
    let url = format!("http://{}/../../etc/passwd", addr);

    let resp = reqwest::get(&url).await.unwrap();
    assert_eq!(resp.status(), 404);
}

#[tokio::test]
async fn test_request_id_header() {
    let dir = tempfile::TempDir::new().unwrap();
    std::fs::write(dir.path().join("index.html"), "<html>Hello</html>").unwrap();

    let addr = start_server(dir.path(), None).await;
    let url = format!("http://{}/", addr);

    let resp = reqwest::get(&url).await.unwrap();
    assert_eq!(resp.status(), 200);
    let request_id = resp.headers().get("x-request-id");
    assert!(
        request_id.is_some(),
        "Response should have x-request-id header"
    );
    let id_str = request_id.unwrap().to_str().unwrap();
    assert_eq!(id_str.len(), 20);
    assert!(id_str.chars().all(|c| c.is_ascii_hexdigit()));
}

#[tokio::test]
async fn test_request_id_passthrough() {
    let dir = tempfile::TempDir::new().unwrap();
    std::fs::write(dir.path().join("index.html"), "<html>Hello</html>").unwrap();

    let addr = start_server(dir.path(), None).await;
    let url = format!("http://{}/", addr);

    let client = reqwest::Client::new();
    let resp = client
        .get(&url)
        .header("x-request-id", "custom-id-123")
        .send()
        .await
        .unwrap();
    assert_eq!(resp.status(), 200);
    let request_id = resp
        .headers()
        .get("x-request-id")
        .unwrap()
        .to_str()
        .unwrap();
    assert_eq!(request_id, "custom-id-123");
}

#[tokio::test]
async fn test_server_header() {
    let dir = tempfile::TempDir::new().unwrap();
    std::fs::write(dir.path().join("index.html"), "<html>Hello</html>").unwrap();

    let addr = start_server(dir.path(), None).await;
    let url = format!("http://{}/", addr);

    let resp = reqwest::get(&url).await.unwrap();
    let server_hdr = resp.headers().get("server").unwrap().to_str().unwrap();
    assert_eq!(server_hdr, "OxPHP");

    let nosniff = resp
        .headers()
        .get("x-content-type-options")
        .unwrap()
        .to_str()
        .unwrap();
    assert_eq!(nosniff, "nosniff");
}

#[tokio::test]
async fn test_rate_limiting_429() {
    let dir = tempfile::TempDir::new().unwrap();
    std::fs::write(dir.path().join("index.html"), "<html>Hello</html>").unwrap();

    let limiter = Arc::new(oxphp::server::rate_limit::RateLimiter::new(3, 60));
    let addr = start_server_with_options(dir.path(), None, Some(limiter)).await;
    let url = format!("http://{}/", addr);

    // First 3 requests should succeed
    for _ in 0..3 {
        let resp = reqwest::get(&url).await.unwrap();
        assert_eq!(resp.status(), 200);
    }

    // 4th request should be rate limited
    let resp = reqwest::get(&url).await.unwrap();
    assert_eq!(resp.status(), 429);
    assert!(resp.headers().contains_key("retry-after"));
    assert!(resp.headers().contains_key("x-ratelimit-limit"));
    assert!(resp.headers().contains_key("x-ratelimit-remaining"));
}

#[tokio::test]
async fn test_internal_server_health() {
    // Bind a non-blocking std listener and hand it to the internal server,
    // mirroring how serve() pre-binds before any privilege drop.
    let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
    listener.set_nonblocking(true).unwrap();
    let addr = listener.local_addr().unwrap();

    let metrics = Arc::new(oxphp::metrics::Metrics::new());
    let config = Arc::new(oxphp::config::Config::from_env().unwrap());
    let executor: Arc<dyn oxphp::executor::ScriptExecutor> =
        Arc::new(oxphp::executor::stub::StubExecutor::new());

    let plugin_manager = Arc::new(oxphp::plugin::PluginManager::new());
    tokio::spawn(async move {
        let _ = oxphp::server::internal::run_internal_server(
            listener,
            metrics,
            config,
            executor,
            plugin_manager,
            Arc::new(std::sync::atomic::AtomicBool::new(false)),
        )
        .await;
    });

    // Give internal server time to start
    tokio::time::sleep(Duration::from_millis(50)).await;

    let url = format!("http://{}/health", addr);
    let resp = reqwest::get(&url).await.unwrap();
    assert_eq!(resp.status(), 200);
    let body: serde_json::Value = resp.json().await.unwrap();
    assert_eq!(body["status"], "ok");
    assert_eq!(body["executor_healthy"], true);
}

#[tokio::test]
async fn test_internal_server_metrics() {
    let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
    listener.set_nonblocking(true).unwrap();
    let addr = listener.local_addr().unwrap();

    let metrics = Arc::new(oxphp::metrics::Metrics::new());
    let config = Arc::new(oxphp::config::Config::from_env().unwrap());
    let executor: Arc<dyn oxphp::executor::ScriptExecutor> =
        Arc::new(oxphp::executor::stub::StubExecutor::new());

    let plugin_manager = Arc::new(oxphp::plugin::PluginManager::new());
    tokio::spawn(async move {
        let _ = oxphp::server::internal::run_internal_server(
            listener,
            metrics,
            config,
            executor,
            plugin_manager,
            Arc::new(std::sync::atomic::AtomicBool::new(false)),
        )
        .await;
    });

    tokio::time::sleep(Duration::from_millis(50)).await;

    let url = format!("http://{}/metrics", addr);
    let resp = reqwest::get(&url).await.unwrap();
    assert_eq!(resp.status(), 200);
    let body = resp.text().await.unwrap();
    assert!(body.contains("oxphp_requests_total"));
    assert!(body.contains("oxphp_busy_workers"));
}
