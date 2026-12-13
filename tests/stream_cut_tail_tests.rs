//! A stream cut short over HTTP/1.1 still delivers what the connection held
//! for it once its client reads, and gives up on a client that stops reading;
//! over HTTP/2 cut streams still end at once.
//!
//! The streams here have the shape of a PHP stream whose request failed: the
//! chunks it wrote, then the cut, all queued before the client reads anything.

mod common;

use std::convert::Infallible;
use std::net::SocketAddr;
use std::sync::Arc;

use bytes::Bytes;
use http::{Request, Response};
use hyper::body::Incoming;
use hyper::service::service_fn;
use hyper_util::rt::TokioIo;
use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::pki_types::{CertificateDer, ServerName, UnixTime};
use rustls::DigitallySignedStruct;
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt, DuplexStream};
use tokio::net::{TcpListener, TcpSocket, TcpStream};
use tokio::time::{sleep, timeout, Duration, Instant};
use tokio_rustls::{TlsAcceptor, TlsConnector};

use oxphp::config::{H2Config, TlsMinVersion};
use oxphp::events::EventDispatcher;
use oxphp::executor::{ExecuteResult, ScriptExecutor};
use oxphp::metrics::Metrics;
use oxphp::server::tls::load_tls_config;
use oxphp::server::write_progress::{ProgressIo, WriteProgress};
use oxphp::types::{
    stream_body, ResponseCut, ScriptRequest, ScriptResponse, StreamChunk, CUT_STALL_LIMIT,
};

const CHUNK: usize = 64 * 1024;
/// 384 KiB in six writes: less than what hyper's HTTP/1 connection holds before
/// it stops taking more of a body (408 KiB or 16 writes in hyper 1.12), so the
/// connection reaches the cut without the client reading anything.
const CHUNKS: usize = 6;

/// The `i`-th chunk: one letter repeated, a different one per chunk, so that a
/// chunk lost or out of place shows in the bytes.
fn chunk(i: usize) -> Bytes {
    Bytes::from(vec![b'a' + i as u8; CHUNK])
}

/// A stream already written in full and cut short.
fn cut_stream() -> tokio::sync::mpsc::Receiver<StreamChunk> {
    let (tx, rx) = tokio::sync::mpsc::channel::<StreamChunk>(CHUNKS + 1);
    for i in 0..CHUNKS {
        tx.try_send(Ok(chunk(i))).unwrap();
    }
    tx.try_send(Err(ResponseCut::error())).unwrap();
    rx
}

/// Every chunk of [`cut_stream`] in its chunked framing, without the last
/// chunk a complete body ends with.
fn framed_stream() -> Vec<u8> {
    (0..CHUNKS)
        .flat_map(|i| {
            [
                format!("{CHUNK:x}\r\n").into_bytes(),
                chunk(i).to_vec(),
                b"\r\n".to_vec(),
            ]
        })
        .flatten()
        .collect()
}

/// The body of an HTTP/1.1 response read to its end, after checking its head.
fn chunked_body(raw: &[u8]) -> &[u8] {
    let head_end = raw
        .windows(4)
        .position(|w| w == b"\r\n\r\n")
        .expect("no response head")
        + 4;
    let head = String::from_utf8_lossy(&raw[..head_end]).to_ascii_lowercase();
    assert!(
        head.starts_with("http/1.1 200") && head.contains("\r\ntransfer-encoding: chunked\r\n"),
        "unexpected response head: {head}"
    );
    &raw[head_end..]
}

fn assert_whole(body: &[u8]) {
    let framed = framed_stream();
    assert!(
        body == framed.as_slice(),
        "the client got {} of the {} bytes the stream wrote before its cut{}",
        body.len(),
        framed.len(),
        if framed.starts_with(body) {
            ", in order"
        } else {
            ", not as a prefix of them"
        }
    );
}

/// Answers every request with [`cut_stream`].
struct CutStreamExecutor;

impl ScriptExecutor for CutStreamExecutor {
    fn execute(&self, request: ScriptRequest) -> ExecuteResult {
        request.cancel_state.mark_taken();
        ExecuteResult::Immediate(ScriptResponse {
            stream_rx: Some(cut_stream()),
            ..ScriptResponse::default()
        })
    }

