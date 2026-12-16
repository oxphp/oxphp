//! A stream's chunk queue, and waiting on a PHP thread for room in it.
//!
//! A stream's flush hands its output to a queue that the connection drains as
//! the client reads. The queue holds at most [`STREAM_QUEUE_BYTES`] of output
//! its client has not taken; a chunk counts its length there, and no less than
//! [`MIN_CHUNK_WEIGHT`], so a stream of small events holds at most 64 chunks.
//! A flush larger than the bound counts as the bound and waits for an empty
//! queue to go in alone. The tail a stream ends with counts nothing.
//!
//! When the queue is full the flush has to wait, and it does so one of two
//! ways. Where its request can be parked, it is, so that the worker runs its
//! other requests meanwhile: `StreamSender::try_room` arms a wait for the room
//! and hands back a descriptor that turns readable once that wait ends, for
//! the worker's scheduler to resume the request on — at once, as it resumes a
//! request waiting on a socket. Where the request cannot be parked,
//! `StreamSender::wait_here` blocks the thread instead. A wait that only ends
//! when room appears ends never for a client that has stopped reading — while
//! the request it holds may meanwhile have been told to end. So the blocking
//! wait also stops when its caller says to, which it is asked at least every
//! `interval`; a parked request's caller sets a time limit on the park for the
//! same reason.
//!
//! The stream ends as its sender says: complete, or cut short. A sender gone
//! without saying — the request holding it was torn down before it finished
//! its response — ends the stream cut short, so no client takes part of a
//! response for the whole of it.
//!
//! Polled by hand rather than through a runtime: a semaphore's acquire needs
//! no runtime to make progress, and a wait with a runtime timer in it panics
//! if the runtime has shut down first — on a PHP thread, inside a SAPI
//! callback, which is an abort.

use std::future::Future;
use std::os::fd::RawFd;
use std::pin::{pin, Pin};
use std::sync::Arc;
use std::task::{Context, Poll, Wake, Waker};
use std::thread::Thread;
use std::time::Duration;

use bytes::Bytes;
use tokio::sync::mpsc::{UnboundedReceiver, UnboundedSender};
use tokio::sync::{
    AcquireError, OwnedSemaphorePermit, Semaphore, SemaphorePermit, TryAcquireError,
};

use crate::types::{ResponseCut, StreamChunk};

/// Output one stream may have queued that its client has not taken yet.
pub const STREAM_QUEUE_BYTES: u32 = 1 << 20;

/// The least a chunk counts against [`STREAM_QUEUE_BYTES`].
pub const MIN_CHUNK_WEIGHT: u32 = 16 << 10;

/// What a chunk of `len` bytes counts against the queue's bound. Never more
/// than the bound, so a chunk larger than it is still sent, alone.
fn weight(len: usize) -> u32 {
    len.clamp(MIN_CHUNK_WEIGHT as usize, STREAM_QUEUE_BYTES as usize) as u32
}

enum Item {
    /// Output, and what it holds of the queue's room until the body takes it.
    Data {
        bytes: Bytes,
        weight: u32,
    },
    End,
    Cut,
}

/// A new stream's queue: the sender a PHP thread flushes into, and the
/// receiver its response body reads.
pub fn stream_queue() -> (StreamSender, StreamReceiver) {
    let (tx, rx) = tokio::sync::mpsc::unbounded_channel();
    let room = Arc::new(Semaphore::new(STREAM_QUEUE_BYTES as usize));
    (
        StreamSender {
            tx,
            room: Arc::clone(&room),
            signal: None,
            armed: None,
        },
        StreamReceiver {
            rx,
            room,
            done: false,
        },
    )
}

/// The chunks of a stream, in order, ending as its sender ended it: `None`
/// for a stream finished complete, an `Err` carrying [`ResponseCut`] for one
/// cut short, or whose sender went without finishing it. Taking a chunk gives
/// its room back to the sender.
pub struct StreamReceiver {
    rx: UnboundedReceiver<Item>,
    room: Arc<Semaphore>,
    done: bool,
}

impl futures_util::Stream for StreamReceiver {
    type Item = StreamChunk;

