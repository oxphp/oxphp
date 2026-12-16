//! How a finished connection's error is classified for the log.
//!
//! A client that stops waiting is the most ordinary event a public server
//! sees, and the line it writes decides whether an operator reads it as their
//! own fault. The error that arrives is hyper's, so the classification is
//! pinned against a real one produced the way production produces it — a
//! complete request, no response yet, and the client closing the socket —
//! rather than against a string that happened to look right.

use std::convert::Infallible;
use std::pin::Pin;
use std::sync::Arc;
use std::task::{Context, Poll};
use std::time::Duration;

use bytes::Bytes;
use http::{Request, Response};
use http_body_util::Full;
use hyper::body::Incoming;
use hyper::service::service_fn;
use hyper_util::rt::TokioIo;
use oxphp::server::write_progress::{ProgressIo, WriteProgress};
use tokio::io::AsyncWriteExt;
use tokio::net::{TcpListener, TcpStream};

/// An accepted socket as the server serves HTTP/1 on it: counted, with the
/// counts its responses wait on before a cut.
fn counted(stream: TcpStream) -> (TokioIo<ProgressIo<TcpStream>>, Arc<WriteProgress>) {
    let progress = WriteProgress::new();
    let io = TokioIo::new(ProgressIo::new(stream, Arc::clone(&progress)));
    (io, progress)
}

/// Serves one connection with a handler that never answers, and returns what
/// `serve_connection` ended with once `abort` has run against it.
///
/// The handler has to outlive the client for the reproduction to be the
/// production one: hyper reports an idle close cleanly, and only a close with
/// a message still owed reaches the error this file is about.
async fn serve_one_and_abort<F, Fut>(abort: F) -> hyper::Result<()>
where
    F: FnOnce(TcpStream) -> Fut,
    Fut: std::future::Future<Output = ()>,
{
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    let (tx, rx) = tokio::sync::oneshot::channel();

    tokio::spawn(async move {
        let (stream, _) = listener.accept().await.unwrap();
        let service = service_fn(|_req: Request<Incoming>| async move {
            // Longer than the whole test: this request is never answered, so
            // the connection still owes a response when the client goes.
            tokio::time::sleep(Duration::from_secs(30)).await;
            Ok::<_, Infallible>(Response::new(Full::new(Bytes::new())))
        });
        let result = hyper::server::conn::http1::Builder::new()
            // Armed so the second case below has a deadline of ours to
            // overrun. It disarms once the header block is complete, so the
            // case that finishes its request is unaffected by it.
            .timer(hyper_util::rt::TokioTimer::new())
            .header_read_timeout(Duration::from_millis(200))
            .serve_connection(TokioIo::new(stream), service)
            .await;
        let _ = tx.send(result);
    });

    let sock = TcpStream::connect(addr).await.unwrap();
    abort(sock).await;
    rx.await.unwrap()
}

