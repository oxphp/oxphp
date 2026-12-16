//! `SEND_TIMEOUT_SECONDS` over HTTP/2: the bound on how long a stream's
//! response body may wait for a client that keeps the stream's flow-control
//! window shut while the connection goes on.
//!
//! The socket's own bound, [`ProgressIo::with_send_timeout`], does not see such
//! a stream: the connection keeps writing — its other streams, its pings — and
//! only this stream waits. hyper polls a stream's body in a task of its own
//! and, holding a chunk h2 has no room for, stops polling the body until it
//! has. h2 has room once the stream's window has more than h2 holds of it and
//! h2 holds less than its send buffer (hyper 1.12: 400 KiB; h2 0.4.17
//! `Stream::capacity`). So the stream's task is run under a timer that ends it
//! once the body, having handed hyper a chunk, has not been polled again for
//! the limit: the task drops the stream, which h2 resets with `CANCEL`, and
//! drops the body, which lets go of what it holds — a PHP stream's queue, a
//! spool file. A body waiting on its own producer — a stream with no event to
//! send — is not a stall.
//!
//! The body hands hyper at most [`PIECE`] at a time. A chunk handed whole —
//! a PHP flush can be megabytes — would hold the next one until most of it
//! had gone out, which a client reading slowly but steadily can take longer
//! than the limit to read. In pieces, the next poll comes once the stream has
//! sent about one piece, so a stream that gets a piece out within the limit
//! is not ended.
//!
//! Only bodies that are not already in memory are timed: they are what holds
//! a resource beyond the bytes.
//!
//! [`ProgressIo::with_send_timeout`]: crate::server::write_progress::ProgressIo::with_send_timeout

use std::cell::Cell;
use std::future::Future;
use std::pin::Pin;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::Arc;
use std::task::{Context, Poll};
use std::time::Duration;

use bytes::Bytes;
use http_body_util::combinators::BoxBody;
use hyper::body::{Body, Frame, SizeHint};

use crate::types::ResponseBody;

/// The executor hyper runs each HTTP/2 stream's task on: tokio's, under the
/// timer above where `send_timeout` is set.
#[derive(Clone, Copy, Debug)]
pub struct StreamExecutor {
    send_timeout: Option<Duration>,
}

impl StreamExecutor {
    pub fn new(send_timeout: Option<Duration>) -> Self {
        Self { send_timeout }
    }
}

impl<F> hyper::rt::Executor<F> for StreamExecutor
where
    F: Future + Send + 'static,
    F::Output: Send + 'static,
{
    fn execute(&self, fut: F) {
        match self.send_timeout {
            None => drop(tokio::spawn(fut)),
            Some(limit) => drop(tokio::spawn(timed(fut, limit))),
        }
    }
}

thread_local! {
    /// True while a timed stream task is polled: a body made then belongs to
    /// that stream.
    static IN_STREAM_TASK: Cell<bool> = const { Cell::new(false) };
    /// What a body made in a stream task's poll hands that task.
    static MADE: Cell<Option<Arc<Polls>>> = const { Cell::new(None) };
}

/// Marks the thread as polling a timed stream task until dropped, a panic
/// out of the poll included.
struct InStreamTask;

impl InStreamTask {
    fn enter() -> Self {
        IN_STREAM_TASK.set(true);
        MADE.set(None);
        InStreamTask
    }
}

impl Drop for InStreamTask {
    fn drop(&mut self) {
        IN_STREAM_TASK.set(false);
    }
}

/// How hyper is polling a timed body. Written and read only within its
/// stream's task.
#[derive(Default)]
struct Polls {
    count: AtomicU64,
    /// The last poll handed hyper a frame, which it is still sending.
    holding: AtomicBool,
}

async fn timed<F: Future>(fut: F, limit: Duration) -> Option<F::Output> {
    let mut fut = std::pin::pin!(fut);
    let mut stall: Option<Stall> = None;
    // In the task's own allocation rather than one of its own; armed only
    // for a timed body, so a stream without one does not read the clock.
    let mut sleep = std::pin::pin!(None::<tokio::time::Sleep>);
    std::future::poll_fn(|cx| {
        let polled = {
            let _in = InStreamTask::enter();
            fut.as_mut().poll(cx)
        };
        if let Poll::Ready(out) = polled {
            return Poll::Ready(Some(out));
        }
        if let Some(polls) = MADE.take() {
            stall = Some(Stall::new(polls, limit));
            sleep.set(Some(tokio::time::sleep(limit)));
        }
        let expired = match (stall.as_mut(), sleep.as_mut().as_pin_mut()) {
            (Some(stall), Some(sleep)) => stall.expired(sleep, cx),
            _ => false,
        };
        if expired {
            tracing::warn!(
                limit_secs = limit.as_secs(),
                "HTTP/2 stream reset: less than 64 KiB of its response went out in \
                 SEND_TIMEOUT_SECONDS"
            );
            return Poll::Ready(None);
        }
        Poll::Pending
    })
    .await
}

