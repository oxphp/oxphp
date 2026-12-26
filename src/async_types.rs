// Async promise types for OxPHP async worker pool.
//
// These structs define the data exchanged between PHP workers (which freeze
// closures and capture variables) and the async Tokio worker pool (which
// executes the closures and returns results).

use std::ffi::c_void;
use std::sync::atomic::AtomicBool;
use std::sync::{Arc, OnceLock};
use std::time::Duration;

use crate::php::worker_registry::InterruptTarget;

/// Longest `$timeout`, in seconds, that an `oxphp_async_await*()` call waits
/// out: 10⁹ s, about 31.7 years. A longer one sets no limit at all. The cap
/// keeps every deadline that is set within what `Instant` can hold, and within
/// the nanosecond deadline the C side computes for an await in a fiber, which
/// applies the same cap (`OXPHP_AWAIT_TIMEOUT_MAX_S` in `ext/oxphp_sapi.c`).
pub const AWAIT_TIMEOUT_MAX_SECS: f64 = 1e9;

/// The limit an `oxphp_async_await*()` `$timeout` sets, or `None` when it sets
/// none: zero, a negative value, `NAN`, and anything above
/// [`AWAIT_TIMEOUT_MAX_SECS`], `INF` included.
pub fn await_timeout(secs: f64) -> Option<Duration> {
    if secs > 0.0 && secs <= AWAIT_TIMEOUT_MAX_SECS {
        Duration::try_from_secs_f64(secs).ok()
    } else {
        None
    }
}

/// Shared cancellation state for a single async task, reachable from both the
/// originating PHP worker (the awaiter) and the async worker running the task.
///
/// `cancelled` carries the cancel intent: the awaiter sets it true when it gives
/// up (await timeout). A SUSPENDED fiber is reached via the async worker's
/// scheduler loop (it polls this flag). `worker_interrupt` names the running
/// worker's `EG(vm_interrupt)` (unset until the task is picked up): the awaiter
/// kicks it cross-thread so a CPU-bound fiber — which the scheduler loop cannot
/// reach — is broken out of at the next opcode boundary and unwound by the
/// interrupt handler.
pub struct CancelShared {
    pub cancelled: AtomicBool,
    pub worker_interrupt: OnceLock<Arc<InterruptTarget>>,
    /// Set by the async worker that takes the task off the queue, before it
    /// reads `cancelled`; a cancelled task it then finds is answered without
    /// running. A canceller that reads this stores `cancelled` first, and both
    /// sides use SeqCst, so one that reads `false` here knows the task will
    /// never run.
    pub started: AtomicBool,
}

impl CancelShared {
    pub fn new() -> Self {
        Self {
            cancelled: AtomicBool::new(false),
            worker_interrupt: OnceLock::new(),
            started: AtomicBool::new(false),
        }
    }
}

impl Default for CancelShared {
    fn default() -> Self {
        Self::new()
    }
}

/// The trace context of the request that dispatched a task, which the
/// records PHP logs while the task runs carry. Behind an `Arc` in
/// [`AsyncTask`], not a `Box`: the task's fiber reads it by address while the
/// task runs, and moving a `Box` would claim that address for the `Box` alone.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct TaskTrace(pub crate::plugin::PhpLogTrace);