    fn poll_next(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Option<StreamChunk>> {
        let this = self.get_mut();
        if this.done {
            return Poll::Ready(None);
        }
        let item = std::task::ready!(this.rx.poll_recv(cx));
        Poll::Ready(match item {
            Some(Item::Data { bytes, weight }) => {
                this.room.add_permits(weight as usize);
                Some(Ok(bytes))
            }
            Some(Item::End) => {
                this.done = true;
                None
            }
            Some(Item::Cut) | None => {
                this.done = true;
                Some(Err(ResponseCut::error()))
            }
        })
    }
}

impl Drop for StreamReceiver {
    /// The client has gone: a flush waiting for room, or one to come, finds
    /// the queue closed rather than full.
    fn drop(&mut self) {
        self.room.close();
    }
}

/// Why there is no room for a chunk.
#[derive(Debug, PartialEq, Eq)]
pub enum NoRoom {
    /// The receiver is gone: the client has left.
    Closed,
    /// The caller's `stop` answered true.
    Stopped,
    /// None yet, and a wait for it is armed. Carries the descriptor that turns
    /// readable once the wait ends — or `None` when no descriptor could be
    /// made, and the caller has to look again on a timer of its own.
    Full(Option<RawFd>),
}

/// Room in the queue for one chunk, taken, so the send that follows cannot
/// find it gone. Dropped unsent, it is given back.
pub struct Room<'a> {
    tx: &'a UnboundedSender<Item>,
    permit: Permit<'a>,
}

enum Permit<'a> {
    /// Free when asked for.
    Free(SemaphorePermit<'a>),
    /// Waited for.
    Reserved(OwnedSemaphorePermit),
}

impl Room<'_> {
    pub fn send(self, bytes: Bytes) {
        let weight = match self.permit {
            Permit::Free(permit) => {
                let n = permit.num_permits();
                permit.forget();
                n
            }
            Permit::Reserved(permit) => {
                let n = permit.num_permits();
                permit.forget();
                n
            }
        };
        // Fails only with the receiver gone, which closed the room as well.
        let _ = self.tx.send(Item::Data {
            bytes,
            weight: weight as u32,
        });
    }
}

/// What a parked flush waits on: a descriptor that turns readable when the
/// wait for room it belongs to is woken. A descriptor rather than a flag,
/// because the scheduler a request is parked with waits on descriptors, and
/// wakes for one at once. One `eventfd` on Linux, a socket pair elsewhere.
struct RoomSignal {
    #[cfg(target_os = "linux")]
    event: std::fs::File,
    #[cfg(not(target_os = "linux"))]
    read: std::os::unix::net::UnixStream,
    #[cfg(not(target_os = "linux"))]
    write: std::os::unix::net::UnixStream,
}

#[cfg(target_os = "linux")]
impl RoomSignal {
    fn new() -> std::io::Result<Self> {
        use std::os::fd::FromRawFd;
        // SAFETY: eventfd takes no pointers.
        let fd = unsafe { libc::eventfd(0, libc::EFD_NONBLOCK | libc::EFD_CLOEXEC) };
        if fd < 0 {
            return Err(std::io::Error::last_os_error());
        }
        // SAFETY: `fd` was just returned by eventfd, and nothing else owns it.
        let event = unsafe { std::fs::File::from_raw_fd(fd) };
        Ok(Self { event })
    }

    fn fd(&self) -> RawFd {
        std::os::fd::AsRawFd::as_raw_fd(&self.event)
    }

    /// Take what earlier wakes wrote, so that the descriptor turns readable
    /// again only for a wake made after this.
    fn clear(&self) {
        // One read takes the whole count.
        let mut count = [0u8; 8];
        let _ = std::io::Read::read(&mut &self.event, &mut count);
    }

    fn notify(&self) {
        // Adds to the count; it cannot reach the limit that refuses a write.
        let _ = std::io::Write::write(&mut &self.event, &1u64.to_ne_bytes());
    }
}

#[cfg(not(target_os = "linux"))]
impl RoomSignal {
    fn new() -> std::io::Result<Self> {
        let (read, write) = std::os::unix::net::UnixStream::pair()?;
        read.set_nonblocking(true)?;
        write.set_nonblocking(true)?;
        Ok(Self { read, write })
    }

    fn fd(&self) -> RawFd {
        std::os::fd::AsRawFd::as_raw_fd(&self.read)
    }

    /// Take what earlier wakes wrote, so that the descriptor turns readable
    /// again only for a wake made after this.
    fn clear(&self) {
        let mut buf = [0u8; 64];
        while matches!(std::io::Read::read(&mut &self.read, &mut buf), Ok(n) if n > 0) {}
    }

