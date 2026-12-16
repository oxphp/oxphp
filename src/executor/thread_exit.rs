//! When the threads that run PHP have to be gone by once the server stops,
//! and how many were still running when that time came.
//!
//! A thread inside a call nothing interrupts — a `sleep()`, a query, a socket
//! read — returns only when the call does, and joining it would keep the
//! process up for as long as that takes, past any orchestrator's grace period.
//! So the joins on the way out wait until the deadline, and at least
//! [`JOIN_GRACE`] from when a pool's joins begin, and a thread still running
//! then is left behind: the process exits without shutting the engine down
//! under it.

use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::OnceLock;
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

/// The latest the joins may wait until, set once the stop has begun.
static DEADLINE: OnceLock<Instant> = OnceLock::new();

/// Threads left running.
static LEFT_BEHIND: AtomicUsize = AtomicUsize::new(0);

/// How long a pool's joins get however late they begin. A thread with nothing
/// left to run still takes a moment to see it has been told to stop — an async
/// worker looks every 200 ms — and to take its PHP state down, and the work
/// done after the drain, flushing the plugins first, can use up what was left
/// of the deadline. Without this, such a thread would be counted as one left
/// running, and a clean stop would exit as a failed one. Per pool, so a pool
/// joined after another does not get only what that one left of it; short, so
/// the two pools joined after a drain that ran to its deadline add up to about
/// a second.
const JOIN_GRACE: Duration = Duration::from_millis(500);

const POLL: Duration = Duration::from_millis(10);

/// Set the deadline. Only the first call counts.
pub fn set_deadline(at: Instant) {
    let _ = DEADLINE.set(at);
}

/// The instant the joins of a pool, beginning now, may wait until: the
/// deadline, or [`JOIN_GRACE`] from now when that is later. `None` with no stop
/// under way.
pub fn join_deadline() -> Option<Instant> {
    DEADLINE
        .get()
        .map(|&deadline| deadline.max(Instant::now() + JOIN_GRACE))
}

/// Join `handle`, waiting for it no longer than `until`: the [`join_deadline`]
/// its pool took before the first of its joins, which all of them share. With
/// `None`, for as long as the thread runs until a stop begins, and from then on
/// until that stop's [`join_deadline`].
///
/// Returns `false` when the thread was still running then: it is logged,
/// counted in [`left_behind`], and left to run.
pub fn join<T>(handle: JoinHandle<T>, until: Option<Instant>) -> bool {
    let until = match until {
        Some(until) => until,
        None => loop {
            if handle.is_finished() {
                let _ = handle.join();
                return true;
            }
            if let Some(until) = join_deadline() {
                break until;
            }
            std::thread::sleep(POLL);
        },
    };
    if !wait_finished(&handle, until) {
        LEFT_BEHIND.fetch_add(1, Ordering::Relaxed);
        tracing::error!(
            thread = handle.thread().name().unwrap_or("unnamed"),
            "Thread still running at the exit deadline, left behind"
        );
        return false;
    }
    let _ = handle.join();
    true
}

/// How many threads [`join`] left running.
pub fn left_behind() -> usize {
    LEFT_BEHIND.load(Ordering::Relaxed)
}

fn wait_finished<T>(handle: &JoinHandle<T>, deadline: Instant) -> bool {
    loop {
        if handle.is_finished() {
            return true;
        }
        let now = Instant::now();
        if now >= deadline {
            return false;
        }
        std::thread::sleep(POLL.min(deadline - now));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::mpsc;

    #[test]
    fn a_finished_thread_is_joined() {
        let handle = std::thread::spawn(|| {});
        assert!(wait_finished(
            &handle,
            Instant::now() + Duration::from_secs(5)
        ));
    }

    #[test]
    fn a_running_thread_is_given_up_on_at_the_deadline() {
        let (release_tx, release_rx) = mpsc::channel::<()>();
        let handle = std::thread::spawn(move || {
            let _ = release_rx.recv();
        });
        let started = Instant::now();
        assert!(!wait_finished(
            &handle,
            started + Duration::from_millis(100)
        ));
        let waited = started.elapsed();
        assert!(
            waited >= Duration::from_millis(100),
            "gave up early: {waited:?}"
        );
        assert!(
            waited < Duration::from_secs(2),
            "waited past the deadline: {waited:?}"
        );
        release_tx.send(()).unwrap();
        handle.join().unwrap();
    }

    #[test]
    fn a_thread_that_ends_before_the_deadline_is_waited_for() {
        let handle = std::thread::spawn(|| std::thread::sleep(Duration::from_millis(50)));
        assert!(wait_finished(
            &handle,
            Instant::now() + Duration::from_secs(5)
        ));
    }
}