/// A task dispatched from a PHP worker thread to the async worker pool.
///
/// Contains all the data needed to execute a PHP closure on a different thread:
/// a thread-local copy of the zend_op_array struct, portable-serialized static
/// variables, an optional borrowed `$this` reference, and portable-serialized
/// argument data.
pub struct AsyncTask {
    /// Unique identifier for the promise this task belongs to.
    pub promise_id: u64,
    /// System-malloc'd copy of the `zend_op_array` struct bytes.
    /// Copied on the dispatching thread to avoid cross-thread reads.
    /// The internal pointers (opcodes, literals) reference the closure's body,
    /// which stays valid for the task only while it is in OPcache's shared
    /// memory, or while the request whose memory holds it keeps it alive. A body
    /// outside shared memory is flagged at dispatch, and the dispatching request
    /// then keeps its closure until the task has ended (see
    /// `PromiseCleanup::code_in_request_memory` and
    /// `oxphp_op_array_in_request_memory`).
    pub op_array_buf: *mut u8,
    /// Size of the op_array_buf (sizeof(zend_op_array)).
    pub op_array_buf_len: usize,
    /// Portable-serialized static variables buffer (system malloc'd, thread-safe).
    /// Null if the closure has no use-vars.
    pub serialized_static_vars: *mut u8,
    /// Length of the serialized_static_vars buffer.
    pub serialized_static_vars_len: usize,
    /// Whether the closure is bound to `$this`. The worker then binds a
    /// `BorrowedProxy` it creates itself: the dispatching request's object
    /// lives in that request's memory, which the task can outlive.
    pub bind_this: bool,
    /// Number of arguments (used as count hint for deserialization).
    pub argc: u32,
    /// Portable-serialized argument buffer (system malloc'd, thread-safe).
    /// Null if argc == 0.
    pub serialized_args: *mut u8,
    /// Length of the serialized_args buffer.
    pub serialized_args_len: usize,
    /// The dispatching side's `PromiseCleanup::code_in_request_memory`. The
    /// task's fiber keeps it, and the tasks it dispatches inherit it: a closure
    /// the task creates is part of its code.
    pub code_in_request_memory: bool,
    /// Holds OPcache restarts back while the task's code is in OPcache's shared
    /// memory, which a restart resets; taken at dispatch. `None` for code in
    /// request memory, and for code `opcache.preload` loaded in a class it
    /// loaded or in none, which a restart keeps.
    pub opcache_hold: Option<crate::php::opcache_restart::Hold>,
    /// Shared cancellation state — the cancel flag plus the running worker's
    /// `EG(vm_interrupt)` address. Checked by the async worker before/during
    /// execution; the address lets the awaiter interrupt a CPU-bound fiber.
    pub cancelled: Arc<CancelShared>,
    /// The dispatching request's trace context, for the records the task
    /// logs: `None` outside a request, or when no plugin takes PHP's logs.
    pub trace: Option<Arc<TaskTrace>>,
    /// One-shot channel to send the result back to the originating PHP worker.
    pub result_tx: tokio::sync::oneshot::Sender<AsyncResult>,
}

// SAFETY: op_array_buf is a system-malloc'd buffer exclusively owned by this task,
// containing a snapshot of the zend_op_array struct. Its internal pointers reference
// the closure's body, which stays allocated while it is in OPcache's shared memory (a
// restart keeps code `opcache.preload` loaded in a class it loaded or in none, and
// `opcache_hold` holds back one that would drop any other until the task ends) or
// while the request whose memory holds it keeps it alive; a body flagged as outside
// shared memory is held by the dispatching request until the task ends. That covers its
// lifetime only: outside shared memory the engine on the pool thread still writes into
// it, to the reference count of an array literal for one.
// Serialization buffers are system-malloc'd and exclusively owned.
// The Arc<CancelShared> is inherently thread-safe. The oneshot::Sender is Send.
unsafe impl Send for AsyncTask {}

/// The result of executing an async task, sent back to the originating PHP worker.
pub struct AsyncResult {
    /// Whether the closure executed successfully (true) or threw an exception (false).
    pub success: bool,
    /// Portable-serialized return value buffer (system malloc'd, thread-safe).
    /// Null on failure or void return.
    pub serialized_value: *mut u8,
    /// Length of the serialized_value buffer.
    pub serialized_value_len: usize,
    /// Exception class name, if the closure threw.
    pub exception_class: Option<String>,
    /// Exception message, if the closure threw.
    pub exception_message: Option<String>,
    /// Type-erased keepalive that pins nested `Shared\*` entries alive until
    /// the receiving fiber deserializes `serialized_value`. The concrete type
    /// is `SmallVec<[SharedRefOwned; 1]>`, produced by the `ox_shared` layer —
    /// either by a Channel's waker delivery or by the async-pool return path
    /// (`value::resolve_transit_keepalive`) when a closure returns a `Shared\*`.
    /// This layer only holds it so it drops at the right time — at the end of
    /// `await_dispatch_callback`, after `oxphp_portable_deserialize`. `None` in
    /// the common no-shared-ref case (every scalar/string/array result).
    pub keepalive: Option<Box<dyn std::any::Any + Send>>,
}