    fn notify(&self) {
        // A write that finds no space finds the descriptor readable already.
        let _ = std::io::Write::write(&mut &self.write, &[1]);
    }
}

impl Wake for RoomSignal {
    fn wake(self: Arc<Self>) {
        self.notify();
    }

    fn wake_by_ref(self: &Arc<Self>) {
        self.notify();
    }
}

type Acquire = Pin<Box<dyn Future<Output = Result<OwnedSemaphorePermit, AcquireError>> + Send>>;

/// A wait for room, armed by a flush that found none.
struct Armed {
    acquire: Acquire,
    weight: u32,
    signal: Arc<RoomSignal>,
}

/// A stream's chunk sender, and the wait for room its last flush left armed.
pub struct StreamSender {
    tx: UnboundedSender<Item>,
    room: Arc<Semaphore>,
    /// Made the first time the queue is found full and kept for the rest of
    /// the stream, so a client that keeps the queue full costs no new
    /// descriptor on each wait. `None` until then, and while one cannot be
    /// made.
    signal: Option<Arc<RoomSignal>>,
    /// While a wait is armed, room is looked for through it: the next room to
    /// free goes to it first.
    armed: Option<Armed>,
}

impl StreamSender {
    /// Whether the receiver is gone: the client has left.
    pub fn is_closed(&self) -> bool {
        self.tx.is_closed()
    }

    /// End the stream after `tail`, complete or cut short. Neither waits for
    /// room: the request ending it does not wait for its client, and `tail`
    /// is output it holds already.
    pub fn finish(self, tail: Option<Bytes>, cut: bool) {
        if let Some(bytes) = tail {
            let _ = self.tx.send(Item::Data { bytes, weight: 0 });
        }
        let _ = self.tx.send(if cut { Item::Cut } else { Item::End });
    }

    /// Room for a chunk of `len` bytes if there is some now. Otherwise a wait
    /// for it is armed, or kept if one for the same room already is, and
    /// `NoRoom::Full` names the descriptor that turns readable once the wait
    /// ends: with room, or with the receiver gone, which is what the next call
    /// then returns. A call that finds the wait still going — the caller
    /// looked early — returns the same descriptor again.
    pub fn try_room(&mut self, len: usize) -> Result<Room<'_>, NoRoom> {
        let weight = weight(len);
        let mut armed = match self.armed.take() {
            Some(armed) if armed.weight == weight => armed,
            _ => {
                match self.room.try_acquire_many(weight) {
                    Ok(permit) => {
                        return Ok(Room {
                            tx: &self.tx,
                            permit: Permit::Free(permit),
                        })
                    }
                    Err(TryAcquireError::Closed) => return Err(NoRoom::Closed),
                    Err(TryAcquireError::NoPermits) => {}
                }
                if self.signal.is_none() {
                    self.signal = RoomSignal::new().ok().map(Arc::new);
                }
                let Some(signal) = &self.signal else {
                    return Err(NoRoom::Full(None));
                };
                Armed {
                    acquire: Box::pin(Arc::clone(&self.room).acquire_many_owned(weight)),
                    weight,
                    signal: Arc::clone(signal),
                }
            }
        };
        // Emptied before the poll and never after it: the poll is what
        // registers the wake, so whatever a wake writes from then on is still
        // there for the caller's wait to find.
        armed.signal.clear();
        let waker = Waker::from(Arc::clone(&armed.signal));
        match armed
            .acquire
            .as_mut()
            .poll(&mut Context::from_waker(&waker))
        {
            Poll::Ready(Ok(permit)) => Ok(Room {
                tx: &self.tx,
                permit: Permit::Reserved(permit),
            }),
            Poll::Ready(Err(_)) => Err(NoRoom::Closed),
            Poll::Pending => {
                let fd = armed.signal.fd();
                self.armed = Some(armed);
                Err(NoRoom::Full(Some(fd)))
            }
        }
    }

    /// Block the calling thread for room for a chunk of `len` bytes, as
    /// `wait_for_room` describes. A wait `try_room` armed goes first: it is
    /// ahead in line for the next room to free, which would go to a wake
    /// nobody is waiting for.
    pub fn wait_here(
        &mut self,
        len: usize,
        interval: Duration,
        stop: impl FnMut() -> bool,
    ) -> Result<Room<'_>, NoRoom> {
        self.armed = None;
        let permit = wait_for_room(&self.room, weight(len), interval, stop)?;
        Ok(Room {
            tx: &self.tx,
            permit: Permit::Free(permit),
        })
    }
}