struct Stall {
    polls: Arc<Polls>,
    seen: u64,
    limit: Duration,
}

impl Stall {
    fn new(polls: Arc<Polls>, limit: Duration) -> Self {
        Self {
            polls,
            seen: 0,
            limit,
        }
    }

    /// Whether hyper has held a frame of the body for `limit` without polling
    /// it again, `sleep` timing the window. Any other state starts the window
    /// over.
    fn expired(&mut self, mut sleep: Pin<&mut tokio::time::Sleep>, cx: &mut Context<'_>) -> bool {
        let count = self.polls.count.load(Ordering::Relaxed);
        if count != self.seen || !self.polls.holding.load(Ordering::Relaxed) {
            self.seen = count;
            sleep
                .as_mut()
                .reset(tokio::time::Instant::now() + self.limit);
        }
        sleep.poll(cx).is_ready()
    }
}

/// `response`, its body timed when it is made in a timed stream task and is
/// not already in memory. Every other response passes as it is.
pub fn watch(mut response: http::Response<ResponseBody>) -> http::Response<ResponseBody> {
    if !IN_STREAM_TASK.get() || !matches!(response.body(), ResponseBody::Boxed(_)) {
        return response;
    }
    let body = std::mem::replace(response.body_mut(), crate::types::full_body(Bytes::new()));
    let ResponseBody::Boxed(inner) = body else {
        unreachable!("checked above");
    };
    let polls = Arc::new(Polls::default());
    MADE.set(Some(Arc::clone(&polls)));
    *response.body_mut() = ResponseBody::boxed(TimedBody {
        inner,
        polls,
        rest: Bytes::new(),
    });
    response
}

/// The most of a chunk a timed body hands hyper at once: what the stream
/// has to send within the limit to count as taking something. The size a
/// spool file or a file from disk is read in, so their chunks pass whole;
/// smaller pieces cost throughput on a fast client.
pub const PIECE: usize = 64 * 1024;

struct TimedBody {
    inner: BoxBody<Bytes, std::io::Error>,
    polls: Arc<Polls>,
    /// What is left of a chunk larger than [`PIECE`].
    rest: Bytes,
}

impl Body for TimedBody {
    type Data = Bytes;
    type Error = std::io::Error;

    fn poll_frame(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
    ) -> Poll<Option<Result<Frame<Bytes>, std::io::Error>>> {
        let this = self.get_mut();
        let polled = if this.rest.is_empty() {
            match Pin::new(&mut this.inner).poll_frame(cx) {
                Poll::Ready(Some(Ok(frame))) => match frame.into_data() {
                    Ok(mut data) if data.len() > PIECE => {
                        this.rest = data.split_off(PIECE);
                        Poll::Ready(Some(Ok(Frame::data(data))))
                    }
                    Ok(data) => Poll::Ready(Some(Ok(Frame::data(data)))),
                    Err(frame) => Poll::Ready(Some(Ok(frame))),
                },
                other => other,
            }
        } else {
            let piece = this.rest.split_to(this.rest.len().min(PIECE));
            Poll::Ready(Some(Ok(Frame::data(piece))))
        };
        this.polls.count.fetch_add(1, Ordering::Relaxed);
        this.polls.holding.store(
            matches!(polled, Poll::Ready(Some(Ok(_)))),
            Ordering::Relaxed,
        );
        polled
    }

    fn is_end_stream(&self) -> bool {
        self.rest.is_empty() && self.inner.is_end_stream()
    }