// SAFETY: The serialized_value pointer is a system-malloc'd buffer exclusively
// owned by this result — no other thread holds a reference to it. String fields are owned.
unsafe impl Send for AsyncResult {}

impl std::fmt::Debug for AsyncResult {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("AsyncResult")
            .field("success", &self.success)
            .field("serialized_value_len", &self.serialized_value_len)
            .field("exception_class", &self.exception_class)
            .field("exception_message", &self.exception_message)
            .field("keepalive", &self.keepalive.is_some())
            .finish()
    }
}

impl Drop for AsyncResult {
    fn drop(&mut self) {
        if !self.serialized_value.is_null() {
            // System malloc'd buffer — safe to free from any thread.
            unsafe { libc::free(self.serialized_value as *mut c_void) };
            self.serialized_value = std::ptr::null_mut();
        }
    }
}

/// Tracks a frozen zval so it can be unfrozen (restored) after the async task completes.
///
/// Freezing a zval makes it read-only by saving and clearing its refcount and GC flags.
/// This struct records the original values so they can be restored during cleanup.
pub struct FrozenZval {
    /// Pointer to the zval that was frozen.
    pub zval_ptr: *mut c_void,
    /// Original `zend_refcounted_h.refcount` before freeze.
    pub orig_refcount: u32,
    /// Original `zend_refcounted_h.gc_flags` before freeze.
    pub orig_gc_flags: u32,
    /// Original `zend_refcounted_h.type_flags` before freeze (GC type info).
    pub orig_type_flags: u32,
}

// SAFETY: The zval_ptr points to a zval on the originating thread's heap.
// FrozenZval is only sent back to that same thread for cleanup, so the pointer
// remains valid. Between freeze and unfreeze, no thread mutates the zval.
unsafe impl Send for FrozenZval {}

/// Tracks a borrowed object whose zval was replaced by a proxy on the originating thread.
///
/// The original zval bytes are backed up so the zval can be restored after the
/// async task completes.
pub struct BorrowedZval {
    /// Pointer to the proxy zval that replaced the original.
    pub proxy_zval_ptr: *mut c_void,
    /// Raw backup of the original 16-byte zval content (value + type tag).
    pub original_zval_data: [u8; 16],
}

// SAFETY: Similar to FrozenZval — the proxy_zval_ptr belongs to the originating
// thread and is only used for restoration on that same thread. The byte backup
// is a plain Copy value with no pointers of its own.
unsafe impl Send for BorrowedZval {}

/// Per-promise cleanup state that tracks all frozen and borrowed zvals.
///
/// After an async task completes (or is cancelled), this struct is used to
/// restore all modified zvals to their original state on the originating thread.
pub struct PromiseCleanup {
    /// Zvals that were frozen (made read-only) for this promise.
    pub frozen: Vec<FrozenZval>,
    /// Zvals that were borrowed (replaced by proxies) for this promise.
    pub borrowed: Vec<BorrowedZval>,
    /// Closure zval pointer (addref'd to prevent GC while async task holds op_array).
    /// Must be dtor'd on cleanup to release the reference.
    pub closure_zval: *mut std::ffi::c_void,
    /// Whether the closure's code lives in request memory rather than in
    /// OPcache's shared memory. This request then keeps the closure until the
    /// task has ended, however long past the drain budget.
    pub code_in_request_memory: bool,
}

// SAFETY: Contains only FrozenZval and BorrowedZval (both Send). Only accessed
// from the originating thread for cleanup after async task completion.
unsafe impl Send for PromiseCleanup {}

impl PromiseCleanup {
    /// Creates a new empty cleanup tracker.
    pub fn new() -> Self {
        Self {
            frozen: Vec::new(),
            borrowed: Vec::new(),
            closure_zval: std::ptr::null_mut(),
            code_in_request_memory: false,
        }
    }
}

impl Default for PromiseCleanup {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ptr;
    use std::sync::atomic::Ordering;
    use std::sync::Arc;