    fn shutdown(&self) {}
}

async fn start(
    listener: TcpListener,
    tls: Option<tokio_rustls::TlsAcceptor>,
    dir: &tempfile::TempDir,
) -> (SocketAddr, Arc<oxphp::server::Server>) {
    std::fs::write(dir.path().join("stream.php"), "<?php\n").unwrap();
    common::start_test_server_on(
        listener,
        tls,
        dir.path(),
        &H2Config::default(),
        None,
        Arc::new(Metrics::new()),
        EventDispatcher::new(),
        oxphp::server::compression::Levels::default(),
        Arc::new(CutStreamExecutor),
    )
    .await
}

/// Both ends' socket buffers, set small so that the sockets refuse part of
/// the stream until the client reads.
const SOCKET_BUFFER: u32 = 64 * 1024;

/// A listener whose connections take [`SOCKET_BUFFER`] as their send buffer:
/// an accepted socket has the sizes its listener was given.
fn small_send_buffer_listener() -> TcpListener {
    let socket = TcpSocket::new_v4().unwrap();
    socket.set_send_buffer_size(SOCKET_BUFFER).unwrap();
    socket.bind("127.0.0.1:0".parse().unwrap()).unwrap();
    socket.listen(16).unwrap()
}

async fn small_receive_buffer_client(addr: SocketAddr) -> TcpStream {
    let client = TcpSocket::new_v4().unwrap();
    client.set_recv_buffer_size(SOCKET_BUFFER).unwrap();
    client.connect(addr).await.unwrap()
}

/// Asks for the stream, reads nothing until the connection has taken every
/// chunk and the cut, then reads to the end. The end must come well inside
/// the stall limit: a cut that goes only at its limit still delivers the
/// stream, but not by the flush it waits for.
async fn read_late(mut sock: impl AsyncRead + AsyncWrite + Unpin) -> Vec<u8> {
    sock.write_all(b"GET /stream.php HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
        .await
        .unwrap();
    sleep(Duration::from_millis(500)).await;

    let mut raw = Vec::new();
    // A reset, or over TLS a close without `close_notify`, still leaves what
    // was read in `raw`.
    let _ = timeout(CUT_STALL_LIMIT / 2, sock.read_to_end(&mut raw))
        .await
        .expect("the connection stayed open after its client read everything");
    raw
}

/// Through the whole server: the connection hands its progress to the
/// response, and a cut stream reaches a client that reads only after the cut.
/// Cut at once, the response loses what the sockets refused: on macOS
/// loopback, 81 557 of the 393 270 bytes arrive.
#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_cut_http1_stream_reaches_a_client_that_reads_late_whole() {
    let dir = tempfile::TempDir::new().unwrap();
    let (addr, _server) = start(small_send_buffer_listener(), None, &dir).await;

    let raw = read_late(small_receive_buffer_client(addr).await).await;
    assert_whole(chunked_body(&raw));
}

/// Accepts the throwaway certificate the TLS test makes.
#[derive(Debug)]
struct AcceptAnyCert(rustls::crypto::CryptoProvider);

impl ServerCertVerifier for AcceptAnyCert {
    fn verify_server_cert(
        &self,
        _end_entity: &CertificateDer<'_>,
        _intermediates: &[CertificateDer<'_>],
        _server_name: &ServerName<'_>,
        _ocsp_response: &[u8],
        _now: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        Ok(ServerCertVerified::assertion())
    }

    fn verify_tls12_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Ok(HandshakeSignatureValid::assertion())
    }

    fn verify_tls13_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Ok(HandshakeSignatureValid::assertion())
    }

    fn supported_verify_schemes(&self) -> Vec<rustls::SignatureScheme> {
        self.0.signature_verification_algorithms.supported_schemes()
    }
}

