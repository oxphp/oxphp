//! What a connection's socket has taken, for a response cut short: whether
//! everything the connection held has reached the socket, and whether the
//! socket is still taking bytes at all.

use std::pin::Pin;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::task::{Context, Poll, Waker};

use futures_util::task::AtomicWaker;
use tokio::io::{AsyncRead, AsyncWrite, ReadBuf};

/// The counts [`ProgressIo`] keeps for one connection.
///
/// Relaxed throughout: each count is read on its own, and a waiter registers
/// before it reads `flushed`, which `AtomicWaker` orders against the wake that
/// follows an increment.
#[derive(Debug, Default)]
pub struct WriteProgress {
    /// Writes the socket took at least one byte of.
    written: AtomicU64,
    /// Flushes that completed.
    flushed: AtomicU64,
    flush_waker: AtomicWaker,
}

impl WriteProgress {
    pub fn new() -> Arc<Self> {
        Arc::new(Self::default())
    }

    /// How many writes the socket has taken bytes of so far.
    pub fn written(&self) -> u64 {
        self.written.load(Ordering::Relaxed)
    }

    /// How many flushes of the socket have completed so far. Over HTTP/1,
    /// hyper flushes its IO only once its write buffer is empty (hyper 1.12,
    /// `proto/h1/io.rs` `Buffered::poll_flush`), and a TLS stream flushes the
    /// socket under it only once it has written out every record it holds
    /// (tokio-rustls 0.26, `common/mod.rs` `Stream::poll_flush`). So a flush
    /// completed after a body chunk went into hyper's buffer means the chunk
    /// has reached the socket.
    pub fn flushed(&self) -> u64 {
        self.flushed.load(Ordering::Relaxed)
    }

    /// Wakes `waker` at the next completed flush. One waiter at a time: a
    /// later call replaces the waker an earlier one left.
    pub fn wake_on_flush(&self, waker: &Waker) {
        self.flush_waker.register(waker);
    }

    fn count_write(&self, written: &Poll<std::io::Result<usize>>) {
        if matches!(written, Poll::Ready(Ok(n)) if *n > 0) {
            self.written.fetch_add(1, Ordering::Relaxed);
        }
    }

    fn count_flush(&self, flushed: &Poll<std::io::Result<()>>) {
        if matches!(flushed, Poll::Ready(Ok(()))) {
            self.flushed.fetch_add(1, Ordering::Relaxed);
            self.flush_waker.wake();
        }
    }
}

/// A connection's socket, counting into a [`WriteProgress`] and otherwise
/// passing every call through. It goes on the socket itself, under TLS: a TLS
/// stream keeps up to 64 KiB of records of its own and writes them out as the
/// client makes room, and those writes are the client's progress too.
#[derive(Debug)]
pub struct ProgressIo<I> {
    inner: I,
    progress: Arc<WriteProgress>,
}

impl<I> ProgressIo<I> {
    pub fn new(inner: I, progress: Arc<WriteProgress>) -> Self {
        Self { inner, progress }
    }
}

impl<I: AsyncRead + Unpin> AsyncRead for ProgressIo<I> {
    fn poll_read(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().inner).poll_read(cx, buf)
    }
}

impl<I: AsyncWrite + Unpin> AsyncWrite for ProgressIo<I> {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<std::io::Result<usize>> {
        let this = self.get_mut();
        let written = Pin::new(&mut this.inner).poll_write(cx, buf);
        this.progress.count_write(&written);
        written
    }

