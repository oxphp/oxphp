//! The queue between the server and the PHP workers: a bounded crossbeam
//! channel whose waiting is done here, so that a request goes to the worker
//! that went idle last.
//!
//! crossbeam-channel (read in 0.5.15) wakes receivers in the order they began
//! to wait. In a pool larger than its load that hands requests to every worker
//! in turn, so their request counts, and the memory requests leave behind, grow
//! in step: a limit applied per worker (`Worker::scheduleExit()` after N
//! requests, `WORKER_MAX_MEMORY_MIB`) is reached by all of them within
//! milliseconds, and the pool is empty while their replacements boot. Last idle
//! first keeps the load on as few workers as it needs and their counts apart.
//!
//! The channel still holds the requests, in order, and still decides capacity,
//! length and disconnection, which [`Sender::close`] can bring about early.

use std::sync::atomic::{fence, AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};
use std::thread::{self, Thread};
use std::time::{Duration, Instant};

pub(crate) use crossbeam_channel::{RecvTimeoutError, TryRecvError, TrySendError};

/// A bounded queue of `cap` items, its receivers woken last idle first.
pub(crate) fn bounded<T>(cap: usize) -> (Sender<T>, Receiver<T>) {
    let (tx, rx) = crossbeam_channel::bounded(cap);
    let idle = Arc::new(IdleStack::default());
    let sender = Sender {
        tx,
        closer: Arc::new(WakeAllOnDrop(Arc::clone(&idle))),
    };
    (
        sender,
        Receiver {
            rx,
            idle,
            rank: AtomicU64::new(0),
        },
    )
}

pub(crate) struct Sender<T> {
    tx: crossbeam_channel::Sender<T>,
    /// Dropped with the last sender, after the channel has disconnected (fields
    /// drop in order): wakes every waiting receiver to find it so.
    closer: Arc<WakeAllOnDrop>,
}

impl<T> Clone for Sender<T> {
    fn clone(&self) -> Self {
        Self {
            tx: self.tx.clone(),
            closer: Arc::clone(&self.closer),
        }
    }
}

impl<T> Sender<T> {
    /// Queue `msg` and wake the receiver that went idle last, if one waits.
    pub(crate) fn try_send(&self, msg: T) -> Result<(), TrySendError<T>> {
        self.tx.try_send(msg)?;
        self.closer.0.wake_one();
        Ok(())
    }

    /// Disconnect the queue as the last sender going would, with senders still
    /// held: from here on a receiver that finds it empty gets `Disconnected`,
    /// and every receiver waiting now is woken to find it so. What is queued is
    /// still taken first, and sends are not refused.
    pub(crate) fn close(&self) {
        self.closer.0.closed.store(true, Ordering::Release);
        // Under the lock `push` takes too: a receiver either is on the stack
        // and is woken here, or pushes itself after this and reads the flag in
        // the look it takes once on the stack.
        self.closer.0.wake_all();
    }
}

struct WakeAllOnDrop(Arc<IdleStack>);

impl Drop for WakeAllOnDrop {
    fn drop(&mut self) {
        self.0.wake_all();
    }
}

pub(crate) struct Receiver<T> {
    rx: crossbeam_channel::Receiver<T>,
    idle: Arc<IdleStack>,
    /// When this receiver's idle spell began, as a rank from the stack; 0 until
    /// it first waits after an item. A wait that ends without an item keeps it,
    /// so a worker that wakes on a timeout to look at a flag goes back to its
    /// place in the stack rather than to the top, and still ages towards the
    /// idle limit of a dynamic pool.
    rank: AtomicU64,
}

impl<T> Clone for Receiver<T> {
    fn clone(&self) -> Self {
        Self {
            rx: self.rx.clone(),
            idle: Arc::clone(&self.idle),
            rank: AtomicU64::new(0),
        }
    }
}