/// The server's TLS acceptor on a throwaway `localhost` certificate written
/// to `dir`, and a client connector that accepts it.
fn tls_pair(dir: &std::path::Path) -> (TlsAcceptor, TlsConnector) {
    let certified = rcgen::generate_simple_self_signed(vec!["localhost".to_string()]).unwrap();
    let (cert, key) = (dir.join("cert.pem"), dir.join("key.pem"));
    std::fs::write(&cert, certified.cert.pem()).unwrap();
    std::fs::write(&key, certified.key_pair.serialize_pem()).unwrap();
    let acceptor = load_tls_config(&cert, &key, TlsMinVersion::V12).unwrap();

    let provider = rustls::crypto::ring::default_provider();
    let config = rustls::ClientConfig::builder_with_provider(Arc::new(provider.clone()))
        .with_safe_default_protocol_versions()
        .unwrap()
        .dangerous()
        .with_custom_certificate_verifier(Arc::new(AcceptAnyCert(provider)))
        .with_no_client_auth();
    (acceptor, TlsConnector::from(Arc::new(config)))
}

fn localhost() -> ServerName<'static> {
    ServerName::try_from("localhost").unwrap()
}

/// The same over TLS, where a flush completes only once the connection has
/// written out every TLS record it holds.
#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn a_cut_http1_stream_over_tls_reaches_a_client_that_reads_late_whole() {
    let dir = tempfile::TempDir::new().unwrap();
    let (acceptor, connector) = tls_pair(dir.path());
    let (addr, _server) = start(small_send_buffer_listener(), Some(acceptor), &dir).await;

    let sock = connector
        .connect(localhost(), small_receive_buffer_client(addr).await)
        .await
        .unwrap();

    let raw = read_late(sock).await;
    assert_whole(chunked_body(&raw));
}

/// An in-memory pipe in place of the socket: it holds this much and takes
/// nothing more until the client reads, whatever the platform's buffers.
const PIPE: usize = 16 * 1024;
const REQUEST: &[u8] = b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";

/// Serves one HTTP/1.1 connection over `io`, over TLS with `tls`, the way the
/// server does — its progress counted and handed to the response — and
/// answers with [`cut_stream`].
fn serve_cut_stream(io: DuplexStream, tls: Option<TlsAcceptor>) -> tokio::task::JoinHandle<()> {
    let progress = WriteProgress::new();
    let service = service_fn({
        let progress = Arc::clone(&progress);
        move |_req: Request<Incoming>| {
            let progress = Arc::clone(&progress);
            async move {
                Ok::<_, Infallible>(Response::new(stream_body(
                    Bytes::new(),
                    cut_stream(),
                    Some(progress),
                )))
            }
        }
    });
    tokio::spawn(async move {
        let mut builder = hyper::server::conn::http1::Builder::new();
        builder.writev(true);
        let socket = ProgressIo::new(io, progress);
        let _ = match tls {
            None => {
                builder
                    .serve_connection(TokioIo::new(socket), service)
                    .await
            }
            Some(acceptor) => {
                let tls = acceptor.accept(socket).await.unwrap();
                builder.serve_connection(TokioIo::new(tls), service).await
            }
        };
    })
}

/// Reads `stream` to its end in 8 KiB pieces, one every three tenths of the
/// stall limit, and checks that the reading outlasted the limit twice over.
/// The rustls client reads the socket again only once it has handed out all
/// the plaintext it holds, a 16 KiB record's worth, so over TLS at this pace
/// the socket takes bytes about every six tenths of the limit.
async fn read_slowly(mut stream: impl AsyncRead + Unpin) -> Vec<u8> {
    let started = Instant::now();
    let mut raw = Vec::new();
    let mut piece = vec![0u8; 8 * 1024];
    loop {
        sleep(CUT_STALL_LIMIT * 3 / 10).await;
        // A close without `close_notify` over TLS ends the reading too.
        let n = stream.read(&mut piece).await.unwrap_or(0);
        if n == 0 {
            break;
        }
        raw.extend_from_slice(&piece[..n]);
    }
    assert!(
        started.elapsed() > 2 * CUT_STALL_LIMIT,
        "the client read the stream in {:?}, too fast to outlast the limit",
        started.elapsed()
    );
    raw
}