/// Sends a complete request, lets the server pick it up, then closes.
async fn request_then_close(mut sock: TcpStream) {
    sock.write_all(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
        .await
        .unwrap();
    sock.flush().await.unwrap();
    // Long enough for hyper to have read the request and handed it to the
    // handler. Closing before that leaves an idle connection, which hyper
    // reports as a clean end and which is not the case under test.
    tokio::time::sleep(Duration::from_millis(100)).await;
    drop(sock);
}

/// The upstream premise the classification rests on, re-derived here rather
/// than taken from hyper's documentation: a client that leaves an unanswered
/// request behind ends the connection with `is_incomplete_message()`.
#[tokio::test]
async fn a_departing_client_ends_the_connection_with_an_incomplete_message() {
    let err = serve_one_and_abort(request_then_close)
        .await
        .expect_err("a client that left mid-request ended the connection cleanly");

    assert!(
        err.is_incomplete_message(),
        "not the error this classification is built on: {err}"
    );
    assert!(
        !err.is_timeout(),
        "a client going away is not a timeout of ours: {err}"
    );
    // Why the text cannot decide it. The only thing separating a client
    // leaving from a fault of the server's used to be whether the message
    // carried the word "timeout", and this one does not.
    assert!(
        !err.to_string().contains("timeout"),
        "the substring rule would have to have caught this: {err}"
    );
}

/// And the classifier reads that error the way the log needs it read — after
/// the trip through the box that `hyper_util`'s connection future puts it in,
/// which is the only form the caller ever sees.
#[tokio::test]
async fn a_departing_client_is_classified_as_gone_not_as_a_fault() {
    let err = serve_one_and_abort(request_then_close).await.unwrap_err();
    let boxed: oxphp::types::BoxError = Box::new(err);

    assert_eq!(
        oxphp::server::classify_connection_end(boxed.as_ref()),
        oxphp::server::ConnectionEnd::ClientGone
    );
}

/// A header the client never finished sending is hyper's own timeout, and it
/// stays a warning: the connection was held open against a deadline of ours.
#[tokio::test]
async fn a_client_that_never_finishes_its_headers_is_a_timeout() {
    let err = serve_one_and_abort(|mut sock| async move {
        // A request line and no terminating blank line, held open past the
        // header-read deadline set below.
        sock.write_all(b"GET / HTTP/1.1\r\nHost: localhost\r\n")
            .await
            .unwrap();
        sock.flush().await.unwrap();
        tokio::time::sleep(Duration::from_millis(400)).await;
        drop(sock);
    })
    .await
    .expect_err("an unfinished header block ended the connection cleanly");

    assert!(err.is_timeout(), "not a timeout: {err}");
    let boxed: oxphp::types::BoxError = Box::new(err);
    assert_eq!(
        oxphp::server::classify_connection_end(boxed.as_ref()),
        oxphp::server::ConnectionEnd::Timeout
    );
}

/// Nothing else is quietened. An error the classifier does not recognise is
/// the server's until someone has looked at it.
#[test]
fn an_unrecognised_error_stays_a_fault() {
    let boxed: oxphp::types::BoxError = "something new".into();
    assert_eq!(
        oxphp::server::classify_connection_end(boxed.as_ref()),
        oxphp::server::ConnectionEnd::Fault
    );
}

/// The I/O half, and the chain walk that reaches it. The error the caller
/// holds is boxed and may carry its real cause a link down — that is why the
/// classifier walks `source()` rather than reading only the head — and a
/// connection the peer reset is that peer leaving however it is wrapped.
#[test]
fn an_io_cause_one_link_down_is_classified_on_its_kind() {
    #[derive(Debug)]
    struct Wrapped(std::io::Error);

    impl std::fmt::Display for Wrapped {
        fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
            write!(f, "error shutting down connection")
        }
    }

    impl std::error::Error for Wrapped {
        fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
            Some(&self.0)
        }
    }

    let classify = |kind: std::io::ErrorKind| {
        let boxed: oxphp::types::BoxError = Box::new(Wrapped(std::io::Error::new(kind, "peer")));
        oxphp::server::classify_connection_end(boxed.as_ref())
    };

    use std::io::ErrorKind::*;
    for kind in [
        ConnectionReset,
        ConnectionAborted,
        BrokenPipe,
        NotConnected,
        UnexpectedEof,
    ] {
        assert_eq!(
            classify(kind),
            oxphp::server::ConnectionEnd::ClientGone,
            "{kind:?} is a peer that went away"
        );
    }
    assert_eq!(
        classify(TimedOut),
        oxphp::server::ConnectionEnd::Timeout,
        "a socket-level timeout is a deadline, not a departure"
    );
    // The wrapper's own text says nothing, so an unrecognised kind must not
    // be quietened by the walk having found *an* I/O error.
    assert_eq!(
        classify(PermissionDenied),
        oxphp::server::ConnectionEnd::Fault,
        "an I/O failure that is not a departure stays the server's"
    );
}

/// The walk is bounded, and this is where the bound lands. A `source()`
/// chain that cycles would otherwise spin the connection's task at full
/// tilt, holding one of `MAX_CONNECTIONS` and never writing the line the
/// classification was computed for — so the walk gives up rather than
/// follows a chain to wherever it goes. A cyclic chain cannot be asserted
/// on without hanging the unbounded version, so the bound is pinned from the
/// other side: a cause deep enough to be past it is not read.
#[test]
fn a_cause_past_the_walks_bound_is_not_read() {
    #[derive(Debug)]
    struct Link(Box<dyn std::error::Error + Send + Sync + 'static>);

    impl std::fmt::Display for Link {
        fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
            write!(f, "link")
        }
    }

    impl std::error::Error for Link {
        fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
            Some(self.0.as_ref())
        }
    }

    // `depth` links of nothing in particular, over a cause the classifier
    // does recognise.
    let chain = |depth: usize| {
        let mut e: Box<dyn std::error::Error + Send + Sync + 'static> = Box::new(
            std::io::Error::new(std::io::ErrorKind::ConnectionReset, "peer"),
        );
        for _ in 0..depth {
            e = Box::new(Link(e));
        }
        let boxed: oxphp::types::BoxError = e;
        oxphp::server::classify_connection_end(boxed.as_ref())
    };

    // Inside the bound the same cause is still found, so the assertion below
    // is about the depth and not about the chain being unreadable.
    assert_eq!(chain(15), oxphp::server::ConnectionEnd::ClientGone);
    assert_eq!(
        chain(16),
        oxphp::server::ConnectionEnd::Fault,
        "the walk followed a chain past the point where it gives up"
    );
}

