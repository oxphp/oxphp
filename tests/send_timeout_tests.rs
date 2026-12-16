//! `SEND_TIMEOUT_SECONDS`: a response its client takes nothing of ends once
//! the limit passes — over HTTP/1.1 when the socket takes no bytes, over
//! HTTP/2 when the client keeps the stream's window shut and the connection
//! alive — and what it held is let go: the stream's producer finds its queue
//! closed. A client that keeps taking some of it, however slowly, keeps it.

use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::Arc;
use std::time::Duration;

use bytes::Bytes;
use http::Request;
use http_body_util::BodyExt;
use hyper::body::Body;
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpSocket, TcpStream};
use tokio::time::{sleep, timeout, Instant};

use oxphp::config::{H2Config, ServerConfig};
use oxphp::events::EventDispatcher;
use oxphp::executor::{ExecuteResult, ScriptExecutor};
use oxphp::metrics::Metrics;
use oxphp::php::stream_wait::{stream_queue, NoRoom};
use oxphp::server::send_timeout::{watch, StreamExecutor};
use oxphp::server::Server;
use oxphp::types::{ResponseBody, ScriptRequest, ScriptResponse};

const CHUNK: usize = 64 * 1024;
const LIMIT: Duration = Duration::from_secs(1);

struct CountingAlloc;

thread_local! {
    /// Allocations made on this thread. Per thread, so the tests running
    /// beside one that counts do not add to its figure; `const` so reading it
    /// cannot itself allocate.
    static ALLOCATED: std::cell::Cell<u64> = const { std::cell::Cell::new(0) };
}

fn count_allocation() {
    let _ = ALLOCATED.try_with(|n| n.set(n.get() + 1));
}

// SAFETY: every call forwards to `System` with the arguments it was given; the
// counter neither allocates nor touches the memory.
unsafe impl std::alloc::GlobalAlloc for CountingAlloc {
    unsafe fn alloc(&self, layout: std::alloc::Layout) -> *mut u8 {
        count_allocation();
        std::alloc::System.alloc(layout)
    }
    unsafe fn alloc_zeroed(&self, layout: std::alloc::Layout) -> *mut u8 {
        count_allocation();
        std::alloc::System.alloc_zeroed(layout)
    }
    unsafe fn realloc(&self, ptr: *mut u8, layout: std::alloc::Layout, new_size: usize) -> *mut u8 {
        count_allocation();
        std::alloc::System.realloc(ptr, layout, new_size)
    }
    unsafe fn dealloc(&self, ptr: *mut u8, layout: std::alloc::Layout) {
        std::alloc::System.dealloc(ptr, layout)
    }
}

#[global_allocator]
static COUNTING: CountingAlloc = CountingAlloc;

/// Answers with a stream of `chunk`-byte flushes that never ends, written on
/// a thread of its own the way a PHP worker writes one, and says when the
/// queue closes under it.
struct EndlessStream {
    chunk: usize,
    handed_over: Arc<AtomicUsize>,
    closed: Arc<AtomicBool>,
}

impl ScriptExecutor for EndlessStream {
    fn execute(&self, request: ScriptRequest) -> ExecuteResult {
        request.cancel_state.mark_taken();
        let (mut tx, rx) = stream_queue();
        let handed_over = Arc::clone(&self.handed_over);
        let closed = Arc::clone(&self.closed);
        let size = self.chunk;
        std::thread::spawn(move || {
            let chunk = Bytes::from(vec![b'x'; size]);
            loop {
                match tx.wait_here(size, Duration::from_millis(16), || false) {
                    Ok(room) => room.send(chunk.clone()),
                    Err(NoRoom::Closed) => {
                        closed.store(true, Ordering::SeqCst);
                        return;
                    }
                    Err(_) => return,
                }
                handed_over.fetch_add(1, Ordering::SeqCst);
            }
        });
        ExecuteResult::Immediate(ScriptResponse {
            stream_rx: Some(rx),
            ..ScriptResponse::default()
        })
    }

    fn shutdown(&self) {}
}

async fn start(
    send_timeout: Option<Duration>,
) -> (std::net::SocketAddr, Arc<EndlessStream>, impl Drop) {
    start_with(send_timeout, CHUNK).await
}