/// The cut waits for a client that has not read yet, however long short of
/// the stall limit, and goes once the client has read everything before it.
#[tokio::test(start_paused = true)]
async fn a_cut_waits_while_its_client_reads_nothing_yet() {
    let (mut client, server) = tokio::io::duplex(PIPE);
    let connection = serve_cut_stream(server, None);
    client.write_all(REQUEST).await.unwrap();

    sleep(CUT_STALL_LIMIT - Duration::from_secs(1)).await;
    assert!(
        !connection.is_finished(),
        "the connection closed while it still held what its client had not read"
    );

    let mut raw = Vec::new();
    timeout(Duration::from_millis(1), client.read_to_end(&mut raw))
        .await
        .expect("the connection stayed open after its client read everything")
        .unwrap();
    assert_whole(chunked_body(&raw));
}

/// A client that takes nothing more ends the wait: no sooner than a whole
/// stall limit after the cut, and by two of them, the first of which may have
/// begun with the socket still taking bytes.
#[tokio::test(start_paused = true)]
async fn a_cut_goes_once_its_client_takes_nothing_for_the_stall_limit() {
    let (mut client, server) = tokio::io::duplex(PIPE);
    let connection = serve_cut_stream(server, None);
    client.write_all(REQUEST).await.unwrap();

    let started = Instant::now();
    timeout(3 * CUT_STALL_LIMIT, connection)
        .await
        .expect("a cut kept waiting on a client that took nothing")
        .unwrap();
    let waited = started.elapsed();
    assert!(
        waited >= CUT_STALL_LIMIT && waited <= 2 * CUT_STALL_LIMIT,
        "the cut went after {waited:?}"
    );

    let mut raw = Vec::new();
    client.read_to_end(&mut raw).await.unwrap();
    let body = chunked_body(&raw);
    let framed = framed_stream();
    assert!(
        body.len() < framed.len() && framed.starts_with(body),
        "the client got {} of {} bytes, expected a prefix of them",
        body.len(),
        framed.len()
    );
}

/// The wait has no total bound: it lasts as long as the client reads often
/// enough that the socket takes bytes within every stall limit.
#[tokio::test(start_paused = true)]
async fn a_cut_waits_as_long_as_its_client_keeps_reading() {
    let (mut client, server) = tokio::io::duplex(PIPE);
    let _connection = serve_cut_stream(server, None);
    client.write_all(REQUEST).await.unwrap();

    assert_whole(chunked_body(&read_slowly(client).await));
}

/// The same over TLS, where the TLS stream takes hyper's last bytes into
/// records of its own and writes those to the socket as the client makes room.
#[tokio::test(start_paused = true)]
async fn a_cut_over_tls_waits_as_long_as_its_client_keeps_reading() {
    let dir = tempfile::TempDir::new().unwrap();
    let (acceptor, connector) = tls_pair(dir.path());
    let (client, server) = tokio::io::duplex(PIPE);
    let _connection = serve_cut_stream(server, Some(acceptor));
    let mut client = connector.connect(localhost(), client).await.unwrap();
    client.write_all(REQUEST).await.unwrap();

    assert_whole(chunked_body(&read_slowly(client).await));
}

/// Two HTTP/2 streams of one connection cut at the same moment both end at
/// once.
#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn cut_http2_streams_of_one_connection_end_without_waiting() {
    let dir = tempfile::TempDir::new().unwrap();
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let (addr, _server) = start(listener, None, &dir).await;

    let tcp = TcpStream::connect(addr).await.unwrap();
    let (client, conn) = h2::client::handshake(tcp).await.unwrap();
    tokio::spawn(async move {
        let _ = conn.await;
    });

    let started = Instant::now();
    let streams = (0..2).map(|_| {
        let mut client = client.clone();
        async move {
            let request = Request::get("http://localhost/stream.php")
                .body(())
                .unwrap();
            let (response, _) = client.send_request(request, true).unwrap();
            let Ok(response) = response.await else {
                // A reset that took the headers too still ends the stream.
                return;
            };
            let mut body = response.into_body();
            while let Some(Ok(data)) = body.data().await {
                let _ = body.flow_control().release_capacity(data.len());
            }
        }
    });
    timeout(
        Duration::from_secs(30),
        futures_util::future::join_all(streams),
    )
    .await
    .expect("an HTTP/2 stream cut short never ended");
    assert!(
        started.elapsed() < Duration::from_secs(3),
        "two HTTP/2 streams cut short took {:?} to end",
        started.elapsed()
    );
}