/// What a wait for the next item ended with.
#[derive(Debug, PartialEq, Eq)]
pub(crate) enum Waited<T> {
    Item(T),
    /// The `wake` channel passed to [`Receiver::wait`] had a message.
    Woken,
    TimedOut,
    /// Every sender is gone, or one closed the queue, and nothing is left in
    /// it.
    Disconnected,
}

impl<T> Receiver<T> {
    pub(crate) fn try_recv(&self) -> Result<T, TryRecvError> {
        match self.rx.try_recv() {
            Err(TryRecvError::Empty) if self.idle.is_closed() => Err(TryRecvError::Disconnected),
            received => received,
        }
    }

    pub(crate) fn len(&self) -> usize {
        self.rx.len()
    }

    pub(crate) fn recv(&self) -> Result<T, crossbeam_channel::RecvError> {
        match self.wait(None, None) {
            Waited::Item(item) => Ok(item),
            _ => Err(crossbeam_channel::RecvError),
        }
    }

    pub(crate) fn recv_timeout(&self, timeout: Duration) -> Result<T, RecvTimeoutError> {
        match self.wait(None, Some(timeout)) {
            Waited::Item(item) => Ok(item),
            Waited::TimedOut | Waited::Woken => Err(RecvTimeoutError::Timeout),
            Waited::Disconnected => Err(RecvTimeoutError::Disconnected),
        }
    }

    /// Wait for the next item, a message on `wake` or the timeout. A message
    /// already on `wake` when the wait begins is returned before a queued item.
    /// Whoever sends on `wake` has to unpark this thread after it does.
    pub(crate) fn wait(
        &self,
        wake: Option<&crossbeam_channel::Receiver<()>>,
        timeout: Option<Duration>,
    ) -> Waited<T> {
        // Ahead of the queue only here: on entry this thread is not on the
        // stack, so no sender has picked it for an item and no wake is owed on.
        if wake.is_some_and(|w| w.try_recv().is_ok()) {
            return Waited::Woken;
        }
        let deadline = timeout.map(|t| Instant::now() + t);
        loop {
            if let Some(done) = self.poll(wake) {
                return done;
            }
            let rank = match self.rank.load(Ordering::Relaxed) {
                0 => {
                    let rank = self.idle.next_rank();
                    self.rank.store(rank, Ordering::Relaxed);
                    rank
                }
                rank => rank,
            };
            self.idle.push(rank);
            // A send between the poll above and the push saw no one to wake:
            // look again, now that a send from here on will find this thread.
            if let Some(done) = self.poll(wake) {
                self.idle.leave_passing_on();
                return done;
            }
            match deadline {
                None => thread::park(),
                Some(at) => {
                    let now = Instant::now();
                    if now >= at {
                        self.idle.leave_passing_on();
                        return Waited::TimedOut;
                    }
                    thread::park_timeout(at - now);
                }
            }
            // Popped by a sender, or woken for no reason and still on the stack.
            self.idle.remove();
        }
    }

    fn poll(&self, wake: Option<&crossbeam_channel::Receiver<()>>) -> Option<Waited<T>> {
        match self.try_recv() {
            Ok(item) => {
                self.rank.store(0, Ordering::Relaxed);
                return Some(Waited::Item(item));
            }
            Err(TryRecvError::Disconnected) => return Some(Waited::Disconnected),
            Err(TryRecvError::Empty) => {}
        }
        if wake.is_some_and(|w| w.try_recv().is_ok()) {
            return Some(Waited::Woken);
        }
        None
    }
}

/// Receivers waiting for an item in the order of their rank, the one that
/// went idle last on top.
#[derive(Default)]
struct IdleStack {
    threads: Mutex<Vec<(u64, Thread)>>,
    /// The length of `threads`, read without the lock, so that a send to a
    /// pool with no idle worker takes no lock.
    waiting: AtomicUsize,
    ranks: AtomicU64,
    /// Set by [`Sender::close`]. Kept here because it is shared by both ends.
    closed: AtomicBool,
}