/// A response cut short on purpose — a stream whose request failed after its
/// headers went out, or one the drain ends — is its body's stream ending in
/// `ResponseCut`. Over HTTP/1.1 hyper then closes the connection without the
/// terminating chunk, which is what tells the client the body is incomplete,
/// and returns the error from the connection. The log must not read that as a
/// fault of the server's: on a drain every open stream ends this way.
#[tokio::test]
async fn a_cut_response_closes_without_the_last_chunk_and_is_not_a_fault() {
    use tokio::io::AsyncReadExt;

    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    let (tx, rx) = tokio::sync::oneshot::channel();
    tokio::spawn(async move {
        let (stream, _) = listener.accept().await.unwrap();
        let (io, progress) = counted(stream);
        let service = service_fn(move |_req: Request<Incoming>| {
            let progress = Arc::clone(&progress);
            async move {
                let (chunks, body) = oxphp::php::stream_wait::stream_queue();
                chunks.finish(Some(Bytes::from_static(b"partial")), true);
                Ok::<_, Infallible>(Response::new(oxphp::types::stream_body(
                    Bytes::new(),
                    body,
                    Some(progress),
                )))
            }
        });
        let result = hyper::server::conn::http1::Builder::new()
            .serve_connection(io, service)
            .await;
        let _ = tx.send(result);
    });

    let mut sock = TcpStream::connect(addr).await.unwrap();
    sock.write_all(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
        .await
        .unwrap();
    let mut received = Vec::new();
    tokio::time::timeout(Duration::from_secs(5), sock.read_to_end(&mut received))
        .await
        .expect("the connection stayed open after the cut")
        .unwrap();
    let received = String::from_utf8_lossy(&received);
    assert!(
        received.contains("partial"),
        "the body before the cut is missing: {received:?}"
    );
    assert!(
        !received.ends_with("0\r\n\r\n"),
        "the body ended as complete: {received:?}"
    );

    let err = rx
        .await
        .unwrap()
        .expect_err("the cut ended the connection cleanly");
    let boxed: oxphp::types::BoxError = Box::new(err);
    assert_eq!(
        oxphp::server::classify_connection_end(boxed.as_ref()),
        oxphp::server::ConnectionEnd::Cut
    );
}

/// A socket that hands the body its last chunk and cut during the first
/// write, which is hyper's flush of the head, so the next poll of the body finds
/// both waiting. hyper buffers the chunk and polls the body again in the same
/// turn: a cut handed over there closes the connection with the chunk still in
/// the write buffer (hyper 1.12 `Dispatcher::poll_write`).
struct TailOnFirstWrite {
    io: TokioIo<ProgressIo<TcpStream>>,
    chunks: Option<oxphp::php::stream_wait::StreamSender>,
}

impl TailOnFirstWrite {
    fn send_tail_and_cut(&mut self) {
        if let Some(chunks) = self.chunks.take() {
            chunks.finish(Some(Bytes::from_static(b"tail")), true);
        }
    }
}

impl hyper::rt::Read for TailOnFirstWrite {
    fn poll_read(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: hyper::rt::ReadBufCursor<'_>,
    ) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().io).poll_read(cx, buf)
    }
}

impl hyper::rt::Write for TailOnFirstWrite {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<std::io::Result<usize>> {
        let this = self.get_mut();
        this.send_tail_and_cut();
        Pin::new(&mut this.io).poll_write(cx, buf)
    }

    fn poll_write_vectored(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        bufs: &[std::io::IoSlice<'_>],
    ) -> Poll<std::io::Result<usize>> {
        let this = self.get_mut();
        this.send_tail_and_cut();
        Pin::new(&mut this.io).poll_write_vectored(cx, bufs)
    }

    fn is_write_vectored(&self) -> bool {
        self.io.is_write_vectored()
    }

    fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().io).poll_flush(cx)
    }

    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().io).poll_shutdown(cx)
    }
}