async fn start_with(
    send_timeout: Option<Duration>,
    chunk: usize,
) -> (std::net::SocketAddr, Arc<EndlessStream>, impl Drop) {
    let dir = tempfile::TempDir::new().unwrap();
    std::fs::write(dir.path().join("stream.php"), "<?php\n").unwrap();
    let mut config = ServerConfig::new("127.0.0.1:0".to_string(), dir.path().to_path_buf());
    config.send_timeout = send_timeout;
    let stream = Arc::new(EndlessStream {
        chunk,
        handed_over: Arc::default(),
        closed: Arc::default(),
    });
    let executor: Arc<dyn ScriptExecutor> = Arc::clone(&stream) as _;
    let mut dispatcher = EventDispatcher::new();
    dispatcher.freeze();
    let server = Arc::new(Server::new(
        &config,
        &H2Config::default(),
        executor,
        Arc::new(Metrics::new()),
        Arc::new(dispatcher),
        None,
        oxphp::server::compression::Levels::default(),
        512 * 1024,
        None,
        false,
        None,
        false,
        Arc::new(AtomicBool::new(false)),
    ));
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    let accept = tokio::spawn({
        let server = Arc::clone(&server);
        async move {
            while let Ok((tcp, remote)) = listener.accept().await {
                let server = Arc::clone(&server);
                tokio::spawn(async move {
                    let _ = server.handle_connection(tcp, remote).await;
                });
            }
        }
    });
    (addr, stream, Held(server, dir, accept))
}

/// What a test keeps alive while it runs: the server, its document root, and
/// the task accepting its connections, which ends with it.
#[allow(dead_code)]
struct Held(Arc<Server>, tempfile::TempDir, tokio::task::JoinHandle<()>);

impl Drop for Held {
    fn drop(&mut self) {
        self.2.abort();
    }
}

/// An HTTP/1.1 client with a small receive window that has sent its request.
async fn h1_client(addr: std::net::SocketAddr) -> TcpStream {
    let socket = TcpSocket::new_v4().unwrap();
    socket.set_recv_buffer_size(CHUNK as u32).unwrap();
    let mut sock = socket.connect(addr).await.unwrap();
    sock.write_all(b"GET /stream.php HTTP/1.1\r\nHost: localhost\r\n\r\n")
        .await
        .unwrap();
    sock
}

async fn closed_within(stream: &EndlessStream, within: Duration) -> bool {
    let deadline = Instant::now() + within;
    while Instant::now() < deadline {
        if stream.closed.load(Ordering::SeqCst) {
            return true;
        }
        sleep(Duration::from_millis(20)).await;
    }
    stream.closed.load(Ordering::SeqCst)
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_http1_client_that_takes_nothing_loses_its_stream_after_the_limit() {
    let (addr, stream, _server) = start(Some(LIMIT)).await;
    let _sock = h1_client(addr).await;

    // The limit is the client's to use: until it passes, the stream waits.
    assert!(
        !closed_within(&stream, LIMIT / 2).await,
        "ended before the limit"
    );
    assert!(
        stream.handed_over.load(Ordering::SeqCst) > 0,
        "nothing was written"
    );
    assert!(
        closed_within(&stream, LIMIT * 5).await,
        "a client that took nothing for the limit still holds its stream"
    );
}

/// A client that reads in bursts, with pauses shorter than the limit between
/// them.
#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_http1_client_that_reads_in_bursts_keeps_its_stream() {
    let (addr, stream, _server) = start(Some(LIMIT)).await;
    let mut sock = h1_client(addr).await;

    let mut buf = vec![0u8; CHUNK];
    let until = Instant::now() + LIMIT * 3;
    while Instant::now() < until {
        sleep(LIMIT / 3).await;
        let n = timeout(Duration::from_secs(5), sock.read(&mut buf))
            .await
            .unwrap()
            .unwrap();
        assert!(n > 0, "the stream ended under a client that was reading");
        while let Ok(n) = sock.try_read(&mut buf) {
            assert!(n > 0, "the stream ended under a client that was reading");
        }
    }
    assert!(!stream.closed.load(Ordering::SeqCst));
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn without_a_limit_a_client_that_takes_nothing_keeps_its_stream() {
    let (addr, stream, _server) = start(None).await;
    let _sock = h1_client(addr).await;
    assert!(!closed_within(&stream, LIMIT * 3).await);
}

/// An HTTP/2 client that answers the connection's pings but gives the
/// stream no window, so the response body has nowhere to go.
#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_http2_stream_whose_window_stays_shut_is_reset_after_the_limit() {
    let (addr, stream, _server) = start(Some(LIMIT)).await;
    let tcp = TcpStream::connect(addr).await.unwrap();
    let (mut client, conn) = h2::client::Builder::new()
        .initial_window_size(0)
        .handshake::<_, Bytes>(tcp)
        .await
        .unwrap();
    tokio::spawn(async move {
        let _ = conn.await;
    });
    let request = Request::get("http://localhost/stream.php")
        .body(())
        .unwrap();
    let (response, _) = client.send_request(request, true).unwrap();
    let response = timeout(Duration::from_secs(5), response)
        .await
        .unwrap()
        .unwrap();
    let mut body = response.into_body();

    assert!(
        !closed_within(&stream, LIMIT / 2).await,
        "ended before the limit"
    );
    assert!(
        closed_within(&stream, LIMIT * 5).await,
        "a stream whose window stayed shut for the limit still holds its body"
    );
    let end = timeout(Duration::from_secs(5), body.data()).await.unwrap();
    let reason = end
        .and_then(Result::err)
        .and_then(|e| e.reason())
        .expect("the stream ended without a reset");
    assert_eq!(reason, h2::Reason::CANCEL);
}