impl IdleStack {
    fn is_closed(&self) -> bool {
        self.closed.load(Ordering::Acquire)
    }

    fn lock(&self) -> MutexGuard<'_, Vec<(u64, Thread)>> {
        self.threads.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn next_rank(&self) -> u64 {
        self.ranks.fetch_add(1, Ordering::Relaxed) + 1
    }

    fn push(&self, rank: u64) {
        let mut threads = self.lock();
        let at = threads.partition_point(|(r, _)| *r < rank);
        threads.insert(at, (rank, thread::current()));
        self.waiting.store(threads.len(), Ordering::Relaxed);
        drop(threads);
        // Pairs with the fence in wake_one: either the receiver's next look at
        // the queue sees the item, or the sender sees the receiver here.
        fence(Ordering::SeqCst);
    }

    /// Take the calling thread off the stack, if it is still there.
    fn remove(&self) -> bool {
        let me = thread::current().id();
        let mut threads = self.lock();
        let Some(i) = threads.iter().rposition(|(_, t)| t.id() == me) else {
            return false;
        };
        threads.remove(i);
        self.waiting.store(threads.len(), Ordering::Relaxed);
        true
    }

    /// Take the calling thread off the stack as it stops waiting without
    /// having slept. If a sender took it off already, that sender's wake may
    /// have been for an item still queued, so it goes to the next one waiting.
    fn leave_passing_on(&self) {
        if self.remove() {
            return;
        }
        let mut threads = self.lock();
        let next = threads.pop();
        self.waiting.store(threads.len(), Ordering::Relaxed);
        drop(threads);
        if let Some((_, next)) = next {
            next.unpark();
        }
    }

    fn wake_one(&self) {
        fence(Ordering::SeqCst);
        if self.waiting.load(Ordering::Relaxed) == 0 {
            return;
        }
        let mut threads = self.lock();
        let top = threads.pop();
        self.waiting.store(threads.len(), Ordering::Relaxed);
        drop(threads);
        if let Some((_, top)) = top {
            top.unpark();
        }
    }