struct Unpark(Thread);

impl Wake for Unpark {
    fn wake(self: Arc<Self>) {
        self.0.unpark();
    }

    fn wake_by_ref(self: &Arc<Self>) {
        self.0.unpark();
    }
}

/// Block the calling thread until `room` has `weight` free, it is closed, or
/// `stop` answers true. `stop` is asked after every wake that brought no room,
/// and no more than `interval` apart; room that appears wakes the thread at
/// once.
///
/// On room, returns the permit for it, so the send that follows cannot find it
/// taken.
fn wait_for_room(
    room: &Semaphore,
    weight: u32,
    interval: Duration,
    mut stop: impl FnMut() -> bool,
) -> Result<SemaphorePermit<'_>, NoRoom> {
    let waker = Waker::from(Arc::new(Unpark(std::thread::current())));
    let mut cx = Context::from_waker(&waker);
    let mut acquire = pin!(room.acquire_many(weight));
    loop {
        match acquire.as_mut().poll(&mut cx) {
            Poll::Ready(Ok(permit)) => return Ok(permit),
            Poll::Ready(Err(_)) => return Err(NoRoom::Closed),
            Poll::Pending => {}
        }
        if stop() {
            return Err(NoRoom::Stopped);
        }
        std::thread::park_timeout(interval);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use futures_util::StreamExt;
    use std::sync::atomic::{AtomicUsize, Ordering};
    use std::time::Instant;

    const SMALL: usize = 10;
    const FULL: usize = STREAM_QUEUE_BYTES as usize;

    fn take(rx: &mut StreamReceiver) -> Option<Result<Bytes, String>> {
        futures_util::FutureExt::now_or_never(rx.next())
            .expect("an item is ready")
            .map(|chunk| chunk.map_err(|e| e.to_string()))
    }

    fn send(stream: &mut StreamSender, bytes: &'static [u8]) {
        stream
            .try_room(bytes.len())
            .ok()
            .unwrap()
            .send(Bytes::from_static(bytes));
    }

    /// A queue its first chunk fills: a chunk as large as the bound.
    fn full_stream() -> (StreamSender, StreamReceiver) {
        let (mut stream, rx) = stream_queue();
        stream
            .try_room(FULL)
            .ok()
            .unwrap()
            .send(Bytes::from(vec![0u8; FULL]));
        (stream, rx)
    }

    #[test]
    fn a_chunk_counts_its_length_and_no_less_than_the_least() {
        assert_eq!(weight(0), MIN_CHUNK_WEIGHT);
        assert_eq!(weight(SMALL), MIN_CHUNK_WEIGHT);
        assert_eq!(weight(100_000), 100_000);
        assert_eq!(weight(FULL * 8), STREAM_QUEUE_BYTES);
    }

    #[test]
    fn the_queue_holds_bytes_not_chunks() {
        let (mut stream, mut rx) = stream_queue();
        let chunk = 256 << 10;
        for _ in 0..4 {
            stream
                .try_room(chunk)
                .ok()
                .unwrap()
                .send(Bytes::from(vec![1u8; chunk]));
        }
        assert!(matches!(stream.try_room(chunk), Err(NoRoom::Full(_))));

        assert_eq!(take(&mut rx).unwrap().unwrap().len(), chunk);
        assert!(stream.try_room(chunk).is_ok());
    }

    #[test]
    fn small_chunks_fill_it_at_the_least_weight() {
        let (mut stream, _rx) = stream_queue();
        let fit = (STREAM_QUEUE_BYTES / MIN_CHUNK_WEIGHT) as usize;
        for _ in 0..fit {
            send(&mut stream, b"data: x\n\n");
        }
        assert!(matches!(stream.try_room(SMALL), Err(NoRoom::Full(_))));
    }

    #[test]
    fn a_chunk_larger_than_the_bound_goes_alone() {
        let (mut stream, mut rx) = stream_queue();
        let big = FULL * 3;
        stream
            .try_room(big)
            .ok()
            .unwrap()
            .send(Bytes::from(vec![2u8; big]));
        assert!(matches!(stream.try_room(SMALL), Err(NoRoom::Full(_))));
        assert_eq!(take(&mut rx).unwrap().unwrap().len(), big);
        assert!(stream.try_room(SMALL).is_ok());
    }

    #[test]
    fn room_dropped_unsent_is_given_back() {
        let (mut stream, _rx) = stream_queue();
        drop(stream.try_room(FULL).ok().unwrap());
        assert!(stream.try_room(FULL).is_ok());
    }

    #[test]
    fn a_finished_stream_ends_complete_after_its_tail() {
        let (stream, mut rx) = full_stream();
        // The tail does not wait for room the queue has not got.
        stream.finish(Some(Bytes::from_static(b"tail")), false);
        assert_eq!(take(&mut rx).unwrap().unwrap().len(), FULL);
        assert_eq!(take(&mut rx), Some(Ok(Bytes::from_static(b"tail"))));
        assert_eq!(take(&mut rx), None);
        assert_eq!(take(&mut rx), None);
    }

    #[test]
    fn a_cut_stream_ends_with_the_cut_after_its_tail() {
        let (stream, mut rx) = stream_queue();
        stream.finish(Some(Bytes::from_static(b"tail")), true);
        assert_eq!(take(&mut rx), Some(Ok(Bytes::from_static(b"tail"))));
        assert_eq!(take(&mut rx), Some(Err("response cut short".into())));
        assert_eq!(take(&mut rx), None);
    }

    #[test]
    fn a_sender_gone_without_finishing_cuts_the_stream() {
        let (mut stream, mut rx) = stream_queue();
        send(&mut stream, b"partial");
        drop(stream);
        assert_eq!(take(&mut rx), Some(Ok(Bytes::from_static(b"partial"))));
        assert_eq!(take(&mut rx), Some(Err("response cut short".into())));
        assert_eq!(take(&mut rx), None);
    }

    #[test]
    fn a_stream_ends_with_its_armed_wait() {
        let (mut stream, mut rx) = full_stream();
        armed_fd(&mut stream);
        drop(stream);
        assert_eq!(take(&mut rx).unwrap().unwrap().len(), FULL);
        assert_eq!(take(&mut rx), Some(Err("response cut short".into())));
    }

    #[test]
    fn room_already_there_is_taken_without_asking_stop() {
        let (stream, _rx) = stream_queue();
        let permit = wait_for_room(
            &stream.room,
            MIN_CHUNK_WEIGHT,
            Duration::from_secs(5),
            || panic!("asked to stop"),
        );
        assert_eq!(permit.unwrap().num_permits(), MIN_CHUNK_WEIGHT as usize);
    }

    #[test]
    fn room_made_by_the_reader_wakes_the_wait_at_once() {
        let (mut stream, mut rx) = full_stream();
        let reader = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(50));
            let rt = tokio::runtime::Builder::new_current_thread()
                .build()
                .unwrap();
            let first = rt.block_on(rx.next());
            (first.map(|c| c.unwrap().len()), rt.block_on(rx.next()))
        });

        // An interval far longer than the test: only the wake can end the wait.
        let started = Instant::now();
        let room = stream
            .wait_here(SMALL, Duration::from_secs(30), || false)
            .ok()
            .unwrap();
        assert!(started.elapsed() < Duration::from_secs(5));
        room.send(Bytes::from_static(b"seven"));

        let (first, second) = reader.join().unwrap();
        assert_eq!(first, Some(FULL));
        assert_eq!(second.unwrap().unwrap(), Bytes::from_static(b"seven"));
    }

    #[test]
    fn a_reader_that_leaves_ends_the_wait_as_closed() {
        let (mut stream, rx) = full_stream();
        let reader = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(50));
            drop(rx);
        });

        let end = stream
            .wait_here(SMALL, Duration::from_secs(30), || false)
            .err()
            .unwrap();
        assert_eq!(end, NoRoom::Closed);
        reader.join().unwrap();
    }

    #[test]
    fn stop_is_asked_again_while_nothing_moves() {
        let (mut stream, _rx) = full_stream();
        let asked = AtomicUsize::new(0);

        // Nothing wakes this wait but its interval, so each question after the
        // first is one the interval brought.
        let end = stream
            .wait_here(SMALL, Duration::from_millis(5), || {
                asked.fetch_add(1, Ordering::Relaxed) == 3
            })
            .err()
            .unwrap();

        assert_eq!(end, NoRoom::Stopped);
        assert_eq!(asked.load(Ordering::Relaxed), 4);
    }

    #[test]
    fn a_wait_that_stopped_leaves_the_queue_as_it_was() {
        let (mut stream, mut rx) = full_stream();
        assert_eq!(
            stream
                .wait_here(SMALL, Duration::from_millis(1), || true)
                .err(),
            Some(NoRoom::Stopped)
        );
        // Its place in the line for the next room went with it.
        assert_eq!(take(&mut rx).unwrap().unwrap().len(), FULL);
        send(&mut stream, b"after");
    }

    /// Whether `fd` turns readable within `ms`.
    fn readable(fd: RawFd, ms: i32) -> bool {
        let mut pfd = libc::pollfd {
            fd,
            events: libc::POLLIN,
            revents: 0,
        };
        // SAFETY: one pollfd on the stack, and its count.
        unsafe { libc::poll(&mut pfd, 1, ms) == 1 }
    }

    fn armed_fd(stream: &mut StreamSender) -> RawFd {
        match stream.try_room(SMALL) {
            Err(NoRoom::Full(Some(fd))) => fd,
            Err(other) => panic!("expected an armed wait, got {other:?}"),
            Ok(_) => panic!("expected an armed wait, got room"),
        }
    }

    #[test]
    fn room_found_free_is_taken_without_arming_a_wait() {
        let (mut stream, mut rx) = stream_queue();
        send(&mut stream, b"three");
        assert!(stream.armed.is_none() && stream.signal.is_none());
        assert_eq!(take(&mut rx), Some(Ok(Bytes::from_static(b"three"))));
    }

    #[test]
    fn the_descriptor_of_an_armed_wait_turns_readable_when_the_reader_takes_one() {
        let (mut stream, mut rx) = full_stream();
        let fd = armed_fd(&mut stream);
        assert!(!readable(fd, 0));

        assert_eq!(take(&mut rx).unwrap().unwrap().len(), FULL);
        assert!(readable(fd, 5000));
        send(&mut stream, b"seven");
        assert_eq!(take(&mut rx), Some(Ok(Bytes::from_static(b"seven"))));
    }

    #[test]
    fn an_armed_wait_ends_as_closed_when_the_reader_leaves() {
        let (mut stream, rx) = full_stream();
        let fd = armed_fd(&mut stream);
        drop(rx);
        assert!(readable(fd, 5000));
        assert_eq!(stream.try_room(SMALL).err(), Some(NoRoom::Closed));
    }

    #[test]
    fn looking_early_keeps_the_wait_and_its_descriptor() {
        let (mut stream, mut rx) = full_stream();
        let fd = armed_fd(&mut stream);
        assert_eq!(armed_fd(&mut stream), fd);
        assert!(!readable(fd, 0));

        assert_eq!(take(&mut rx).unwrap().unwrap().len(), FULL);
        assert!(readable(fd, 5000));
    }

    #[test]
    fn a_wake_already_consumed_does_not_make_the_next_wait_readable() {
        let (mut stream, mut rx) = full_stream();
        let fd = armed_fd(&mut stream);
        assert_eq!(take(&mut rx).unwrap().unwrap().len(), FULL);
        assert!(readable(fd, 5000));
        stream
            .try_room(FULL)
            .ok()
            .unwrap()
            .send(Bytes::from(vec![0u8; FULL]));

        // Full again: the next wait reuses the descriptor, which says nothing
        // until this wait is woken.
        assert_eq!(armed_fd(&mut stream), fd);
        assert!(!readable(fd, 0));
    }

    #[test]
    fn waiting_here_drops_the_wait_armed_ahead_of_it() {
        let (mut stream, mut rx) = full_stream();
        armed_fd(&mut stream);
        let reader = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(50));
            let rt = tokio::runtime::Builder::new_current_thread()
                .build()
                .unwrap();
            let first = rt.block_on(rx.next());
            (first.map(|c| c.unwrap().len()), rt.block_on(rx.next()))
        });

        // The reader frees the room once only. Left armed, the wait above
        // would take it, and this one would wait until it gave up.
        let started = Instant::now();
        let room = stream.wait_here(SMALL, Duration::from_millis(20), || {
            started.elapsed() > Duration::from_secs(5)
        });
        room.ok().unwrap().send(Bytes::from_static(b"nine"));

        let (first, second) = reader.join().unwrap();
        assert_eq!(first, Some(FULL));
        assert_eq!(second.unwrap().unwrap(), Bytes::from_static(b"nine"));
    }
}