/// A last chunk and its cut can arrive while hyper writes what came before
/// them — a script that fails right after a flush. The chunk must still reach
/// the client ahead of the cut.
#[tokio::test]
async fn the_chunk_before_a_cut_arriving_mid_write_still_goes_out() {
    use tokio::io::AsyncReadExt;

    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    tokio::spawn(async move {
        let (stream, _) = listener.accept().await.unwrap();
        let (io, progress) = counted(stream);
        let (chunks, body) = oxphp::php::stream_wait::stream_queue();
        let body = std::sync::Mutex::new(Some(body));
        let service = service_fn(move |_req: Request<Incoming>| {
            let body = body.lock().unwrap().take().unwrap();
            let progress = Arc::clone(&progress);
            async move {
                Ok::<_, Infallible>(Response::new(oxphp::types::stream_body(
                    Bytes::from_static(b"head"),
                    body,
                    Some(progress),
                )))
            }
        });
        let io = TailOnFirstWrite {
            io,
            chunks: Some(chunks),
        };
        let _ = hyper::server::conn::http1::Builder::new()
            .serve_connection(io, service)
            .await;
    });

    let mut sock = TcpStream::connect(addr).await.unwrap();
    sock.write_all(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
        .await
        .unwrap();
    let mut received = Vec::new();
    tokio::time::timeout(Duration::from_secs(5), sock.read_to_end(&mut received))
        .await
        .expect("the connection stayed open after the cut")
        .unwrap();
    let received = String::from_utf8_lossy(&received);
    assert!(
        received.contains("tail"),
        "the chunk before the cut is missing: {received:?}"
    );
    assert!(
        !received.ends_with("0\r\n\r\n"),
        "the body ended as complete: {received:?}"
    );
}

/// Over HTTP/2 the same cut resets the stream and leaves the connection up,
/// and the client's next request goes out on the same connection. On an idle
/// runtime, as here, a short write before the cut reaches the client first; a
/// busy one can let the reset discard it.
#[tokio::test]
async fn a_cut_response_resets_its_http2_stream_after_the_data_before_it() {
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    tokio::spawn(async move {
        let (stream, _) = listener.accept().await.unwrap();
        let service = service_fn(|req: Request<Incoming>| async move {
            let (chunks, body) = oxphp::php::stream_wait::stream_queue();
            chunks.finish(
                Some(Bytes::from_static(b"partial")),
                req.uri().path() == "/cut",
            );
            Ok::<_, Infallible>(Response::new(oxphp::types::stream_body(
                Bytes::new(),
                body,
                None,
            )))
        });
        let _ = hyper::server::conn::http2::Builder::new(hyper_util::rt::TokioExecutor::new())
            .serve_connection(TokioIo::new(stream), service)
            .await;
    });

    let tcp = TcpStream::connect(addr).await.unwrap();
    let (mut client, conn) = h2::client::handshake(tcp).await.unwrap();
    tokio::spawn(async move {
        let _ = conn.await;
    });

    let get = |path: &str| {
        Request::get(format!("http://localhost{path}"))
            .body(())
            .unwrap()
    };
    let (response, _) = client.send_request(get("/cut"), true).unwrap();
    let mut body = tokio::time::timeout(Duration::from_secs(5), response)
        .await
        .unwrap()
        .unwrap()
        .into_body();
    let first = body
        .data()
        .await
        .expect("no data")
        .expect("the data before the cut is missing");
    assert_eq!(&first[..], b"partial");
    let end = body.data().await.expect("the stream ended as complete");
    assert!(end.expect_err("the stream ended as complete").is_reset());

    let (response, _) = client.send_request(get("/whole"), true).unwrap();
    let mut body = tokio::time::timeout(Duration::from_secs(5), response)
        .await
        .unwrap()
        .expect("the connection did not survive the reset")
        .into_body();
    let mut whole = Vec::new();
    while let Some(chunk) = body.data().await {
        whole.extend_from_slice(&chunk.expect("an uncut response was reset"));
    }
    assert_eq!(whole, b"partial");
}

/// A last chunk larger than the socket takes at once, as a script's last
/// write can be: 400 KiB, past what a macOS loopback socket took in one flush.
fn large_last_chunk() -> Bytes {
    (0..409_600u32)
        .map(|i| b'a' + (i % 26) as u8)
        .collect::<Vec<u8>>()
        .into()
}

/// Such a chunk still reaches a client that reads whole and ahead of the cut,
/// and the client still sees the cut rather than a complete end.
#[tokio::test]
async fn a_cut_after_a_large_last_chunk_still_closes_without_the_last_chunk() {
    use tokio::io::AsyncReadExt;

    let sent = large_last_chunk();
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    let (tx, rx) = tokio::sync::oneshot::channel();
    let chunk = sent.clone();
    tokio::spawn(async move {
        let (stream, _) = listener.accept().await.unwrap();
        let (io, progress) = counted(stream);
        let service = service_fn(move |_req: Request<Incoming>| {
            let chunk = chunk.clone();
            let progress = Arc::clone(&progress);
            async move {
                let (chunks, body) = oxphp::php::stream_wait::stream_queue();
                chunks.finish(Some(chunk), true);
                Ok::<_, Infallible>(Response::new(oxphp::types::stream_body(
                    Bytes::new(),
                    body,
                    Some(progress),
                )))
            }
        });
        let result = hyper::server::conn::http1::Builder::new()
            .serve_connection(io, service)
            .await;
        let _ = tx.send(result);
    });

    let mut sock = TcpStream::connect(addr).await.unwrap();
    sock.write_all(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
        .await
        .unwrap();
    let mut received = Vec::new();
    // A reset rather than a close still leaves what was read in `received`.
    let _ = tokio::time::timeout(Duration::from_secs(5), sock.read_to_end(&mut received))
        .await
        .expect("the connection stayed open after the cut");

    let head_end = received
        .windows(4)
        .position(|w| w == b"\r\n\r\n")
        .expect("no response head")
        + 4;
    // The chunk on the wire: its size line, its data and the CRLF closing it.
    let size_line = format!("{:x}\r\n", sent.len());
    let framed = [size_line.as_bytes(), &sent[..], b"\r\n"].concat();
    let body = &received[head_end..];
    assert!(
        body == framed,
        "what arrived is not the whole chunk: {} bytes of {}, a prefix: {}",
        body.len(),
        framed.len(),
        framed.starts_with(body)
    );
    assert!(
        !received.ends_with(b"0\r\n\r\n"),
        "the body ended as complete"
    );

    let err = rx
        .await
        .unwrap()
        .expect_err("the cut ended the connection cleanly");
    let boxed: oxphp::types::BoxError = Box::new(err);
    assert_eq!(
        oxphp::server::classify_connection_end(boxed.as_ref()),
        oxphp::server::ConnectionEnd::Cut
    );
}

/// The same over HTTP/2, where the reset drops the frames still queued: the
/// client gets a prefix of the chunk, then the reset, never the stream's end.
#[tokio::test]
async fn a_cut_after_a_large_last_chunk_still_resets_its_http2_stream() {
    let sent = large_last_chunk();
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    let chunk = sent.clone();
    tokio::spawn(async move {
        let (stream, _) = listener.accept().await.unwrap();
        let service = service_fn(move |_req: Request<Incoming>| {
            let chunk = chunk.clone();
            async move {
                let (chunks, body) = oxphp::php::stream_wait::stream_queue();
                chunks.finish(Some(chunk), true);
                Ok::<_, Infallible>(Response::new(oxphp::types::stream_body(
                    Bytes::new(),
                    body,
                    None,
                )))
            }
        });
        let _ = hyper::server::conn::http2::Builder::new(hyper_util::rt::TokioExecutor::new())
            .serve_connection(TokioIo::new(stream), service)
            .await;
    });

    let tcp = TcpStream::connect(addr).await.unwrap();
    let (mut client, conn) = h2::client::handshake(tcp).await.unwrap();
    tokio::spawn(async move {
        let _ = conn.await;
    });
    let request = Request::get("http://localhost/").body(()).unwrap();
    let (response, _) = client.send_request(request, true).unwrap();
    let mut body = tokio::time::timeout(Duration::from_secs(5), response)
        .await
        .unwrap()
        .expect("the reset took the response headers too, as it can on a busy runtime")
        .into_body();

    let mut received = Vec::new();
    let end = tokio::time::timeout(Duration::from_secs(5), async {
        loop {
            match body.data().await {
                Some(Ok(data)) => {
                    let _ = body.flow_control().release_capacity(data.len());
                    received.extend_from_slice(&data);
                }
                Some(Err(e)) => return Some(e),
                None => return None,
            }
        }
    })
    .await
    .expect("the stream stayed open after the cut")
    .expect("the stream ended as complete");
    assert!(end.is_reset(), "not a reset: {end}");
    assert!(
        received.len() <= sent.len() && sent.starts_with(&received),
        "what arrived is not a prefix of the chunk"
    );
}

/// With the connection's progress, an HTTP/2 cut waits while the socket
/// refuses the connection's writes: a client that stops reading for a while,
/// with room in its window for the whole last chunk, gets all of it before the
/// reset. What a window has no room for is another matter — the connection
/// has nothing it may send then, and the reset takes it.
#[tokio::test]
async fn a_cut_waits_for_an_http2_client_that_is_slow_to_read() {
    // Small socket buffers on both sides, so the chunk cannot all sit in them
    // while the client is not reading.
    const SOCKET_BUFFER: u32 = 32 * 1024;
    let sent = large_last_chunk();
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    let chunk = sent.clone();
    tokio::spawn(async move {
        let (stream, _) = listener.accept().await.unwrap();
        let size = SOCKET_BUFFER as libc::c_int;
        // SAFETY: the descriptor is the open socket `stream` owns; setsockopt
        // reads one c_int from `size`, which outlives the call.
        let set = unsafe {
            libc::setsockopt(
                std::os::fd::AsRawFd::as_raw_fd(&stream),
                libc::SOL_SOCKET,
                libc::SO_SNDBUF,
                std::ptr::from_ref(&size).cast(),
                std::mem::size_of::<libc::c_int>() as libc::socklen_t,
            )
        };
        assert_eq!(set, 0);
        stream.set_nodelay(true).unwrap();
        let (io, progress) = counted(stream);
        progress.mark_http2();
        let service = service_fn(move |_req: Request<Incoming>| {
            let chunk = chunk.clone();
            let progress = Arc::clone(&progress);
            async move {
                let (chunks, body) = oxphp::php::stream_wait::stream_queue();
                chunks.finish(Some(chunk), true);
                Ok::<_, Infallible>(Response::new(oxphp::types::stream_body(
                    Bytes::new(),
                    body,
                    Some(progress),
                )))
            }
        });
        let _ = hyper::server::conn::http2::Builder::new(hyper_util::rt::TokioExecutor::new())
            .serve_connection(io, service)
            .await;
    });

    // The client runs on a thread of its own, which it blocks to stop
    // reading its socket at all.
    let client = std::thread::spawn(move || {
        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        runtime.block_on(async move {
            let socket = tokio::net::TcpSocket::new_v4().unwrap();
            socket.set_recv_buffer_size(SOCKET_BUFFER).unwrap();
            let tcp = socket.connect(addr).await.unwrap();
            tcp.set_nodelay(true).unwrap();
            let (mut client, conn) = h2::client::Builder::new()
                .initial_window_size(8 << 20)
                .initial_connection_window_size(8 << 20)
                .handshake::<_, Bytes>(tcp)
                .await
                .unwrap();
            tokio::spawn(async move {
                let _ = conn.await;
            });
            let request = Request::get("http://localhost/").body(()).unwrap();
            let (response, _) = client.send_request(request, true).unwrap();
            let mut body = tokio::time::timeout(Duration::from_secs(5), response)
                .await
                .unwrap()
                .expect("the reset took the response headers")
                .into_body();

            std::thread::sleep(Duration::from_millis(300));

            let mut received = Vec::new();
            let end = tokio::time::timeout(Duration::from_secs(15), async {
                loop {
                    match body.data().await {
                        Some(Ok(data)) => {
                            let _ = body.flow_control().release_capacity(data.len());
                            received.extend_from_slice(&data);
                        }
                        Some(Err(e)) => return Some(e),
                        None => return None,
                    }
                }
            })
            .await
            .expect("the stream stayed open after the cut");
            (received, end)
        })
    });

    let (received, end) = tokio::task::spawn_blocking(move || client.join().unwrap())
        .await
        .unwrap();
    let end = end.expect("the stream ended as complete");
    assert!(end.is_reset(), "not a reset: {end}");
    assert_eq!(
        received.len(),
        sent.len(),
        "the reset discarded the end of the last chunk"
    );
    assert_eq!(received, sent);
}
