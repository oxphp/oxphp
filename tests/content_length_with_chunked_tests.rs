//! A request that carries both `Content-Length` and `Transfer-Encoding:
//! chunked` is framed by the chunked coding alone: the length field does not
//! reach the application, and the connection is closed after the response.
//!
//! RFC 9112 section 6.1: a server "MAY reject a request that contains both
//! Content-Length and Transfer-Encoding or process such a request in
//! accordance with the Transfer-Encoding alone", and either way "MUST close
//! the connection after responding to such a request", since the sender is
//! either broken or trying to smuggle a second request past an intermediary
//! that framed the message by its length. Handed to PHP, the length field becomes
//! `$_SERVER['CONTENT_LENGTH']`, a number that is not the size of the body the
//! script reads.
//!
//! Both orders of the two fields are sent, since a parser that reads them one
//! line at a time sees each order differently.
//!
//! Nothing here needs PHP: the executor below answers with the length field it
//! was handed, if any, and the size of the body.

mod common;

use std::net::SocketAddr;
use std::sync::Arc;
use std::time::Duration;

use bytes::Bytes;
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::TcpStream;

use oxphp::events::EventDispatcher;
use oxphp::executor::{ExecuteResult, ScriptExecutor};
use oxphp::metrics::Metrics;
use oxphp::types::{ScriptRequest, ScriptResponse};

/// Answers with `<content-length field or "none">/<body size>`.
struct EchoFraming;

impl ScriptExecutor for EchoFraming {
    fn execute(&self, request: ScriptRequest) -> ExecuteResult {
        request.cancel_state.mark_taken();
        let length = request
            .headers
            .get(http::header::CONTENT_LENGTH)
            .map(|v| String::from_utf8_lossy(v.as_bytes()).into_owned())
            .unwrap_or_else(|| "none".to_owned());
        ExecuteResult::Immediate(ScriptResponse {
            body: Bytes::from(format!("{length}/{}", request.body.len())),
            ..Default::default()
        })
    }

    fn shutdown(&self) {}
}

async fn start() -> (SocketAddr, tempfile::TempDir) {
    let dir = tempfile::TempDir::new().unwrap();
    std::fs::write(dir.path().join("index.php"), "<?php\n").unwrap();

    let mut dispatcher = EventDispatcher::new();
    dispatcher.on(oxphp::handlers::request_id::RequestIdGenerator);

    let (addr, _server) = common::start_test_server_with_executor(
        dir.path(),
        &oxphp::config::H2Config::default(),
        None,
        Arc::new(Metrics::new()),
        dispatcher,
        oxphp::server::compression::Levels::default(),
        Arc::new(EchoFraming),
    )
    .await;
    (addr, dir)
}

/// Writes `request` without asking for the connection to be closed and reads
/// until the server closes it. Returns the status and the body; panics if the
/// connection is still open after the response, which is the keep-alive the
/// RFC forbids here.
async fn send_expecting_close(addr: SocketAddr, request: &str) -> (u16, String) {
    let mut sock = TcpStream::connect(addr).await.unwrap();
    sock.write_all(request.as_bytes()).await.unwrap();
    let mut buf = Vec::new();
    tokio::time::timeout(Duration::from_secs(5), sock.read_to_end(&mut buf))
        .await
        .unwrap_or_else(|_| {
            panic!(
                "connection still open 5s after the request; read so far: {:?}",
                String::from_utf8_lossy(&buf)
            )
        })
        .unwrap();

    let text = String::from_utf8_lossy(&buf).into_owned();
    let split = text.find("\r\n\r\n").expect("no end of response head");
    let status = text
        .split(' ')
        .nth(1)
        .and_then(|code| code.parse().ok())
        .unwrap_or_else(|| panic!("no status in {text:?}"));
    let head = &text[..split];
    let body = &text[split + 4..];
    // The echo is short and has a known length, so the response is either
    // length-framed or one chunk; take the payload out of the chunk if it is.
    let body = if head
        .to_ascii_lowercase()
        .contains("transfer-encoding: chunked")
    {
        body.split("\r\n").nth(1).unwrap_or_default().to_owned()
    } else {
        body.to_owned()
    };
    (status, body)
}

const BODY: &str = "5\r\nhello\r\n0\r\n\r\n";

#[tokio::test]
async fn length_before_chunked_does_not_reach_the_application() {
    let (addr, _dir) = start().await;
    let request = format!(
        "POST /index.php HTTP/1.1\r\n\
         Host: a.example\r\n\
         Content-Length: 3\r\n\
         Transfer-Encoding: chunked\r\n\r\n{BODY}"
    );
    let (status, body) = send_expecting_close(addr, &request).await;
    assert_eq!(status, 200);
    assert_eq!(body, "none/5");
}

#[tokio::test]
async fn chunked_before_length_closes_the_connection() {
    let (addr, _dir) = start().await;
    let request = format!(
        "POST /index.php HTTP/1.1\r\n\
         Host: a.example\r\n\
         Transfer-Encoding: chunked\r\n\
         Content-Length: 3\r\n\r\n{BODY}"
    );
    let (status, body) = send_expecting_close(addr, &request).await;
    assert_eq!(status, 200);
    assert_eq!(body, "none/5");
}