    #[test]
    fn test_async_task_creation() {
        let cancelled = Arc::new(CancelShared::new());
        let (tx, _rx) = tokio::sync::oneshot::channel::<AsyncResult>();

        let task = AsyncTask {
            promise_id: 42,
            op_array_buf: ptr::null_mut(),
            op_array_buf_len: 0,
            serialized_static_vars: ptr::null_mut(),
            serialized_static_vars_len: 0,
            bind_this: false,
            argc: 3,
            serialized_args: ptr::null_mut(),
            serialized_args_len: 0,
            code_in_request_memory: false,
            opcache_hold: None,
            cancelled: cancelled.clone(),
            trace: None,
            result_tx: tx,
        };

        assert_eq!(task.promise_id, 42);
        assert!(task.op_array_buf.is_null());
        assert!(task.serialized_static_vars.is_null());
        assert!(!task.bind_this);
        assert_eq!(task.argc, 3);
        assert!(task.serialized_args.is_null());
        assert!(!task.cancelled.cancelled.load(Ordering::Relaxed));
    }

    #[test]
    fn test_async_result_success() {
        let result = AsyncResult {
            success: true,
            serialized_value: ptr::null_mut(),
            serialized_value_len: 0,
            exception_class: None,
            exception_message: None,
            keepalive: None,
        };

        assert!(result.success);
        assert!(result.serialized_value.is_null());
        assert!(result.exception_class.is_none());
        assert!(result.exception_message.is_none());
    }

    #[test]
    fn test_async_result_failure() {
        let result = AsyncResult {
            success: false,
            serialized_value: ptr::null_mut(),
            serialized_value_len: 0,
            exception_class: Some("RuntimeException".to_string()),
            exception_message: Some("something went wrong".to_string()),
            keepalive: None,
        };

        assert!(!result.success);
        assert!(result.serialized_value.is_null());
        assert_eq!(result.exception_class.as_deref(), Some("RuntimeException"));
        assert_eq!(
            result.exception_message.as_deref(),
            Some("something went wrong")
        );
    }

    #[test]
    fn test_frozen_zval_tracking() {
        let frozen = FrozenZval {
            zval_ptr: ptr::null_mut(),
            orig_refcount: 5,
            orig_gc_flags: 0x01,
            orig_type_flags: 0x02,
        };

        assert!(frozen.zval_ptr.is_null());
        assert_eq!(frozen.orig_refcount, 5);
        assert_eq!(frozen.orig_gc_flags, 0x01);
        assert_eq!(frozen.orig_type_flags, 0x02);
    }

    #[test]
    fn test_borrowed_zval_tracking() {
        let borrowed = BorrowedZval {
            proxy_zval_ptr: ptr::null_mut(),
            original_zval_data: [0xAB; 16],
        };

        assert!(borrowed.proxy_zval_ptr.is_null());
        assert_eq!(borrowed.original_zval_data, [0xAB; 16]);
    }

    #[test]
    fn test_promise_cleanup_empty() {
        let cleanup = PromiseCleanup::new();
        assert!(cleanup.frozen.is_empty());
        assert!(cleanup.borrowed.is_empty());
    }

    #[test]
    fn test_promise_cleanup_add_frozen() {
        let mut cleanup = PromiseCleanup::new();
        cleanup.frozen.push(FrozenZval {
            zval_ptr: ptr::null_mut(),
            orig_refcount: 1,
            orig_gc_flags: 0,
            orig_type_flags: 0,
        });
        assert_eq!(cleanup.frozen.len(), 1);
    }

    #[test]
    fn test_async_task_send_trait() {
        fn assert_send<T: Send>() {}
        assert_send::<AsyncTask>();
    }

    #[test]
    fn test_async_result_send_trait() {
        fn assert_send<T: Send>() {}
        assert_send::<AsyncResult>();
    }

    #[test]
    fn test_await_timeout_sets_a_limit_only_up_to_the_cap() {
        assert_eq!(await_timeout(0.5), Some(Duration::from_millis(500)));
        assert_eq!(
            await_timeout(AWAIT_TIMEOUT_MAX_SECS),
            Some(Duration::from_secs(1_000_000_000))
        );
        for secs in [
            0.0,
            -0.0,
            -1.0,
            f64::NAN,
            f64::INFINITY,
            f64::NEG_INFINITY,
            1e300,
            i64::MAX as f64,
            AWAIT_TIMEOUT_MAX_SECS.next_up(),
        ] {
            assert_eq!(await_timeout(secs), None, "timeout {secs}");
        }
    }
}