    fn poll_write_vectored(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        bufs: &[std::io::IoSlice<'_>],
    ) -> Poll<std::io::Result<usize>> {
        let this = self.get_mut();
        let written = Pin::new(&mut this.inner).poll_write_vectored(cx, bufs);
        this.progress.count_write(&written);
        written
    }

    fn is_write_vectored(&self) -> bool {
        self.inner.is_write_vectored()
    }

    fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        let this = self.get_mut();
        let flushed = Pin::new(&mut this.inner).poll_flush(cx);
        this.progress.count_flush(&flushed);
        flushed
    }

    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().inner).poll_shutdown(cx)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::AtomicUsize;
    use std::task::Wake;

    /// An IO that answers every write and flush as the test set it.
    struct Scripted {
        /// `None`: the socket is full.
        takes: Option<usize>,
        /// `None`: not done yet; `Some(false)`: failed.
        flush: Option<bool>,
        vectored: bool,
    }

    impl AsyncWrite for Scripted {
        fn poll_write(
            self: Pin<&mut Self>,
            _: &mut Context<'_>,
            _: &[u8],
        ) -> Poll<std::io::Result<usize>> {
            self.takes.map_or(Poll::Pending, |n| Poll::Ready(Ok(n)))
        }

        fn poll_write_vectored(
            self: Pin<&mut Self>,
            _: &mut Context<'_>,
            _: &[std::io::IoSlice<'_>],
        ) -> Poll<std::io::Result<usize>> {
            self.takes.map_or(Poll::Pending, |n| Poll::Ready(Ok(n)))
        }

        fn is_write_vectored(&self) -> bool {
            self.vectored
        }

        fn poll_flush(self: Pin<&mut Self>, _: &mut Context<'_>) -> Poll<std::io::Result<()>> {
            match self.flush {
                None => Poll::Pending,
                Some(true) => Poll::Ready(Ok(())),
                Some(false) => Poll::Ready(Err(std::io::ErrorKind::BrokenPipe.into())),
            }
        }

        fn poll_shutdown(self: Pin<&mut Self>, _: &mut Context<'_>) -> Poll<std::io::Result<()>> {
            Poll::Ready(Ok(()))
        }
    }

    #[derive(Default)]
    struct Wakes(AtomicUsize);

    impl Wake for Wakes {
        fn wake(self: Arc<Self>) {
            self.0.fetch_add(1, Ordering::Relaxed);
        }
    }

    fn io(takes: Option<usize>, flush: Option<bool>) -> (ProgressIo<Scripted>, Arc<WriteProgress>) {
        let progress = WriteProgress::new();
        let io = ProgressIo::new(
            Scripted {
                takes,
                flush,
                vectored: false,
            },
            Arc::clone(&progress),
        );
        (io, progress)
    }

    #[test]
    fn a_flush_counts_and_wakes_only_once_it_completes() {
        let wakes = Arc::new(Wakes::default());
        let waker = Waker::from(Arc::clone(&wakes));
        let mut cx = Context::from_waker(&waker);

        for (flush, counted) in [(None, 0), (Some(false), 0), (Some(true), 1)] {
            let (mut io, progress) = io(Some(1), flush);
            progress.wake_on_flush(&waker);
            let before = wakes.0.load(Ordering::Relaxed);
            let _ = Pin::new(&mut io).poll_flush(&mut cx);
            assert_eq!(progress.flushed(), counted, "flush answering {flush:?}");
            assert_eq!(
                wakes.0.load(Ordering::Relaxed) - before,
                counted as usize,
                "wakes for a flush answering {flush:?}"
            );
        }
    }

    #[test]
    fn a_write_counts_only_when_the_socket_takes_bytes() {
        let waker = Waker::noop();
        let mut cx = Context::from_waker(waker);
        let slices = [std::io::IoSlice::new(b"x")];

        for (takes, counted) in [(None, 0), (Some(0), 0), (Some(1), 2)] {
            let (mut io, progress) = io(takes, Some(true));
            let _ = Pin::new(&mut io).poll_write(&mut cx, b"x");
            let _ = Pin::new(&mut io).poll_write_vectored(&mut cx, &slices);
            assert_eq!(progress.written(), counted, "writes taking {takes:?}");
        }
    }

    #[test]
    fn vectored_writes_are_as_the_inner_io_has_them() {
        for vectored in [false, true] {
            let io = ProgressIo::new(
                Scripted {
                    takes: None,
                    flush: None,
                    vectored,
                },
                WriteProgress::new(),
            );
            assert_eq!(io.is_write_vectored(), vectored);
        }
    }
}