    fn wake_all(&self) {
        let threads = std::mem::take(&mut *self.lock());
        self.waiting.store(0, Ordering::Relaxed);
        for (_, t) in threads {
            t.unpark();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::AtomicUsize;

    /// Spin until `n` receivers wait on the stack.
    fn await_waiting<T>(rx: &Receiver<T>, n: usize) {
        let until = Instant::now() + Duration::from_secs(5);
        while rx.idle.waiting.load(Ordering::Relaxed) != n {
            assert!(Instant::now() < until, "receivers never began to wait");
            thread::yield_now();
        }
    }

    #[test]
    fn the_receiver_that_waited_last_takes_the_item() {
        let (tx, rx) = bounded::<u32>(4);
        let (got_tx, got_rx) = crossbeam_channel::unbounded();
        let mut handles = Vec::new();
        for id in 0..3 {
            let worker_rx = rx.clone();
            let got_tx = got_tx.clone();
            handles.push(thread::spawn(move || {
                if let Ok(item) = worker_rx.recv() {
                    got_tx.send((id, item)).unwrap();
                }
            }));
            await_waiting(&rx, id + 1);
        }
        tx.try_send(7).unwrap();
        assert_eq!(got_rx.recv_timeout(Duration::from_secs(5)).unwrap(), (2, 7));
        tx.try_send(8).unwrap();
        assert_eq!(got_rx.recv_timeout(Duration::from_secs(5)).unwrap(), (1, 8));
        drop(tx);
        for h in handles {
            h.join().unwrap();
        }
    }

    /// A worker of a dynamic pool waits in slices to look at its retirement
    /// flag. Coming back from a slice must not put it above a worker that went
    /// idle after it, or every idle worker keeps taking requests in turn and
    /// none of them ever stays idle long enough to retire.
    #[test]
    fn a_receiver_back_from_a_timeout_keeps_its_place() {
        use std::sync::atomic::AtomicBool;
        let (tx, rx) = bounded::<u32>(4);
        let (got_tx, got_rx) = crossbeam_channel::unbounded();
        let (sliced_tx, sliced_rx) = crossbeam_channel::bounded(1);
        let other_waits = Arc::new(AtomicBool::new(false));
        let polling = {
            let rx = rx.clone();
            let got_tx = got_tx.clone();
            let other_waits = Arc::clone(&other_waits);
            thread::spawn(move || {
                let slice = || rx.recv_timeout(Duration::from_millis(2));
                while !other_waits.load(Ordering::Acquire) {
                    assert_eq!(slice(), Err(RecvTimeoutError::Timeout));
                }
                // A slice that began after the other receiver joined the stack.
                assert_eq!(slice(), Err(RecvTimeoutError::Timeout));
                sliced_tx.send(()).unwrap();
                if let Ok(item) = rx.recv() {
                    got_tx.send(("polling", item)).unwrap();
                }
            })
        };
        await_waiting(&rx, 1);
        let sleeping = {
            let rx = rx.clone();
            thread::spawn(move || {
                if let Ok(item) = rx.recv() {
                    got_tx.send(("sleeping", item)).unwrap();
                }
            })
        };
        await_waiting(&rx, 2);
        other_waits.store(true, Ordering::Release);
        sliced_rx.recv_timeout(Duration::from_secs(5)).unwrap();
        await_waiting(&rx, 2);
        tx.try_send(1).unwrap();
        assert_eq!(
            got_rx.recv_timeout(Duration::from_secs(5)).unwrap(),
            ("sleeping", 1)
        );
        tx.try_send(2).unwrap();
        assert_eq!(
            got_rx.recv_timeout(Duration::from_secs(5)).unwrap(),
            ("polling", 2)
        );
        drop(tx);
        polling.join().unwrap();
        sleeping.join().unwrap();
    }

    #[test]
    fn dropping_the_last_sender_wakes_every_receiver() {
        let (tx, rx) = bounded::<u32>(1);
        let handles: Vec<_> = (0..4)
            .map(|_| {
                let rx = rx.clone();
                thread::spawn(move || rx.recv())
            })
            .collect();
        await_waiting(&rx, 4);
        let clone = tx.clone();
        drop(tx);
        thread::sleep(Duration::from_millis(20));
        assert_eq!(
            rx.idle.waiting.load(Ordering::Relaxed),
            4,
            "a clone still sends"
        );
        drop(clone);
        for h in handles {
            assert!(h.join().unwrap().is_err());
        }
    }

    /// A worker stops when its wait comes back `Disconnected`, and a stop may
    /// not be able to drop every sender: a request still waiting for admission
    /// holds one.
    #[test]
    fn closing_disconnects_every_receiver_with_senders_still_held() {
        let (tx, rx) = bounded::<u32>(2);
        let handles: Vec<_> = (0..3)
            .map(|_| {
                let rx = rx.clone();
                thread::spawn(move || rx.recv_timeout(Duration::from_secs(10)))
            })
            .collect();
        await_waiting(&rx, 3);
        let held = tx.clone();
        tx.close();
        // Woken by the close, not by their own timeout, after which a wait
        // looks at the queue once more and would find it closed as well.
        let until = Instant::now() + Duration::from_secs(5);
        while !handles.iter().all(|h| h.is_finished()) {
            assert!(Instant::now() < until, "the close woke no waiting receiver");
            thread::sleep(Duration::from_millis(5));
        }
        for h in handles {
            assert_eq!(h.join().unwrap(), Err(RecvTimeoutError::Disconnected));
        }
        // What is queued after the close is still taken before the queue reads
        // as disconnected.
        held.try_send(7).unwrap();
        assert_eq!(rx.try_recv(), Ok(7));
        assert_eq!(rx.try_recv(), Err(TryRecvError::Disconnected));
        assert_eq!(
            rx.recv_timeout(Duration::from_secs(5)),
            Err(RecvTimeoutError::Disconnected)
        );
    }

    #[test]
    fn a_wait_ends_at_its_timeout_or_on_a_wake() {
        let (_tx, rx) = bounded::<u32>(1);
        let started = Instant::now();
        assert_eq!(
            rx.recv_timeout(Duration::from_millis(30)),
            Err(RecvTimeoutError::Timeout)
        );
        assert!(started.elapsed() >= Duration::from_millis(30));
        assert_eq!(rx.idle.waiting.load(Ordering::Relaxed), 0);

        let (wake_tx, wake_rx) = crossbeam_channel::bounded(1);
        let waiter = {
            let rx = rx.clone();
            thread::spawn(move || rx.wait(Some(&wake_rx), None))
        };
        await_waiting(&rx, 1);
        wake_tx.send(()).unwrap();
        waiter.thread().unpark();
        assert_eq!(waiter.join().unwrap(), Waited::Woken);
        assert_eq!(rx.idle.waiting.load(Ordering::Relaxed), 0);
    }

    /// A receiver taken off the stack by a sender just as it stops waiting
    /// may leave that sender's item queued: the wake goes to the next one down,
    /// asleep with nothing else to wake it.
    #[test]
    fn a_receiver_leaving_after_a_sender_picked_it_wakes_the_next() {
        let (tx, rx) = bounded::<u32>(1);
        let (got_tx, got_rx) = crossbeam_channel::bounded(1);
        let sleeper = {
            let rx = rx.clone();
            thread::spawn(move || got_tx.send(rx.recv()).unwrap())
        };
        await_waiting(&rx, 1);
        // This thread plays a receiver between its push and its leaving, which
        // a race makes too narrow to hit on purpose.
        rx.idle.push(u64::MAX);
        tx.tx.try_send(1).unwrap();
        rx.idle.wake_one();
        rx.idle.leave_passing_on();
        assert_eq!(got_rx.recv_timeout(Duration::from_secs(5)).unwrap(), Ok(1));
        drop(tx);
        sleeper.join().unwrap();
    }

    /// Under a queue that never empties, a wake checked only after the queue
    /// would never be seen.
    #[test]
    fn a_wake_there_before_the_wait_comes_before_a_queued_item() {
        let (tx, rx) = bounded::<u32>(1);
        let (wake_tx, wake_rx) = crossbeam_channel::bounded(1);
        tx.try_send(1).unwrap();
        wake_tx.send(()).unwrap();
        assert_eq!(rx.wait(Some(&wake_rx), None), Waited::Woken);
        assert_eq!(rx.wait(Some(&wake_rx), None), Waited::Item(1));
    }

    /// One item at a time, each awaited before the next: every send has to
    /// wake a receiver, so a wake lost while receivers race to sleep leaves
    /// that item queued.
    #[test]
    fn every_send_wakes_a_sleeping_receiver() {
        const RECEIVERS: usize = 8;
        const ITEMS: usize = 5_000;
        let (tx, rx) = bounded::<usize>(4);
        let taken = Arc::new(AtomicUsize::new(0));
        let handles: Vec<_> = (0..RECEIVERS)
            .map(|_| {
                let rx = rx.clone();
                let taken = Arc::clone(&taken);
                thread::spawn(move || {
                    while rx.recv().is_ok() {
                        taken.fetch_add(1, Ordering::AcqRel);
                    }
                })
            })
            .collect();
        for item in 0..ITEMS {
            tx.try_send(item).unwrap();
            let until = Instant::now() + Duration::from_secs(5);
            while taken.load(Ordering::Acquire) != item + 1 {
                assert!(Instant::now() < until, "item {item} was never taken");
                thread::yield_now();
            }
        }
        drop(tx);
        for h in handles {
            h.join().unwrap();
        }
    }
}