/// An HTTP/2 client that reads steadily keeps a stream whose flushes are
/// larger than hyper sends of a stream at once: the next flush waits for most
/// of the one before it to go out, which at this pace takes longer than the
/// limit, and the stream is still not idle.
#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn an_http2_client_reading_large_flushes_steadily_keeps_its_stream() {
    const FLUSH: usize = 1024 * 1024;
    const PACE: Duration = Duration::from_millis(50);
    let (addr, stream, _server) = start_with(Some(LIMIT), FLUSH).await;
    let tcp = TcpStream::connect(addr).await.unwrap();
    // As browsers and curl do: Nagle would hold each window update back for
    // the server's delayed ACK, slower than the pace.
    tcp.set_nodelay(true).unwrap();
    let (mut client, conn) = h2::client::Builder::new()
        .initial_window_size(64 * 1024)
        .handshake::<_, Bytes>(tcp)
        .await
        .unwrap();
    tokio::spawn(async move {
        let _ = conn.await;
    });
    let request = Request::get("http://localhost/stream.php")
        .body(())
        .unwrap();
    let (response, _) = client.send_request(request, true).unwrap();
    let response = timeout(Duration::from_secs(5), response)
        .await
        .unwrap()
        .unwrap();
    let mut body = response.into_body();

    // 16 KiB every `PACE`, 320 KiB/s: a flush takes about three times the
    // limit to go out.
    let mut received = 0;
    let mut frames = 0;
    let until = Instant::now() + LIMIT * 4;
    while Instant::now() < until {
        let data = timeout(Duration::from_secs(5), body.data())
            .await
            .expect("no data for 5 s")
            .expect("the stream ended")
            .unwrap_or_else(|e| panic!("after {received} bytes: {e}"));
        received += data.len();
        frames += 1;
        sleep(PACE * data.len() as u32 / (16 * 1024)).await;
        let _ = body.flow_control().release_capacity(data.len());
    }
    assert!(
        received > FLUSH,
        "only {received} bytes in {frames} frames in {:?}: the pace did not reach a second flush",
        LIMIT * 4
    );
    assert!(!stream.closed.load(Ordering::SeqCst));
}

/// Allocations a stream task makes on this thread until it is waiting: one
/// that hands hyper the first frame of a body not in memory, which hyper then
/// holds, as it holds one for a stream whose window is shut.
async fn stream_task_allocations(executor: StreamExecutor) -> u64 {
    let before = ALLOCATED.with(std::cell::Cell::get);
    hyper::rt::Executor::execute(&executor, async {
        let mut response = watch(http::Response::new(ResponseBody::boxed(
            http_body_util::Full::new(Bytes::from_static(b"x")).map_err(|never| match never {}),
        )));
        let _ =
            std::future::poll_fn(|cx| std::pin::Pin::new(response.body_mut()).poll_frame(cx)).await;
        std::future::pending::<()>().await;
    });
    for _ in 0..4 {
        tokio::task::yield_now().await;
    }
    ALLOCATED.with(std::cell::Cell::get) - before
}

/// What timing a stream costs in heap allocations: the count its body needs
/// to report how hyper polls it, and the body wrapped around the one it
/// times. A ceiling: one more fails the test, so it has to be chosen rather
/// than slip in.
#[tokio::test]
async fn timing_a_stream_costs_two_allocations() {
    let timed = StreamExecutor::new(Some(LIMIT));
    let plain = StreamExecutor::new(None);
    // The first of each starts what the runtime starts once: its timer, say.
    stream_task_allocations(timed).await;
    stream_task_allocations(plain).await;
    let extra = stream_task_allocations(timed).await - stream_task_allocations(plain).await;
    assert!(extra <= 2, "timing a stream cost {extra} allocations");
}