    fn size_hint(&self) -> SizeHint {
        let mut hint = self.inner.size_hint();
        let rest = self.rest.len() as u64;
        if let Some(upper) = hint.upper() {
            hint.set_upper(upper + rest);
        }
        hint.set_lower(hint.lower() + rest);
        hint
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use http_body_util::BodyExt;
    use std::sync::atomic::AtomicUsize;

    fn boxed_response() -> http::Response<ResponseBody> {
        http::Response::new(ResponseBody::boxed(
            http_body_util::Full::new(Bytes::from_static(b"x")).map_err(|never| match never {}),
        ))
    }

    #[test]
    fn a_response_made_outside_a_stream_task_is_not_timed() {
        let response = watch(boxed_response());
        assert!(MADE.take().is_none());
        drop(response);
    }

    #[tokio::test]
    async fn a_body_in_memory_is_not_timed() {
        let _in = InStreamTask::enter();
        let _ = watch(http::Response::new(crate::types::full_body(
            Bytes::from_static(b"x"),
        )));
        assert!(MADE.take().is_none());
    }

    /// A task whose body, made in its first poll, hands over one frame and is
    /// then never polled again — what hyper does with a stream whose window
    /// stays shut.
    fn stalled_task(dropped: Arc<AtomicUsize>) -> impl Future<Output = ()> + Send {
        struct Guard(Arc<AtomicUsize>);
        impl Drop for Guard {
            fn drop(&mut self) {
                self.0.fetch_add(1, Ordering::SeqCst);
            }
        }
        async move {
            let _guard = Guard(dropped);
            let mut response = watch(boxed_response());
            let _ = std::future::poll_fn(|cx| Pin::new(response.body_mut()).poll_frame(cx)).await;
            std::future::pending::<()>().await;
        }
    }

    #[tokio::test(start_paused = true)]
    async fn a_stream_whose_body_hyper_holds_for_the_limit_is_ended() {
        let dropped = Arc::new(AtomicUsize::new(0));
        let task = tokio::spawn(timed(
            stalled_task(Arc::clone(&dropped)),
            Duration::from_secs(5),
        ));

        tokio::time::sleep(Duration::from_secs(4)).await;
        assert_eq!(dropped.load(Ordering::SeqCst), 0, "ended before the limit");
        tokio::time::sleep(Duration::from_secs(2)).await;
        assert_eq!(task.await.unwrap(), None);
        assert_eq!(dropped.load(Ordering::SeqCst), 1);
    }

    /// A chunk larger than a piece reaches hyper in pieces, whole and in
    /// order, and the body neither ends nor reports its size short before its
    /// last piece.
    #[tokio::test]
    async fn a_large_chunk_is_handed_over_in_pieces() {
        let _in = InStreamTask::enter();
        let chunk = Bytes::from((0..PIECE * 2 + 100).map(|i| i as u8).collect::<Vec<u8>>());
        let mut response = watch(http::Response::new(ResponseBody::boxed(
            http_body_util::Full::new(chunk.clone()).map_err(|never| match never {}),
        )));
        let body = response.body_mut();
        let mut taken = Vec::new();
        let mut pieces = Vec::new();
        while let Some(frame) = std::future::poll_fn(|cx| Pin::new(&mut *body).poll_frame(cx)).await
        {
            let data = frame.unwrap().into_data().unwrap();
            pieces.push(data.len());
            taken.extend_from_slice(&data);
            let left = (chunk.len() - taken.len()) as u64;
            assert_eq!(
                body.is_end_stream(),
                left == 0,
                "after {} bytes",
                taken.len()
            );
            assert_eq!(
                body.size_hint().exact(),
                Some(left),
                "after {} bytes",
                taken.len()
            );
        }
        assert_eq!(pieces, [PIECE, PIECE, 100]);
        assert_eq!(taken, chunk);
    }

    /// A body with a frame for every poll.
    struct Endless;

    impl Body for Endless {
        type Data = Bytes;
        type Error = std::io::Error;

        fn poll_frame(
            self: Pin<&mut Self>,
            _: &mut Context<'_>,
        ) -> Poll<Option<Result<Frame<Bytes>, std::io::Error>>> {
            Poll::Ready(Some(Ok(Frame::data(Bytes::from_static(b"x")))))
        }
    }

    /// What hyper does with a stream whose window opens now and then: it takes
    /// a frame each time.
    #[tokio::test(start_paused = true)]
    async fn a_stream_whose_body_hyper_keeps_taking_is_not_ended() {
        let task = tokio::spawn(timed(
            async {
                let mut response = watch(http::Response::new(ResponseBody::boxed(Endless)));
                loop {
                    let _ = std::future::poll_fn(|cx| Pin::new(response.body_mut()).poll_frame(cx))
                        .await;
                    tokio::time::sleep(Duration::from_secs(3)).await;
                }
            },
            Duration::from_secs(5),
        ));
        tokio::time::sleep(Duration::from_secs(60)).await;
        assert!(!task.is_finished());
        task.abort();
    }

    #[tokio::test(start_paused = true)]
    async fn a_stream_whose_body_waits_on_its_producer_is_not_ended() {
        let task = tokio::spawn(timed(
            async {
                let (_tx, rx) = crate::php::stream_wait::stream_queue();
                let mut response = watch(http::Response::new(crate::types::stream_body(
                    Bytes::new(),
                    rx,
                    None,
                )));
                std::future::poll_fn(|cx| Pin::new(response.body_mut()).poll_frame(cx)).await;
            },
            Duration::from_secs(5),
        ));
        tokio::time::sleep(Duration::from_secs(60)).await;
        assert!(!task.is_finished());
        task.abort();
    }
}
