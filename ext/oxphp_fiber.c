/* ext/oxphp_fiber.c — Fiber scheduler implementation.
 *
 * Provides cooperative multitasking for OxPHP worker mode. Each HTTP request,
 * and each oxphp_async() task, runs in a fiber of its own. When one calls
 * oxphp_async_await() or oxphp_sleep(), the fiber suspends and the scheduler
 * resumes another fiber or accepts new work.
 *
 * Key design:
 * - Every fiber is a userland \Fiber object driven through zend_fiber_start /
 *   zend_fiber_resume / zend_fiber_suspend, so the engine tracks it as the
 *   active fiber and \Fiber::getCurrent() inside one names that request or task
 * - The fiber pointer lives in the frame of the looping callable each fiber
 *   runs, which never returns while the fiber is alive
 * - Zend VM state (vm_stack, execute_data, bailout, error_reporting,
 *   jit_trace_num, active_fiber) is carried by the engine's context switch
 *   itself: it captures EG into a local on the frame that switches and restores
 *   it when that frame resumes, so each side of a switch keeps its own state and
 *   this file does not save or restore any of it across a switch. Recovering
 *   from a bailout puts some of it back (oxphp_recover_from_bailout)
 * - PHP superglobals, SAPI headers, Rust TLS managed explicitly per fiber */

#include "oxphp_fiber.h"
#include "bridge/oxphp_bridge.h"

#include "SAPI.h"
#include "Zend/zend_exceptions.h"
#include "Zend/zend_closures.h"   /* ZEND_CLOSURE_OBJECT: a frame a fatal abandons can hold one */
#include "Zend/zend_language_scanner.h" /* zend_lex_state: what a compile a bailout leaves is undone to */
#include "Zend/zend_generators.h" /* zend_generator: a frame a fatal abandons can be one */
#include "Zend/zend_gc.h"         /* gc_protect: a bailout raises the collector's guard too */
#include "Zend/zend_inheritance.h" /* the inheritance cache: where the engine asks it, it begins to link a class */
#include "Zend/zend_observer.h"   /* fcall_end_all: a bailout leaves observed calls open */
#include "Zend/zend_extensions.h" /* zend_get_resource_handle: a slot in each fiber context */
#include "Zend/zend_modules.h"    /* module_registry */
#include "main/php_main.h"
#include "main/php_output.h"
#include "main/php_streams.h" /* php_stream_close: the request body is a stream */
#include "main/rfc1867.h"     /* destroy_uploaded_files_hash: $_FILES temp files */
#include "ext/session/php_session.h" /* PS(): session state is per thread, not per request */
#include "ext/spl/spl_array.h"
#include "ext/spl/spl_heap.h"
#include "ext/spl/spl_directory.h" /* spl_filesystem_object: a frame a fatal abandons can be opening one */
#include "ext/spl/spl_observer.h"
#include "ext/standard/basic_functions.h"
#include "ext/standard/file.h" /* FG(): the stream error state is per thread on 8.6 */
#include "ext/standard/php_filestat.h" /* php_clear_stat_cache() */
#include "ext/date/php_date.h" /* zend_date_globals: the time zone a request sets */
#if __has_include("ext/filter/php_filter.h")
#include "ext/filter/php_filter.h" /* zend_filter_globals: the input filter_input() reads */
#define OXPHP_HAVE_FILTER 1
#endif
#if __has_include("ext/mbstring/mbstring.h")
# include "ext/mbstring/mbstring.h" /* to check oxphp_mb_globals_* against */
# define OXPHP_HAVE_MBSTRING_H 1
#endif
#include "Zend/zend_smart_str.h" /* smart_str_free: what the URL rewriter appends */
#include "ext/standard/php_fopen_wrappers.h" /* php_stream_php_wrapper: php://input makes bodies */
#include <unistd.h> /* close/read for the epoll and timerfd descriptors */
#include <string.h> /* strdup/strndup/strstr for async-task exception capture */
#include <time.h>   /* clock_gettime/CLOCK_MONOTONIC for per-call await deadlines */
#include <poll.h>   /* struct pollfd: how a waiter states its interest and reads the outcome */
#include <pthread.h> /* pthread_once: the ini handlers the watch stands in for are recorded once */
#include <sys/epoll.h>   /* the readiness backend for IO_WAIT-suspended fibers */
#include <sys/timerfd.h> /* periodic timer that bounds an idle wait inside epoll */
#include <errno.h>  /* EINTR from the readiness wait */
#include <stdatomic.h> /* one-shot flag for the readiness-wait failure log */
#include <signal.h>  /* sig_atomic_t: the timeout handler runs in signal context */

/* ─── TLS: current fiber pointer ───────────────────────── */

__thread oxphp_request_fiber *oxphp_current_fiber = NULL;

uint64_t oxphp_fiber_current_id(void) {
    return oxphp_current_fiber ? oxphp_current_fiber->fiber_id : 0;
}

int oxphp_fiber_current_task_code_in_request_memory(void) {
    return oxphp_current_fiber != NULL && oxphp_current_fiber->task_mode
        && oxphp_current_fiber->task_code_in_request_memory;
}

/* Exported by the engine (ZEND_API in Zend/zend_fibers.c) but left out of
 * zend_fibers.h. Declared here rather than reimplemented: delivering a throw
 * into a suspended fiber is the engine's own force-unwind path, and
 * hand-rolling it would mean writing the fiber's stack_bottom by hand. */
ZEND_API void zend_fiber_resume_exception(zend_fiber *fiber, zval *exception, zval *return_value);

/* ─── Userland fiber object plumbing ───────────────────── */

__thread oxphp_request_fiber *oxphp_fiber_starting = NULL;
__thread oxphp_request_fiber *oxphp_fiber_resume_token = NULL;

/* The thread's fiber.stack_size, set aside while zend_fiber_start sizes a fiber
 * of ours with its scheduler's, and put back before the fiber runs anything, or
 * once the start has failed. */
static __thread size_t oxphp_fiber_stack_size_live = 0;

/* FiberError is what the engine itself throws for every illegal fiber switch, so
 * it is what the two refusals below throw too — but its class entry is file-
 * static in zend_fibers.c, so it has to be resolved by name. Both callers are
 * cold (a userland program doing something the scheduler cannot honour), which
 * is why this looks the class up per refusal instead of caching it. A NULL here
 * is harmless: both refusals fall back to Error. */
static zend_class_entry *oxphp_fiber_error_ce(void) {
    zend_string *name = zend_string_init("FiberError", sizeof("FiberError") - 1, 0);
    zend_class_entry *ce = zend_lookup_class(name);
    zend_string_release(name);
    return ce;
}

/* The callable every request/task fiber runs. Deliberately never registered in
 * CG(function_table): zend_call_function skips name resolution when the cache
 * already carries a handler, so this stays reachable only from here — a script
 * can neither see it in get_defined_functions() nor call it by name. */
static zend_internal_function oxphp_fiber_loop_fn;

static ZEND_NAMED_FUNCTION(oxphp_fiber_loop_handler);

/* ─── The frame a fatal bailed out of ──────────────────── */

/* zend_bailout clears EG(current_execute_data) before it longjmps, so by the
 * time the request loop's zend_catch runs, the frames the fatal left behind can
 * no longer be reached. The engine reports the error before it bails, which is
 * the last point where that chain is still readable — so it is read here, from
 * an error callback of our own.
 *
 * Where it lands in the chain does not matter, only that it is in it: the server
 * installs its own after module startup, so that one runs first and this one
 * behind it, and both run before the bailout. What does matter is that every
 * callback in the chain delegates — one that answered a fatal without calling
 * the next would leave the frame unrecorded.
 *
 * Recorded together with the context it was read in, because a frame is only
 * ever on the VM stack of the context that pushed it — and a bailout raised
 * inside a Fiber the request is running does not end in the context it started
 * in. A fatal in one a script started, or in the one the cycle collector runs
 * destructors in when it collects inside a fiber, which a worker-mode request
 * is, is caught by the engine inside that fiber first. It destroys the fiber's
 * VM stack on the way back to whoever started or resumed it, and only then bails
 * out again there (zend_fiber_execute, zend_fiber_switch_context,
 * zend_fiber_switch_to). So what the callback records is freed memory by the
 * time the request's own catch runs, and the frames the request can still give
 * back are its own, from the call that entered the fiber down.
 *
 * The record is handed on to that context as the bailout travels to it, one
 * fiber at a time, by the observer further down — which the engine runs at the
 * one moment both ends of the hop are still known. A walk reads the record only
 * when it was left for the walk's own context. */
typedef struct {
    zend_fiber_context *context;
    zend_execute_data *frame;
} oxphp_bailout_site;

static __thread oxphp_bailout_site oxphp_bailout_frame = {NULL, NULL};

typedef void (*oxphp_error_cb_t)(int type, zend_string *file, const uint32_t line, zend_string *message);
static oxphp_error_cb_t oxphp_next_error_cb = NULL;

/* The error types php_error_cb() answers with a bailout once a report of one
 * reaches the error callback. E_RECOVERABLE_ERROR is one of them; a user error
 * handler that handles one keeps it from reaching the callback at all. A report
 * carrying E_DONT_BAIL is not one php_error_cb() bails out on, and is not
 * counted as one (see oxphp_bailout_frame_cb()).
 * SYNC: php-src/main/main.c php_error_cb() "Bail out if we can't recover";
 *       php-src/Zend/zend.c zend_error_impl() */
#define OXPHP_BAILOUT_ERROR_TYPES \
    (E_ERROR | E_CORE_ERROR | E_COMPILE_ERROR | E_USER_ERROR | E_PARSE | E_RECOVERABLE_ERROR)

/* A fatal of those types was reported without E_DONT_BAIL — one the engine
 * answers with a bailout of its own, flagging every live object on the thread as
 * destructed on the way unless displaying the message ends it first — rather
 * than the report of an uncaught exception, which carries the flag and asks for
 * neither. Read only while oxphp_recover() runs, which clears it on the way in
 * and hands what it saw to the recovery it is nested in; see there. */
static __thread bool oxphp_fatal_bailed = false;

/* How many recoveries the thread is inside: see oxphp_recover() and
 * oxphp_fiber_recovery_absorbs_writes(). */
static __thread uint32_t oxphp_recovery_depth = 0;

/* The engine answers a fatal it bails out of by flagging every object alive on
 * the thread as destructed, so that none of them runs a __destruct before the
 * request is shut down. A worker shuts down no request: the flag reaches the
 * objects of the requests and tasks multiplexed beside the one that failed, and
 * those the worker keeps, which then never run a destructor again. So the error
 * callback notes which objects the flag is about to reach — one bit per handle,
 * set for a live object not yet destructed — and the recovery that follows the
 * bailout takes the flag back off them once it has released the failed
 * request's frames. Those frames are released while the flag still stands, so
 * what freeing them frees goes without its destructor, as after a fatal
 * anywhere. Whatever of the failed request outlives that, from anything that
 * still references it, loses the flag too, and runs its destructor when it
 * goes: the store does not record which request made an object.
 * SYNC: php-src/main/main.c php_error_cb();
 *       php-src/Zend/zend_objects_API.c zend_objects_store_mark_destructed() */
static __thread struct {
    uint8_t *alive;  /* malloc'd, NULL when there is no snapshot */
    uint32_t top;
    bool landed;     /* the report it was taken for is over, and flagged them */
} oxphp_destructed_snapshot = {NULL, 0, false};

/* The types php_error_cb() bails out of, flagging every object first, unless
 * the report carries E_DONT_BAIL. */
#define OXPHP_DESTRUCTED_FLAG_ERROR_TYPES \
    (E_ERROR | E_CORE_ERROR | E_RECOVERABLE_ERROR | E_PARSE | E_COMPILE_ERROR | E_USER_ERROR)

/* Allocates with malloc, not emalloc: the error callback runs with the memory
 * limit possibly spent. With no memory there is no snapshot, and the flag stays
 * on every object, as it would with no worker. */
static void oxphp_destructed_snapshot_take(void) {
    zend_objects_store *store = &EG(objects_store);
    if (oxphp_destructed_snapshot.alive != NULL || store->object_buckets == NULL) {
        return;
    }
    uint32_t top = store->top;
    uint8_t *alive = calloc((top + 7) / 8, 1);
    if (alive == NULL) {
        return;
    }
    for (uint32_t h = 1; h < top; h++) {
        zend_object *obj = store->object_buckets[h];
        if (IS_OBJ_VALID(obj) && !(OBJ_FLAGS(obj) & IS_OBJ_DESTRUCTOR_CALLED)) {
            alive[h / 8] |= (uint8_t)(1u << (h % 8));
        }
    }
    oxphp_destructed_snapshot.alive = alive;
    oxphp_destructed_snapshot.top = top;
}

/* Whether it is the fatal that flagged the object, and not its own destruction. */
static bool oxphp_destructed_by_the_fatal(const zend_object *object) {
    const uint32_t h = object->handle;
    return oxphp_destructed_snapshot.alive != NULL && h < oxphp_destructed_snapshot.top &&
           (oxphp_destructed_snapshot.alive[h / 8] & (1u << (h % 8)));
}

static void oxphp_destructed_snapshot_forget(void) {
    free(oxphp_destructed_snapshot.alive);
    oxphp_destructed_snapshot.alive = NULL;
    oxphp_destructed_snapshot.top = 0;
    oxphp_destructed_snapshot.landed = false;
}

/* Whether the engine's flag landed on what the snapshot saw alive. It lands on
 * every live object at once, so it landed when each of them still alive has
 * it: a report can also end in a bailout that flags nothing — its display write
 * cancelled, or an extension's error callback ending it on its own (a
 * SoapClient turning the error into a SoapFault). An object made after the flag
 * in a slot freed since the snapshot reads as unflagged, and the snapshot is
 * then dropped: the neighbours lose their destructors, as they do in PHP, which
 * is the safer error than clearing flags set since.
 * SYNC: php-src/ext/soap/soap.c soap_real_error_handler() */
static bool oxphp_destructed_snapshot_marked(void) {
    zend_objects_store *store = &EG(objects_store);
    if (oxphp_destructed_snapshot.alive == NULL || store->object_buckets == NULL) {
        return false;
    }
    bool seen = false;
    uint32_t top = MIN(oxphp_destructed_snapshot.top, store->top);
    for (uint32_t h = 1; h < top; h++) {
        zend_object *obj = store->object_buckets[h];
        if ((oxphp_destructed_snapshot.alive[h / 8] & (1u << (h % 8))) && IS_OBJ_VALID(obj)) {
            if (!(OBJ_FLAGS(obj) & IS_OBJ_DESTRUCTOR_CALLED)) {
                return false;
            }
            seen = true;
        }
    }
    return seen;
}

/* Runs no user code. A handle freed since the snapshot is skipped; one freed and
 * taken again by an object the recovery's own user code made is not told apart,
 * and that object loses the flag as well. */
static void oxphp_destructed_snapshot_restore(void) {
    zend_objects_store *store = &EG(objects_store);
    if (oxphp_destructed_snapshot.alive == NULL) {
        return;
    }
    if (store->object_buckets != NULL) {
        uint32_t top = MIN(oxphp_destructed_snapshot.top, store->top);
        for (uint32_t h = 1; h < top; h++) {
            zend_object *obj = store->object_buckets[h];
            if ((oxphp_destructed_snapshot.alive[h / 8] & (1u << (h % 8))) && IS_OBJ_VALID(obj)) {
                GC_DEL_FLAGS(obj, IS_OBJ_DESTRUCTOR_CALLED);
            }
        }
    }
    oxphp_destructed_snapshot_forget();
}

/* A snapshot no recovery took back belongs to code that shut its request down
 * instead — a traditional request, a worker's boot or the end of its script —
 * where the flag is the engine's to keep. */
void oxphp_fiber_forget_destructed_snapshot(void) {
    oxphp_destructed_snapshot_forget();
}

/* Reads engine state, writes nothing but the record and allocates nothing: this
 * runs inside the error callback, which the engine may reach with its memory
 * limit already spent.
 *
 * Nothing is recorded for a bailout raised while the engine reports running out
 * of memory, which from PHP 8.4.27 / 8.5.12 it does later than the allocation
 * that ran out, from a point where it can unwind the code that did: it reports
 * the error inside a zend_try of its own, which swallows the bailout the report
 * ends in, and then unwinds that code with the exception exit() raises: every
 * frame of it on the VM stack is freed on the way, and the frame of a generator
 * it passes through, left allocated, still links to them. A recovery walking
 * from a frame recorded here would walk freed memory.
 * SYNC: php-src/Zend/zend_alloc.c zend_handle_delayed_oom();
 *       php-src/Zend/zend_generators.c zend_generator_close() */
static void oxphp_record_bailout_frame(void) {
#ifdef ZEND_HAS_OOM
    if (EG(delayed_oom).state == ZEND_OOM_STATE_HANDLING) {
        return;
    }
#endif
    oxphp_bailout_frame.context = EG(current_fiber_context);
    oxphp_bailout_frame.frame = EG(current_execute_data);
}

/* The engine has reported running out of memory on this thread and nothing has
 * recovered from it since. The bailout that report ended in never left the
 * engine, so no zend_catch here saw it; what is left of it is the engine's note
 * that it reported one, and until that note is cleared zend_call_function()
 * refuses to call anything — every shutdown function, output callback and
 * handler after it, on every request this thread serves. The engine clears it
 * as it shuts a request down, which a worker does not do, so
 * oxphp_recover() clears it. Some windows reach that recovery
 * through CG(unclean_shutdown), which the swallowed bailout still raises — a
 * request's shutdown functions do; this is asked where the recovery has to
 * start before the user code that follows: after a request's handler and the
 * exception it left uncaught, after a task's callable, past the last of a
 * request's or a task's late windows, at the end of the serve loop's own
 * windows, and before the thread switches into a fiber, for user code the
 * worker ran between two slices of its requests.
 * SYNC: php-src/main/main.c php_request_shutdown() */
static bool oxphp_engine_reported_oom(void) {
#ifdef ZEND_HAS_OOM
    return EG(delayed_oom).state == ZEND_OOM_STATE_HANDLED;
#else
    return false;
#endif
}

/* An allocation on this thread went past memory_limit and the engine has not
 * reported it yet. From PHP 8.4.27 / 8.5.12 it lets such an allocation through
 * and reports the error at the next point that looks for it: a call through
 * zend_call_function(), or the VM's next interrupt check — which an internal
 * function such as sleep() reaches only once it has returned. A request that
 * runs out and then parks has not returned yet, and the thread runs other
 * requests meanwhile: the first of them to reach such a point had the error
 * reported into it — a request being started died before its handler ran,
 * and never answered — while the request that ran out resumed to find it
 * reported already, and carried on.
 *
 * So the error is reported here, into what is running now: at a suspend point,
 * before a request or task parks there, and in a request's late windows, before
 * its end parks it. With a frame current, as it always is on a request or task
 * fiber, the engine unwinds that frame with the exception exit() raises and
 * leaves the exception pending; it does not bail out, and only with no frame
 * current would it. True if there was an error to report.
 * SYNC: php-src/Zend/zend_alloc.c zend_handle_delayed_oom() */
static bool oxphp_report_pending_oom(void) {
#ifdef ZEND_HAS_OOM
    if (EG(delayed_oom).state == ZEND_OOM_STATE_PENDING) {
        zend_handle_delayed_oom();
        return true;
    }
#endif
    return false;
}

/* Asked at each suspend point before a request or task parks there: reports an
 * out-of-memory error the engine has not reported yet, as
 * oxphp_report_pending_oom() does, and is also true while one it has reported
 * stands. The thread recovers from a report left standing between two slices
 * before it switches into a fiber, so one standing here is this fiber's own: it
 * is being unwound with the exception exit() raises, and C code on the way out
 * — a stream closing, which writes out what its filters hold — has reached a
 * wait. Parked in a sleep, an await or a yield, the fiber would lose that
 * exception, which a fiber switch does not carry and oxphp_fiber_enter()
 * clears, and the thread's next switch into a fiber would recover from the
 * report: the fiber would resume past the frame it was leaving, as if the call
 * had returned. A socket wait sets the exception aside across its park and puts
 * it back, so the unwind would go on there, but only when the wait ended — for
 * the stream closing above, with no room on it, at the stream's timeout.
 * Refused, the wait ends at once and the unwind goes on. Internal code can drop
 * that exception — array_sum() drops whatever the error handler its addition
 * calls leaves pending (8.4.29, 8.5.14, 8.6.1) — and the fiber then runs on with
 * nothing pending, while the engine refuses every callback and destructor.
 * Raised again here, so the unwind goes on from the first wait that code
 * reaches.
 * SYNC: php-src/Zend/zend_fibers.c zend_fiber_capture_vm_state() */
bool oxphp_park_refused_for_oom(void) {
    if (oxphp_report_pending_oom()) return true;
    if (!oxphp_engine_reported_oom()) return false;
    if (EG(exception) == NULL && EG(current_execute_data) != NULL) {
        zend_throw_unwind_exit();
    }
    return true;
}

/* Clears the engine's note that it reported running out of memory — see
 * oxphp_engine_reported_oom(). Only once reported: its message has been freed by
 * then, while a note still waiting to be reported owns its message, and clearing
 * it would lose the report and leak the message. */
static void oxphp_forget_reported_oom(void) {
#ifdef ZEND_HAS_OOM
    if (EG(delayed_oom).state == ZEND_OOM_STATE_HANDLED) {
        EG(delayed_oom).state = ZEND_OOM_STATE_NONE;
    }
#endif
}

/* Asked past the last point of a request's or a task's end that can run user
 * code, before its fiber parks and hands the thread to whatever runs next.
 * Reports an out-of-memory error the C code of that end left unreported, drops
 * the exception the report leaves pending, and answers whether the engine has
 * reported one that nothing has recovered from. The exception goes first: the
 * recovery the caller runs leaves an exception it finds standing in place, as
 * its caller's to read, and while one stands the engine refuses every callback
 * that recovery makes. */
static bool oxphp_late_oom_reported(void) {
    if (oxphp_report_pending_oom()) {
        oxphp_discard_pending_exception();
    }
    return oxphp_engine_reported_oom();
}

/* The generator running on this frame, NULL for none. Where the engine keeps it —
 * zend_fiber_object_gc says as much where it walks a suspended fiber's frames for the
 * collector — and only while this frame is still the one the generator runs on. */
static zend_generator *oxphp_frame_generator(const zend_execute_data *ex) {
    if (ex->func == NULL || !(ZEND_CALL_INFO(ex) & ZEND_CALL_GENERATOR)) {
        return NULL;
    }
    zend_generator *generator = (zend_generator *) ex->return_value;
    return generator != NULL && generator->execute_data == ex ? generator : NULL;
}

/* A generator that was running in a fiber a bailout is leaving, where that fiber's
 * frames are not kept for the recovery to release (see oxphp_fiber_keep_frames()).
 *
 * Its frame is its own — on the heap rather than on the fiber's VM stack — so it
 * outlives the fiber, and what becomes of it when the generator object goes
 * depends on which of zend_generator_close's two paths CG(unclean_shutdown)
 * selects. Both give back the symbol table, the compiled variables, the extra
 * named params and This, which the close does before it looks at the flag. Only
 * the long path goes on to the frame's extra arguments, the walk of the calls it
 * had half pushed, and the frame itself.
 *
 * So a generator whose last reference goes during the release below needs nothing
 * from here: the flag is still up at that point, the close stops short of the
 * calls, and oxphp_release_waiting_generator() leaves one marked as running alone.
 * The one this is about is the kind that outlives the walk — held by a static, a
 * registry, an object the request did not own, or by nothing but the object store at
 * worker exit — and is therefore let go of only once the flag has come down, since a
 * worker has to lower it to serve anything else. That is the long path, and the long
 * path walks the calls the generator had half pushed when the fatal came. Those were
 * pushed on the fiber's VM stack, which the cleanup right after this observer frees —
 * and a generator made long before the fiber ends up there too, because resuming one
 * inside a fiber lays its frozen calls back down on that fiber's stack.
 *
 * The link to them is the only thing the generator holds that points there, and
 * letting go of it is the whole of what has to happen: the engine's walk of
 * half-pushed calls does nothing at all for a frame that has none, while
 * everything else on that path reads the heap frame and keeps running at its
 * proper time — the extra arguments, the live temporaries given up by their live
 * ranges, the frame freed after them. What is given up is whatever those
 * half-pushed calls were holding, which sits on the pages being freed and is
 * reachable from nowhere else by the time anything could ask for it.
 *
 * A generator parked at a yield is not this case: the engine freezes its pending
 * calls into an allocation of its own and lets go of the link itself
 * (zend_generator_freeze_call_stack), then lays them back down on the stack of
 * whichever context resumes it.
 *
 * The chain is required to reach the fiber's own bottom frame before anything is
 * touched, for the reason the release walk requires the same of its own: past
 * that frame lie the caller's, and the generators running there are live. A
 * chain that runs out first is left alone.
 *
 * Running out is a case that happens, not one merely guarded against: a fiber
 * whose first VM-stack page could not be allocated is flagged as having bailed
 * out before it is ever given a bottom frame to name (zend_fiber_execute takes
 * the page inside the same try whose catch sets the flag, and names the bottom
 * only after), so the bottom arrives here as nothing and the chain runs out
 * against it. Asking for the end of the chain before asking for the bottom is
 * what makes that case return; the other order would take the two for the same
 * thing and send the walk below past the fiber into the caller's frames, where
 * the generators are live. */
static void oxphp_disarm_abandoned_generators(zend_execute_data *from,
                                              const zend_execute_data *stack_bottom) {
    for (const zend_execute_data *probe = from;; probe = probe->prev_execute_data) {
        if (probe == NULL) {
            return;
        }
        if (probe == stack_bottom) {
            break;
        }
    }

    for (zend_execute_data *ex = from; ex != stack_bottom; ex = ex->prev_execute_data) {
        if (oxphp_frame_generator(ex) != NULL) {
            ex->call = NULL;
        }
    }
}

static bool oxphp_error_handler_calls_cut_short(oxphp_error_handler_calls *calls,
                                                const zend_fiber_context *context,
                                                const zend_execute_data *from,
                                                const zend_execute_data *bottom,
                                                bool abandoned);
static oxphp_error_handler_calls *oxphp_error_handler_calls_here(void);
static void oxphp_hold_generators(zend_execute_data *from, const zend_execute_data *bottom);
static bool oxphp_fiber_is_ours(const zend_fiber *fiber);
static bool oxphp_gc_is_running(void);

/* The VM stack of a Fiber a bailout has gone through, with the frames on it, taken from
 * the engine for the recovery to release: the engine frees the pages and nothing else.
 * Not released from the observer below, in the middle of a switch. */
typedef struct oxphp_left_fiber {
    struct oxphp_left_fiber *next;
    zend_vm_stack stack;
    zend_execute_data *frame; /* the innermost */
    const zend_execute_data *bottom;
} oxphp_left_fiber;

/* The innermost Fiber first. Empty but between a bailout and what deals with it. */
static __thread oxphp_left_fiber *oxphp_left_fibers = NULL;

/* Not outside a worker, where the heap goes whole. Not from a recovery either, whose
 * own calls are not walked, nor for the Fiber the collector runs destructors in: the
 * worker is retired for that one. */
static bool oxphp_fiber_keep_frames(zend_fiber *fiber, zend_execute_data *frame) {
    if (oxphp_schedulers_on_thread == 0 || oxphp_recovery_depth != 0 || oxphp_fiber_is_ours(fiber) ||
        oxphp_gc_is_running()) {
        return false;
    }
    for (const zend_execute_data *ex = frame; ex != fiber->stack_bottom; ex = ex->prev_execute_data) {
        if (ex == NULL) {
            return false;
        }
    }
    oxphp_left_fiber *left = malloc(sizeof(*left)); /* the heap may be at its limit */
    if (left == NULL) {
        return false;
    }
    oxphp_hold_generators(frame, fiber->stack_bottom);
    *left = (oxphp_left_fiber) {.stack = fiber->vm_stack, .frame = frame, .bottom = fiber->stack_bottom};
    fiber->vm_stack = NULL;
    oxphp_left_fiber **last = &oxphp_left_fibers;
    while (*last != NULL) {
        last = &(*last)->next;
    }
    *last = left;
    return true;
}

static oxphp_left_fiber oxphp_left_fiber_take(void) {
    oxphp_left_fiber *left = oxphp_left_fibers;
    const oxphp_left_fiber taken = *left;
    oxphp_left_fibers = left->next;
    free(left);
    return taken;
}

static void oxphp_vm_stack_free(zend_vm_stack stack) {
    while (stack != NULL) {
        zend_vm_stack prev = stack->prev;
        efree(stack);
        stack = prev;
    }
}

/* Where no recovery follows, so nothing may run user code. */
static void oxphp_left_fibers_forget(void) {
    while (oxphp_left_fibers != NULL) {
        const oxphp_left_fiber left = oxphp_left_fiber_take();
        oxphp_disarm_abandoned_generators(left.frame, left.bottom);
        oxphp_vm_stack_free(left.stack);
    }
}

/* A fiber the bailout is leaving, at the one moment the engine lets anything
 * look at it: zend_fiber_destroy_context notifies its observers before it runs
 * the context's cleanup, and the switch that leaves a dead fiber reaches that
 * call only after putting EG(current_fiber_context) and the rest of the VM state
 * back (zend_fiber_switch_context). So the dying fiber's frames are still
 * allocated here, the context the bailout is about to be raised in is the
 * current one again, and the frame it will be raised from is the one the switch
 * put back — whatever was current when the switch into the dying fiber was made.
 * For a fiber userland started, that is the Fiber::start() or resume() call
 * waiting for this switch to return. For the one the collector runs destructors
 * in, which it builds and drives from C with no userland call anywhere, it is
 * whatever frame the collection ran from. It can also be nothing at all, and
 * both of the walks below are written for that.
 *
 * That restore is what makes the moment usable, and it belongs to that switch
 * rather than to the destroy: the engine destroys a context from one other
 * place, on the arriving side of a switch into a context that has never run,
 * where nothing has been restored yet and EG(current_fiber_context) already
 * names the context being entered (zend_fiber_trampoline). A Fiber cannot
 * arrive there — the switch a dying one makes targets the context that resumed
 * it, which has run by definition — and the kind check below turns that place
 * away in any case, since what the engine documents it for is the symmetric
 * coroutines an extension drives itself.
 *
 * Which is both ends of the hop, and the reason the hop is made here rather than
 * worked out in the error callback: the way back is read from the engine's own
 * restored state instead of from the fiber, so it is known even for the two
 * entries that leave the fiber's own note of it empty — a fatal raised while the
 * fiber's first VM-stack page is being allocated, and a parked fiber resumed to
 * unwind because nothing refers to it any more. It also costs no limit on how
 * deep the fibers may go, since each is handed on as the bailout passes it
 * rather than the whole route being read at once.
 *
 * The engine runs this for every fiber it destroys, so a bailout is what it
 * looks for: a fiber that returned or threw unwound through the engine's own
 * path, which leaves neither a frame worth handing on nor a generator holding a
 * link into the stack, and one let go of while it waits is released by
 * oxphp_release_waiting_fiber(). And it runs once per context — the dead one is destroyed
 * by the switch that leaves it, and nothing destroys a context twice. */
static void oxphp_fiber_hand_on_bailout_frame(zend_fiber_context *destroying) {
    /* The context the engine starts on, and any an extension drives itself, are
     * not Fibers and have no fiber behind them to read. */
    if (destroying == NULL || destroying->kind != zend_ce_fiber) {
        return;
    }
    zend_fiber *fiber = zend_fiber_from_context(destroying);

    /* Only a record left in this very fiber says anything about its frames, and
     * it is taken back here however the fiber ended, because its frames go
     * either way. Which is also what keeps a record from ever naming a context
     * that has been destroyed: a Fiber's context sits inside the Fiber object
     * (zend_fibers.h, struct _zend_fiber), so the next Fiber the request makes
     * can be handed the same address, and a record left behind would then be
     * read for a fiber it was never about. The fiber's bottom frame is still
     * named at this point, because the cleanup that unnames it is what runs
     * after this. */
    zend_execute_data *frame = NULL;
    if (oxphp_bailout_frame.context == destroying) {
        frame = oxphp_bailout_frame.frame;
        oxphp_bailout_frame.context = NULL;
        oxphp_bailout_frame.frame = NULL;
    }

    if (!(fiber->flags & ZEND_FIBER_FLAG_BAILOUT)) {
        return;
    }

    /* The last moment its calls of the error handler can be told from those a
     * Fiber still suspended is inside. */
    oxphp_error_handler_calls_cut_short(oxphp_error_handler_calls_here(), destroying,
                                        frame, fiber->stack_bottom, true);

    if (frame != NULL && !oxphp_fiber_keep_frames(fiber, frame)) {
        oxphp_disarm_abandoned_generators(frame, fiber->stack_bottom);
    }

    /* Handed on whether or not anything was recorded inside the fiber: the
     * bailout travels to the caller either way. */
    oxphp_bailout_frame.context = EG(current_fiber_context);
    oxphp_bailout_frame.frame = EG(current_execute_data);
}

/* Small: a callback calls little, and a call that does not fit gets a page of the
 * engine's own size, linked above this one (zend_vm_stack_extend()). */
#define OXPHP_CALLBACK_PAGE_SIZE ((size_t) 16 * 1024)

/* Of no name, as the bottom of a Fiber's stack is: a backtrace leaves such a frame
 * out where the frame below it has no file and line to give, as a call from C has not.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_fibers.c zend_fiber_function;
 *       Zend/zend_builtin_functions.c zend_fetch_debug_backtrace() */
static zend_function oxphp_callback_function = { ZEND_INTERNAL_FUNCTION };

/* Entered and neither left nor abandoned yet: on a thread with no serve loop, the
 * code that runs while one is open runs inside a callback. */
static __thread uint32_t oxphp_callback_stacks_open = 0;

void oxphp_callback_stack_enter(oxphp_callback_stack *s, zend_execute_data *below) {
    zend_vm_stack outer = EG(vm_stack);
    /* As zend_vm_stack_extend() leaves a page it moves past, for the pop back to it. */
    outer->top = EG(vm_stack_top);
    zend_vm_stack page = emalloc(OXPHP_CALLBACK_PAGE_SIZE);
    page->top = ZEND_VM_STACK_ELEMENTS(page);
    page->end = (zval *) ((char *) page + OXPHP_CALLBACK_PAGE_SIZE);
    page->prev = outer;
    zend_execute_data *bottom = (zend_execute_data *) page->top;
    memset(bottom, 0, sizeof(*bottom));
    bottom->func = &oxphp_callback_function;
    bottom->prev_execute_data = below;
    *s = (oxphp_callback_stack) {
        .outer = outer,
        .page = page,
        .bottom = bottom,
        .site_context = oxphp_bailout_frame.context,
        .site_frame = oxphp_bailout_frame.frame,
    };
    /* A frame recorded before the callback is no frame of its: a bailout out of it
     * that records none, as a write to a client that has gone does in a worker
     * outside a request fiber, would have the abandon below walk from a frame long
     * gone. */
    oxphp_bailout_frame = (oxphp_bailout_site) {NULL, NULL};
    oxphp_callback_stacks_open++;
    EG(vm_stack) = page;
    EG(vm_stack_top) = page->top + ZEND_CALL_FRAME_SLOT;
    EG(vm_stack_end) = page->end;
    EG(current_execute_data) = bottom;
}

static void oxphp_callback_stack_back(const oxphp_callback_stack *s, zend_execute_data *self) {
    EG(vm_stack) = s->outer;
    EG(vm_stack_top) = s->outer->top;
    EG(vm_stack_end) = s->outer->end;
    EG(current_execute_data) = self;
}

void oxphp_callback_stack_leave(const oxphp_callback_stack *s, zend_execute_data *self) {
    /* Every call made on the page has returned, and popped any page past it. */
    ZEND_ASSERT(EG(vm_stack) == s->page);
    oxphp_callback_stacks_open--;
    oxphp_callback_stack_back(s, self);
    efree(s->page);
    oxphp_bailout_frame = (oxphp_bailout_site) {s->site_context, s->site_frame};
}

/* The calls observed on the frames from `frame` down to `bottom` get the end the
 * engine gives an abandoned one (zend_observer_fcall_end_all()): with the chain
 * empty, which tells the handlers no PHP may run for it. The rest of the chain is
 * the caller's, and its calls end as they return. */
static void oxphp_callback_end_observed(const zend_execute_data *frame, const zend_execute_data *bottom) {
    oxphp_decorator_frames_abandon_to(frame, bottom);
    if (!ZEND_OBSERVER_ENABLED) {
        return;
    }
    zend_execute_data *current = EG(current_execute_data);
    for (;;) {
        zend_execute_data *head = EG(current_observed_frame);
        const zend_execute_data *ex = frame;
        while (ex != bottom && ex != head) {
            ex = ex->prev_execute_data;
        }
        if (head == NULL || ex == bottom) {
            break;
        }
        EG(current_observed_frame) = NULL;
        EG(current_execute_data) = head;
        zend_observer_fcall_end_prechecked(head, NULL);
    }
    EG(current_execute_data) = current;
}

bool oxphp_callback_stack_abandon(const oxphp_callback_stack *s, zend_execute_data *self,
                                  zend_execute_data *raiser) {
    oxphp_callback_stacks_open--;
    zend_fiber_context *context = EG(current_fiber_context);
    zend_execute_data *frame = oxphp_bailout_frame.context == context ? oxphp_bailout_frame.frame : NULL;
    /* Outside a worker the frames stay where they are, as a bailout leaves them, for
     * the heap to go whole at the end of the request. In a worker they go to the
     * recovery, on the terms oxphp_fiber_keep_frames() keeps a Fiber's on. */
    const bool worker = oxphp_schedulers_on_thread != 0;
    bool kept = frame != NULL && (!worker || (oxphp_recovery_depth == 0 && !oxphp_gc_is_running()));
    for (const zend_execute_data *ex = frame; kept && ex != s->bottom; ex = ex->prev_execute_data) {
        kept = ex != NULL;
    }
    for (zend_vm_stack page = EG(vm_stack); kept && page != s->page; page = page->prev) {
        kept = page != NULL && page != s->outer;
    }
    oxphp_left_fiber *left = NULL;
    if (kept && worker) {
        left = malloc(sizeof(*left)); /* the heap may be at its limit */
        kept = left != NULL;
    }
    if (!kept) {
        /* The bailout goes on below the callback, through the call it was made
         * in, which holds the callback's arguments. */
        s->bottom->prev_execute_data = self;
        return false;
    }

    oxphp_callback_end_observed(frame, s->bottom);
    oxphp_hold_generators(frame, s->bottom);
    oxphp_error_handler_calls_cut_short(oxphp_error_handler_calls_here(), context, frame, s->bottom, true);

    if (left != NULL) {
        /* The walk reads the frame below each it releases, and stops at the bottom. */
        s->bottom->prev_execute_data = NULL;
        s->page->prev = NULL;
        *left = (oxphp_left_fiber) {.stack = EG(vm_stack), .frame = frame, .bottom = s->bottom};
        oxphp_left_fiber **last = &oxphp_left_fibers;
        while (*last != NULL) {
            last = &(*last)->next;
        }
        *last = left;
    }

    oxphp_callback_stack_back(s, self);
    oxphp_bailout_frame = (oxphp_bailout_site) {context, raiser};
    /* Raised again by the bailout that follows; up meanwhile, a switch to another
     * fiber would take this one's for recovered (oxphp_recover_from_reported_oom()). */
    CG(unclean_shutdown) = 0;
    return true;
}

/* Raised by an error reported while the allocator has memory_limit set aside to
 * report one — "Allowed memory size ... exhausted", or "Out of memory" when the
 * system refuses — and lowered by oxphp_heap_limit_put_back() once the
 * limit is in force again. Per thread, as the heap is.
 *
 * Everything the engine allocates to report that error is allocated with the
 * limit set aside, and on PHP 8.5.0 to 8.5.11, unless fatal_error_backtraces is
 * off, that includes a backtrace of every frame on the stack, which after a
 * runaway recursion can be larger than the limit itself. Freeing it takes
 * little off what the allocator counts as in use: most of it is small blocks,
 * whose pages stay with their size class until the allocator's caches are
 * collected. While that count is above the limit, the room left under the
 * limit, an unsigned difference, wraps, and the allocator refuses nothing —
 * up to PHP 8.4.26 / 8.5.11, which do not check for a count already past the
 * limit. The engine resets the count as it shuts a request down; a worker
 * shuts none down, and nor does a thread of the async pool.
 *
 * SYNC: php-src/Zend/zend_alloc.c zend_mm_safe_error() and the limit checks in
 *       zend_mm_alloc_pages(), zend_mm_alloc_huge(), zend_mm_realloc_huge();
 *       from 8.4.27 / 8.5.12 zend_mm_check_limit() */
static __thread bool oxphp_heap_past_limit = false;

/* Whether the end of a request or a task has failed to put the limit back since
 * the flag above was raised: what holds the memory then outlives the request
 * that used it, and the thread is retired for it. */
static __thread bool oxphp_heap_limit_tried = false;

/* The fiber_id of the request or task the error was raised in, 0 for one raised
 * between slices. An id rather than the fiber: a fiber is reused for the next
 * request, and the refusal below must not outlive the one it is for. */
static __thread uint64_t oxphp_heap_limit_owner = 0;

static bool oxphp_heap_limit_put_back(void) {
    /* Collect the allocator's caches — pages and chunks nothing uses any more —
     * which lowers the count, then set the limit again, which also hands back
     * the chunks the allocator keeps in reserve where that is enough, and is
     * refused while more than the limit is still counted. Where handing those
     * chunks back is what brings the count under memory_limit, that call can
     * succeed without setting the limit, and the one in force can be lower
     * than memory_limit's value: PHP 8.5 takes a memory_limit above
     * max_memory_limit as max_memory_limit without setting it, and putting
     * back a limit a request lowered is refused, and its value taken all the
     * same, while more than that value is counted. Set a second time, it is
     * set: nothing is counted above it any more. Only up to PHP 8.4.26 /
     * 8.5.11 does the first call leave it unset; from 8.4.27 / 8.5.12 on it
     * sets it there too, and the second sets the same value again.
     * Allocator calls only — no user code runs, so nothing here can bail out.
     * SYNC: php-src/Zend/zend_alloc.c zend_mm_gc(), zend_set_memory_limit();
     *       php-src/main/main.c OnChangeMemoryLimit() */
    zend_mm_gc(zend_mm_get_heap());
    if (zend_set_memory_limit((size_t)PG(memory_limit)) == FAILURE) {
        return false;
    }
    zend_set_memory_limit((size_t)PG(memory_limit));
    oxphp_heap_past_limit = false;
    return true;
}

bool oxphp_fiber_heap_back_under_limit(void) {
    if (!oxphp_heap_past_limit || oxphp_heap_limit_put_back()) {
        return true;
    }
    oxphp_heap_limit_tried = true;
    return false;
}

bool oxphp_fiber_heap_limit_lost(void) {
    return oxphp_heap_past_limit && oxphp_heap_limit_tried && !oxphp_bridge_is_draining();
}

/* Until the end of the request or task that ran out of memory has tried to put
 * the limit back, what keeps the heap past it can be that request's own: a value
 * its shutdown function holds, let go of at its end. Parked meanwhile, it would
 * hand the thread to another request, which fails as soon as it needs a new
 * chunk, for memory it does not hold. The limit is put back first if it can be,
 * as it can once the memory went with the frames the error unwound. Only that
 * request's waits are held: its end is on its way, where another request — a
 * stream that never ends, under an error raised between slices — holding its
 * waits on the thread would never give the loop the turn that retires it. */
bool oxphp_fiber_heap_refuses_park(void) {
#ifdef ZEND_HAS_OOM
    /* Once the engine has taken the error up, parking is left to what handles
     * it: oxphp_park_refused_for_oom() at the suspend point ends a wait at once
     * that a refusal here would hold on the thread. */
    if (EG(delayed_oom).state != ZEND_OOM_STATE_NONE) {
        return false;
    }
#endif
    return oxphp_heap_past_limit && !oxphp_heap_limit_tried && oxphp_current_fiber != NULL &&
           oxphp_current_fiber->fiber_id == oxphp_heap_limit_owner && !oxphp_heap_limit_put_back();
}

static void oxphp_open_compile_take_note(void);

typedef struct oxphp_compile_mark oxphp_compile_mark;

/* The compiles the running stack is in, the innermost first. Read for every error, the
 * silenced ones too, where CG() would be a call each time. */
static __thread oxphp_compile_mark *oxphp_open_compiles = NULL;

/* User code that runs in the middle of one finds the flag down, and the context up. The
 * context alone does not tell: that of a compile left without being undone stays there,
 * and leads into frames that are gone. */
static bool oxphp_compile_is_open(void) {
    return oxphp_open_compiles != NULL && (CG(in_compilation) || CG(context).op_array != NULL);
}

/* The errors recorded by the compile or the linking of a class, until they are displayed or
 * kept with it.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend.c zend_error_zstr_at(),
 *       zend_begin_record_errors(), zend_emit_recorded_errors(); Zend/zend_inheritance.c
 *       zend_do_link_class(), zend_try_early_bind() */
typedef struct oxphp_recorded_errors {
    bool recording;
#if PHP_VERSION_ID >= 80600
    zend_err_buf errors;
#else
    uint32_t num_errors;
    zend_error_info **errors;
#endif
    struct oxphp_recorded_errors *outer; /* the oxphp_errors_set_aside they go with */
} oxphp_recorded_errors;

/* Those the running stack has set aside to display an error, the innermost first. */
static __thread oxphp_recorded_errors *oxphp_errors_set_aside = NULL;

static inline bool oxphp_errors_are_recorded(void) {
#if PHP_VERSION_ID >= 80600
    return EG(record_errors) || EG(errors).errors != NULL;
#else
    return EG(record_errors) || EG(num_errors) != 0;
#endif
}

static void oxphp_recorded_errors_swap(oxphp_recorded_errors *other) {
    oxphp_recorded_errors live = {
        .recording = EG(record_errors), .errors = EG(errors), .outer = oxphp_errors_set_aside};
#if PHP_VERSION_ID < 80600
    live.num_errors = EG(num_errors);
    EG(num_errors) = other->num_errors;
#endif
    EG(record_errors) = other->recording;
    EG(errors) = other->errors;
    oxphp_errors_set_aside = other->outer;
    *other = live;
}

static void oxphp_recorded_errors_drop(void) {
    EG(record_errors) = false;
    zend_free_recorded_errors();
#if PHP_VERSION_ID >= 80600
    /* Marked empty by a fatal, to be displayed from a copy that went with its stack. */
    if (EG(errors).errors != NULL) {
        efree(EG(errors).errors);
        memset(&EG(errors), 0, sizeof(EG(errors)));
    }
#endif
}

/* What an error is displayed through, an output handler or the header callback, can link
 * a class or compile a file, and record errors of its own: over those the thread has, which
 * PHP can be in the middle of displaying, or is to keep with a class. PHP sets them aside
 * where it calls the application's error handler, and not here. */
static void oxphp_show_error(int type, zend_string *file, const uint32_t line, zend_string *message) {
    if (EXPECTED(!oxphp_errors_are_recorded())) {
        oxphp_next_error_cb(type, file, line, message);
        return;
    }
    oxphp_recorded_errors aside = {0};
    oxphp_recorded_errors_swap(&aside);
    oxphp_errors_set_aside = &aside;
    volatile bool bailed = false;
    zend_try {
        oxphp_next_error_cb(type, file, line, message);
    } zend_catch {
        bailed = true;
    } zend_end_try();
    oxphp_recorded_errors_swap(&aside);
    if (bailed) {
        oxphp_recorded_errors_drop();
        zend_bailout();
    }
}

/* Displaying an error can run user code: an output handler, or the header callback. In the
 * middle of a compile that code must not find the class being compiled, or what it compiles
 * passes for a part of it, and PHP 8.6 crashes on a `return` there. And a bailout that
 * opcache_compile_file() catches in it clears the class and the flag for the compile that
 * goes on. The engine sees to this where it calls an error handler, and not here.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend.c zend_error_zstr_at(), _zend_bailout();
 *       Zend/zend_compile.c zend_compile_return() */
static void oxphp_show_error_in_compile(int type, zend_string *file, const uint32_t line, zend_string *message) {
    if (EXPECTED(oxphp_open_compiles == NULL)) {
        oxphp_show_error(type, file, line, message);
        return;
    }
    zend_class_entry *const ce = CG(active_class_entry);
    const bool in_compilation = CG(in_compilation);
    CG(active_class_entry) = NULL;
    oxphp_show_error(type, file, line, message);
    /* Where every fiber shares the thread's cells, the compile can be another request's and
     * over by now. */
    if (oxphp_open_compiles != NULL) {
        CG(active_class_entry) = ce;
        CG(in_compilation) = in_compilation;
    }
}

/* Have PHP that runs next not suspend the Fiber it runs in, where that is one the
 * application started, or the one the engine runs destructors in when it collects garbage
 * inside a Fiber. Not inside the Fiber a request or task runs as, whose suspension the
 * scheduler refuses at once, so that a Fiber started there runs as it does outside any.
 * True where zend_fiber_switch_unblock() is to follow.
 * SYNC: php-src 8.4.28 / 8.5.13 Zend/zend_gc.c zend_gc_collect_cycles()
 *       (gc_call_destructors_in_fiber) */
bool oxphp_fiber_switch_block_inside(void) {
    if (!oxphp_in_application_fiber()) {
        return false;
    }
    zend_fiber_switch_block();
    return true;
}

/* The fatal the engine raises once max_execution_time has run out.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute_API.c zend_timeout() */
static bool oxphp_is_timeout_fatal(const zend_string *message) {
    return zend_string_starts_with_literal(message, "Maximum execution time of");
}

/* Whether the code running now is inside a call to one of the SoapClient
 * methods that hold ext/soap's catch: the constructor, __call() and
 * __soapCall(). What turns a fatal into a SoapFault is the request's, not the
 * call's, so while a Fiber a request started is suspended inside such a call, a
 * fatal the request raises beside it becomes a SoapFault as well — thrown with
 * no such catch on its stack, and the bailout lands wherever a fatal's would.
 * The walk crosses into the frame each Fiber was resumed from, as a backtrace
 * does, so a Fiber resumed inside the call is inside it, as its bailout, handed
 * on to its resumer, is; the scheduler resumes a request's Fiber from its own
 * loop, never from inside another request.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/soap/soap.c soap_error_handler(),
 *       SOAP_CLIENT_BEGIN_CODE(), SoapClient::__construct(), do_soap_call();
 *       Zend/zend_fibers.c zend_fiber_resume(), zend_fiber_switch_to() */
static bool oxphp_in_soap_client_call(void) {
    for (const zend_execute_data *ex = EG(current_execute_data); ex != NULL; ex = ex->prev_execute_data) {
        const zend_function *func = ex->func;
        if (func == NULL || func->type != ZEND_INTERNAL_FUNCTION || func->common.scope == NULL
            || !zend_string_equals_literal_ci(func->common.scope->name, "SoapClient")) {
            continue;
        }
        const zend_string *name = func->common.function_name;
        if (zend_string_equals_literal_ci(name, "__construct")
            || zend_string_equals_literal_ci(name, "__call")
            || zend_string_equals_literal_ci(name, "__soapCall")) {
            return true;
        }
    }
    return false;
}

/* Whether PHP that runs next runs in a Fiber the application started, or in the one the
 * engine runs destructors in, rather than on a request's or task's own context or outside
 * any. Such a Fiber can be suspended there and kept, and what it raised with it. */
bool oxphp_in_application_fiber(void) {
    const zend_fiber *fiber = EG(active_fiber);
    return fiber != NULL && (oxphp_current_fiber == NULL || fiber != oxphp_current_fiber->zf);
}

static void oxphp_bailout_frame_cb(int type, zend_string *file, const uint32_t line, zend_string *message) {
    if (zend_alloc_in_memory_limit_error_reporting()) {
        oxphp_heap_past_limit = true;
        oxphp_heap_limit_tried = false;
        oxphp_heap_limit_owner = oxphp_current_fiber != NULL ? oxphp_current_fiber->fiber_id : 0;
    }
    /* Not for an error of another type, of which a script can raise a great many. */
    if ((type & OXPHP_BAILOUT_ERROR_TYPES) && oxphp_compile_is_open()) {
        oxphp_open_compile_take_note();
    }
    /* A report with E_DONT_BAIL is the uncaught-exception report, an application
     * outcome rather than a fatal of the engine's, and not counted as one. With
     * a frame current no bailout follows it, and its frame is not recorded: a
     * later bailout that records none — a write cancelled outside a request
     * fiber — would walk it. With none, the throw is usually about to bail out
     * by itself (zend_throw_exception_internal()), and the empty record keeps
     * the recovery from that bailout off any frame a bailout swallowed earlier
     * recorded. Not always: a suspended Fiber destroyed with no frame reports
     * the throw it ended on and returns, and the steps whose frame such a report
     * could hide hold theirs across it.
     * SYNC: php-src/Zend/zend_exceptions.c zend_exception_error(),
     *       zend_throw_exception_internal();
     *       php-src/Zend/zend_fibers.c zend_fiber_object_destroy() */
    oxphp_request_fiber *const reporting = oxphp_current_fiber;
    const bool fatal_before = reporting != NULL && reporting->fatal_reported;
    if ((type & OXPHP_BAILOUT_ERROR_TYPES) && (type & E_DONT_BAIL)) {
        if (EG(current_execute_data) == NULL) {
            oxphp_record_bailout_frame();
        }
    } else if (type & OXPHP_BAILOUT_ERROR_TYPES) {
        oxphp_fatal_bailed = true;
        oxphp_record_bailout_frame();
        /* And that this request had a fatal at all, which is the one thing the
         * cancellation mark on the write path cannot work out for itself: the
         * engine displays the message before it bails, so the mark meets a
         * fatal as an ordinary write on a request nothing has flagged yet, and
         * would file a worker that fatals under an abort storm as healthy. Here
         * is the last point ahead of that write. */
        if (oxphp_current_fiber != NULL) {
            oxphp_current_fiber->fatal_reported = true;
            if (oxphp_is_timeout_fatal(message)) {
                oxphp_current_fiber->timeout_caught = false;
            }
        }
    }
    if ((type & OXPHP_DESTRUCTED_FLAG_ERROR_TYPES) && !(type & E_DONT_BAIL)
        && oxphp_destructed_snapshot.landed && oxphp_recovery_depth == 0
        && oxphp_schedulers_on_thread != 0) {
        /* Left by a fatal PHP caught itself, after which the code it was raised
         * in went on and has made objects that snapshot does not know. In a
         * recovery the standing one is the failed request's, and stays; outside
         * a serve loop the flag is the engine's to keep. */
        oxphp_destructed_snapshot_restore();
    }
    if ((type & OXPHP_DESTRUCTED_FLAG_ERROR_TYPES) && !(type & E_DONT_BAIL)
        && oxphp_destructed_snapshot.alive == NULL) {
        oxphp_destructed_snapshot_take();
        if (oxphp_destructed_snapshot.alive != NULL) {
            /* Bracketed so that the snapshot outlives the report only when its
             * bailout flagged what the snapshot saw. A stale one would be
             * restored over flags set after it — a failed constructor's among
             * them — and would stand in for the next fatal's snapshot. The
             * engine flags the objects only on its way into that bailout, so a
             * report that returns flagged nothing. No parking inside:
             * displaying the report can run an output handler, and another
             * request run in the meantime would make objects the snapshot does
             * not know, which the flag would then reach and the restore would
             * not. No switching out either: an output handler that suspends
             * the Fiber the report runs in would leave it half done and the
             * hold over whatever its resumer runs next. */
            const bool switch_blocked = oxphp_fiber_switch_block_inside();
            zend_object *const exception_before = EG(exception);
            /* Ahead of the chain: a bailout clears the current frame before it
             * jumps, and the catch below would walk an empty stack.
             * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend.c _zend_bailout() */
            const bool in_soap_client_call = oxphp_in_soap_client_call();
            oxphp_park_blocked++;
            zend_try {
                oxphp_show_error_in_compile(type, file, line, message);
            } zend_catch {
                oxphp_park_blocked--;
                if (switch_blocked) {
                    zend_fiber_switch_unblock();
                }
                if (!oxphp_destructed_snapshot_marked()) {
                    oxphp_destructed_snapshot_forget();
                    /* A callback further down the chain bailed out without
                     * php_error_cb()'s flag and with an exception it threw: it
                     * turned the fatal into that exception, for a catch of its
                     * own to hand to the application — ext/soap's client does
                     * this with a SoapFault. No fatal, then: the response keeps
                     * the status it had, and the bailout left behind is not the
                     * request coming apart. Only where that catch is on this
                     * stack, though; with none, the bailout ends the request as
                     * a fatal's does. One that was standing already is not that
                     * either: the delayed out-of-memory report comes with its
                     * unwind_exit, and its display write can be cancelled
                     * before the flag.
                     * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1
                     *       ext/soap/soap.c soap_real_error_handler(),
                     *       SOAP_CLIENT_END_CODE();
                     *       Zend/zend_alloc.c zend_handle_delayed_oom() */
                    if (EG(exception) != NULL && EG(exception) != exception_before
                        && in_soap_client_call) {
                        oxphp_bridge_fatal_converted();
                        if (reporting != NULL) {
                            reporting->fatal_reported = fatal_before;
                            reporting->fault_converted = true;
                            if (oxphp_is_timeout_fatal(message)) {
                                reporting->timeout_caught = true;
                            }
                        }
                    }
                }
                oxphp_destructed_snapshot.landed = oxphp_destructed_snapshot.alive != NULL;
                zend_bailout();
            } zend_end_try();
            oxphp_park_blocked--;
            if (switch_blocked) {
                zend_fiber_switch_unblock();
            }
            oxphp_destructed_snapshot_forget();
            return;
        }
    }
    oxphp_show_error_in_compile(type, file, line, message);
}

static zend_op_array *(*oxphp_next_compile_file)(zend_file_handle *file_handle, int type) = NULL;
static zend_op_array *(*oxphp_next_compile_string)(zend_string *source, const char *filename,
                                                   zend_compile_position position) = NULL;

/* ── A compile a bailout leaves ────────────────────────────────────────────────
 *
 * An engine that shuts the request down needs none of this: the heap goes whole, and
 * the function and class tables are cut back to what the process started with. A worker
 * does neither. What the file had declared by the point it failed at would stay, and a
 * corrected version of it could never be loaded by that worker: "Cannot redeclare".
 *
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_language_scanner.l zend_compile(),
 *       compile_file(), compile_string(); Zend/zend_compile.c zend_compile_func_decl_ex(),
 *       zend_compile_class_decl(), zend_oparray_context_begin(), zend_file_context_begin() */

/* How deep functions, closures and methods can be nested in one another for what the
 * compile was building to be given back. */
#define OXPHP_OPEN_COMPILE_DEPTH 16

/* The innermost compile in progress, as it was when the last fatal error was raised. Its
 * chain of contexts is in the C frames a bailout leaves, so it is read ahead of one. */
typedef struct {
    const zend_op_array *innermost;
    zend_op_array *op_arrays[OXPHP_OPEN_COMPILE_DEPTH]; /* from the inside out */
    uint32_t depth;
    bool whole;          /* the last of them is the script itself */
    bool in_compilation; /* not up while user code runs in the middle of it */
    zend_class_entry *ce;
} oxphp_open_compile_note;

static __thread oxphp_open_compile_note oxphp_open_compile;

/* How many errors there have been, during a compile, that an error handler was called for. */
static __thread uint32_t oxphp_errors_heard = 0;

/* What PHP calls ahead of the first output, and once. */
static bool oxphp_header_callback_is_set(void) {
#if PHP_VERSION_ID >= 80600
    return ZEND_FCC_INITIALIZED(SG(send_header_fcc));
#else
    return !Z_ISUNDEF(SG(callback_func));
#endif
}

static bool oxphp_output_goes_through_user_code(void) {
    php_output_handler **handlers = zend_stack_base(&OG(handlers));
    for (int i = 0; i < zend_stack_count(&OG(handlers)); i++) {
        if (handlers[i]->flags & PHP_OUTPUT_HANDLER_USER) {
            return true;
        }
    }
    return false;
}

/* What the thread's compiler and language scanner are at.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_globals.h _zend_compiler_globals;
 *       Zend/zend_language_scanner.l zend_save_lexical_state(),
 *       zend_restore_lexical_state() */
typedef struct {
    zend_lex_state lex_state; /* and the syntax tree with its arena */
    zend_string *doc_comment;
    uint32_t extra_fn_flags; /* of the function whose body is being parsed */
    bool increment_lineno;
    zend_stack loop_vars; /* this and the next two: only where they hold something */
    zend_stack delayed_oplines;
    zend_stack short_circuits;
    zend_oparray_context context;
    zend_file_context file_context;
    zend_op_array *active_op_array;
    zend_class_entry *active_class_entry;
    zend_class_entry *current_linking_class;
    HashTable *memoized_exprs;
    zend_memoize_mode memoize_mode;
    uint32_t compiler_options;
    bool in_compilation;
    bool encoding_declared;
    bool skip_shebang;
} oxphp_compiler_state;

/* What the outermost compile or scan on the running stack found, to be put back as it ends
 * or a bailout leaves it. Each one inside holds what it found of the one around it, so no
 * other stack has a part in theirs. While the stack is switched out it is the other way
 * round: what was found is on the thread, and this holds what the compile or scan was at. */
static __thread oxphp_compiler_state *oxphp_compiler_outermost = NULL;

struct oxphp_compile_mark {
    oxphp_compiler_state found;
    bool recording;
    bool counted_included; /* the file was entered in EG(included_files) for this compile */
    zend_string *source; /* the text compiled, NULL for a file */
    zend_file_handle *file_handle; /* NULL for a text */
    zend_execute_data *caller;
    const zend_fiber_context *within;
    oxphp_compile_mark *outer;
    uint32_t functions;
    uint32_t classes;
    uint32_t errors_heard;
    bool header_callback;
    bool parks_held; /* nothing parks while it is open: see oxphp_compile_begin() */
    bool switch_blocked; /* nor does the Fiber it runs in switch */
    oxphp_open_compile_note outer_note; /* filled only in the middle of another compile */
};

/* Only while a compile is open. */
static void oxphp_open_compile_take_note(void) {
    oxphp_open_compile_note *note = &oxphp_open_compile;
    note->depth = 0;
    note->whole = false;
    note->in_compilation = CG(in_compilation);
    note->ce = CG(active_class_entry);
    note->innermost = CG(context).op_array;
    const zend_op_array *outer = oxphp_open_compiles->found.context.op_array;
    if (note->innermost == outer) {
        return;
    }
#if PHP_VERSION_ID < 80500
    /* Attributes of a function are compiled ahead of its context. */
    if (CG(active_op_array) != NULL && CG(active_op_array) != note->innermost) {
        note->op_arrays[note->depth++] = CG(active_op_array);
    }
#endif
    const zend_oparray_context *context = &CG(context);
    while (context != NULL && context->op_array != outer) {
        if (note->depth == OXPHP_OPEN_COMPILE_DEPTH) {
            return;
        }
        note->op_arrays[note->depth++] = context->op_array;
        context = context->prev;
    }
    note->whole = true;
}

/* include_once, and the engine's own autoloader, count a file as included before it
 * is compiled.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute.c zend_include_or_eval();
 *       ext/spl/php_spl.c spl_autoload() */
static bool oxphp_compile_counts_first(const zend_execute_data *caller) {
    if (caller == NULL || caller->func == NULL) {
        return false;
    }
    if (ZEND_USER_CODE(caller->func->type)) {
        return caller->opline->opcode == ZEND_INCLUDE_OR_EVAL &&
               (caller->opline->extended_value == ZEND_INCLUDE_ONCE ||
                caller->opline->extended_value == ZEND_REQUIRE_ONCE);
    }
    return caller->func->common.function_name != NULL &&
           zend_string_equals_literal(caller->func->common.function_name, "spl_autoload");
}

/* The engine keeps the first two of these stacks from what an error handler compiles, and
 * none from what an output handler does, and it frees all three on a compile error. Where
 * opcache_compile_file() catches that, the compile around goes on and needs its own.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend.c zend_error_zstr_at();
 *       main/main.c php_error_cb() */
static void oxphp_compile_stack_set_aside(zend_stack *aside, zend_stack *stack) {
    aside->top = 0;
    if (UNEXPECTED(stack->top != 0)) {
        *aside = *stack;
        stack->top = stack->max = 0;
        stack->elements = NULL;
    }
}

static void oxphp_compile_stack_put_back(zend_stack *stack, const zend_stack *aside) {
    if (UNEXPECTED(aside->top != 0)) {
        zend_stack_destroy(stack);
        *stack = *aside;
    }
}

/* The scanner's state is moved, for another text to be scanned from the start, and the
 * parser's with it, which nothing else puts back past that text. The compiler's is copied:
 * a compile inside another begins its own, but for the options, which it is given. */
static void oxphp_compiler_state_take(oxphp_compiler_state *state) {
    zend_save_lexical_state(&state->lex_state);
    /* That leaves these on the thread, and restoring another state frees the first. */
    LANG_SCNG(script_filtered) = NULL;
    CG(ast) = NULL;
    CG(ast_arena) = NULL;
    state->doc_comment = CG(doc_comment);
    CG(doc_comment) = NULL;
    state->extra_fn_flags = CG(extra_fn_flags);
    state->increment_lineno = CG(increment_lineno);
    oxphp_compile_stack_set_aside(&state->loop_vars, &CG(loop_var_stack));
    oxphp_compile_stack_set_aside(&state->delayed_oplines, &CG(delayed_oplines_stack));
    oxphp_compile_stack_set_aside(&state->short_circuits, &CG(short_circuiting_opnums));
    state->context = CG(context);
    state->file_context = CG(file_context);
    state->active_op_array = CG(active_op_array);
    state->active_class_entry = CG(active_class_entry);
    state->current_linking_class = CG(current_linking_class);
    state->memoized_exprs = CG(memoized_exprs);
    state->memoize_mode = CG(memoize_mode);
    state->compiler_options = CG(compiler_options);
    state->in_compilation = CG(in_compilation);
    state->encoding_declared = CG(encoding_declared);
    state->skip_shebang = CG(skip_shebang);
}

static void oxphp_compiler_state_put_moved(const oxphp_compiler_state *state) {
    zend_restore_lexical_state((zend_lex_state *) &state->lex_state);
    CG(doc_comment) = state->doc_comment;
    CG(extra_fn_flags) = state->extra_fn_flags;
    CG(increment_lineno) = state->increment_lineno;
    oxphp_compile_stack_put_back(&CG(loop_var_stack), &state->loop_vars);
    oxphp_compile_stack_put_back(&CG(delayed_oplines_stack), &state->delayed_oplines);
    oxphp_compile_stack_put_back(&CG(short_circuiting_opnums), &state->short_circuits);
}

static void oxphp_compiler_state_put_copied(const oxphp_compiler_state *state) {
    CG(context) = state->context;
    CG(file_context) = state->file_context;
    CG(active_op_array) = state->active_op_array;
    CG(active_class_entry) = state->active_class_entry;
    CG(current_linking_class) = state->current_linking_class;
    CG(memoized_exprs) = state->memoized_exprs;
    CG(memoize_mode) = state->memoize_mode;
    CG(compiler_options) = state->compiler_options;
    CG(in_compilation) = state->in_compilation;
    CG(encoding_declared) = state->encoding_declared;
    CG(skip_shebang) = state->skip_shebang;
}

static void oxphp_compiler_state_swap(oxphp_compiler_state *found) {
    oxphp_compiler_state live;
    oxphp_compiler_state_take(&live);
    oxphp_compiler_state_put_moved(found);
    oxphp_compiler_state_put_copied(found);
    *found = live;
}

static void oxphp_compiler_enter(oxphp_compiler_state *found) {
    oxphp_compiler_state_take(found);
    /* For what runs ahead of PHP's own save: with a compile in progress,
     * highlight_string() reads the name without a look at whether there is one.
     * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend.c
     *       zend_make_compiled_string_description() */
    if (found->lex_state.filename != NULL) {
        zend_set_compiled_filename(found->lex_state.filename);
    }
    if (oxphp_compiler_outermost == NULL) {
        oxphp_compiler_outermost = found;
    }
}

static void oxphp_compiler_leave(const oxphp_compiler_state *found) {
    if (oxphp_compiler_outermost == found) {
        oxphp_compiler_outermost = NULL;
    }
    /* A bailout out of PHP's scan loses the frame its save kept the name in, which
     * otherwise is back by now. */
    zend_string *name = found->lex_state.filename;
    if (name != NULL && CG(compiled_filename) != name) {
        zend_string_release(name);
    }
    oxphp_compiler_state_put_moved(found);
}

static void oxphp_open_compile_drop_note(void) {
    oxphp_open_compile.innermost = NULL;
    oxphp_open_compile.in_compilation = false;
}

static void oxphp_compile_begin(oxphp_compile_mark *mark, zend_string *source, zend_file_handle *file_handle) {
    if (UNEXPECTED(oxphp_open_compiles != NULL)) {
        oxphp_open_compile_take_note();
        mark->outer_note = oxphp_open_compile;
    }
    oxphp_open_compile_drop_note();
    mark->source = source;
    mark->file_handle = file_handle;
    oxphp_compiler_enter(&mark->found);
#if PHP_VERSION_ID >= 80500
    mark->recording = EG(record_errors);
#endif
    mark->caller = EG(current_execute_data);
    mark->counted_included = oxphp_compile_counts_first(mark->caller);
    mark->functions = zend_hash_num_elements(CG(function_table));
    mark->classes = zend_hash_num_elements(CG(class_table));
    mark->errors_heard = oxphp_errors_heard;
    mark->header_callback = oxphp_header_callback_is_set();
    /* OPcache counts what a file it caches declares as how far the function and class
     * tables' used parts grow over the compile. User code can run in the middle: what
     * displays the compile's warnings on 8.4, and a stream wrapper registered over `file`
     * that reads the text. A request run while that code parked, or had suspended the Fiber
     * the compile runs in, could take a file that failed to load off the tables and shrink
     * their used parts inside the count: the script cached would lack the file's first
     * functions or classes, or the count fall below zero and the server abort. It would
     * compile with the options OPcache sets for the file, too.
     * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/opcache/ZendAccelerator.c
     *       opcache_compile_file(), persistent_compile_file() */
    const bool counted = CG(compiler_options) & ZEND_COMPILE_IGNORE_OTHER_FILES;
    mark->switch_blocked = counted && oxphp_fiber_switch_block_inside();
    /* Nor any compile a request or task runs on its own context. The compiler's and the
     * scanner's state is the thread's, and a compile saves the one it interrupts and puts
     * it back as it ends: user code run in the middle of one that parked would let another
     * request compile and park in its own, and the two end in the wrong order, each with
     * the other's text and stacks. One in a Fiber the application started is left free, as
     * a parking count it raised would stay up for as long as the Fiber is kept suspended:
     * its state goes with the Fiber's stack instead, see oxphp_call_cells_switch().
     * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_language_scanner.l compile_file(),
     *       zend_save_lexical_state(), zend_restore_lexical_state() */
    mark->parks_held = counted || !oxphp_in_application_fiber();
    oxphp_park_blocked += mark->parks_held;
    mark->within = EG(current_fiber_context);
    mark->outer = oxphp_open_compiles;
    oxphp_open_compiles = mark;
}

/* Not always the innermost where every fiber shares the thread's cells, see
 * oxphp_call_cells_minit(): the code that runs in the middle of one can have another wait in
 * a Fiber, or in another request, and be over first. */
static void oxphp_compile_take_off(const oxphp_compile_mark *mark) {
    oxphp_compile_mark **link = &oxphp_open_compiles;
    while (*link != mark) {
        link = &(*link)->outer;
    }
    *link = mark->outer;
    oxphp_park_blocked -= mark->parks_held;
    if (mark->switch_blocked) {
        zend_fiber_switch_unblock();
    }
}

static void oxphp_compile_end(oxphp_compile_mark *mark) {
    oxphp_compile_take_off(mark);
    oxphp_compiler_leave(&mark->found);
    /* For the compile this one ran in the middle of, which a bailout can leave with no
     * other error raised: when this one was made by what displays its error. Or for one
     * that is over and reports what it recorded, and must not take this one's for its own. */
    if (UNEXPECTED(mark->outer != NULL)) {
        oxphp_open_compile = mark->outer_note;
    } else {
        oxphp_open_compile_drop_note();
    }
}

/* Whether what holds `op_array` while it is compiled gives it back: the function it is
 * nested in, the class it is a method of, or the function table, where a function goes
 * once its body has been compiled but for the last checks (pass_two()). */
static bool oxphp_open_op_array_is_held(const zend_op_array *op_array, const zend_op_array *within) {
    for (uint32_t i = within->num_dynamic_func_defs; i > 0; i--) {
        if (within->dynamic_func_defs[i - 1] == op_array) {
            return true;
        }
    }
    const HashTable *functions = op_array->scope != NULL ? &op_array->scope->function_table : CG(function_table);
    return op_array->function_name != NULL &&
           zend_hash_find_ptr_lc(functions, op_array->function_name) == op_array;
}

#if PHP_VERSION_ID >= 80500
/* The attributes of the script's constants. destroy_op_array() finds them through the
 * operands as pass_two() leaves them, and this script has not come to that, or not to the
 * end of it. They are the only pointers among a script's literals.
 * SYNC: php-src 8.5.14 / 8.6.1 Zend/zend_compile.c zend_compile_const_decl();
 *       Zend/zend_opcode.c destroy_op_array(), pass_two() */
static void oxphp_open_script_release_attributes(zend_op_array *script) {
    if (!(script->fn_flags & ZEND_ACC_PTR_OPS)) {
        return;
    }
    script->fn_flags &= ~ZEND_ACC_PTR_OPS;
    for (uint32_t i = 0; i < script->last_literal; i++) {
        if (Z_TYPE(script->literals[i]) == IS_PTR) {
            zend_hash_release(Z_PTR(script->literals[i]));
        }
    }
}
#endif

/* What the compile was building: the script, the functions nested in it and the classes
 * it was in the middle of. No code can have reached any of it. The classes are in no
 * table yet: each is added to the class table once its body has been compiled. */
static void oxphp_compile_release_open(void) {
    const oxphp_open_compile_note *note = &oxphp_open_compile;
    zend_class_entry *classes[OXPHP_OPEN_COMPILE_DEPTH + 1];
    uint32_t class_count = 0;
    if (note->ce != NULL) {
        classes[class_count++] = note->ce;
    }
    zend_op_array *script = note->op_arrays[note->depth - 1];
    for (uint32_t i = 0; i + 1 < note->depth; i++) {
        zend_op_array *op_array = note->op_arrays[i];
        zend_class_entry *scope = op_array->scope;
        if (scope != NULL && (class_count == 0 || classes[class_count - 1] != scope)) {
            classes[class_count++] = scope;
        }
        if (!oxphp_open_op_array_is_held(op_array, note->op_arrays[i + 1])) {
            destroy_op_array(op_array);
        }
    }
#if PHP_VERSION_ID >= 80500
    oxphp_open_script_release_attributes(script);
#endif
    destroy_op_array(script);
    efree_size(script, sizeof(zend_op_array));
    for (uint32_t i = 0; i < class_count; i++) {
        zval ce;
        ZVAL_PTR(&ce, classes[i]);
        destroy_zend_class(&ce);
    }
}

/* Take what the compile declared off the table it went into. `file` is told by address:
 * a script has a string of its own for its name. What has been added behind the table's
 * first `before` entries can be another file's, compiled by user code that ran in the
 * middle of this one.
 * `destroy`: nothing can have got hold of it. */
static void oxphp_compile_withdraw(HashTable *table, uint32_t before, const zend_string *file, bool destroy) {
    const dtor_func_t destructor = table->pDestructor;
    if (!destroy) {
        table->pDestructor = NULL;
    }
    uint32_t left = zend_hash_num_elements(table);
    for (uint32_t i = table->nNumUsed; left > before && i > 0; i--) {
        Bucket *entry = &table->arData[i - 1];
        if (Z_ISUNDEF(entry->val)) {
            continue;
        }
        left--;
        if (table == CG(function_table)) {
            const zend_function *function = Z_PTR(entry->val);
            if (function->type != ZEND_USER_FUNCTION || function->op_array.filename != file) {
                continue;
            }
        } else {
            const zend_class_entry *ce = Z_PTR(entry->val);
            if (ce->type != ZEND_USER_CLASS || ce->info.user.filename != file) {
                continue;
            }
            if (ZSTR_HAS_CE_CACHE(ce->name) && ZSTR_GET_CE_CACHE(ce->name) == ce) {
                ZSTR_SET_CE_CACHE(ce->name, NULL);
            }
        }
        zend_hash_del_bucket(table, entry);
    }
    table->pDestructor = destructor;
    /* No gap is left. OPcache counts what a compile declared as how far the table's used
     * part grew, and a compile that grows a table with gaps packs it instead: the count
     * comes out short, or below zero and the server aborts.
     * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/opcache/ZendAccelerator.c opcache_compile_file();
     *       Zend/zend_hash.c zend_hash_do_resize() */
    if (!HT_IS_WITHOUT_HOLES(table)) {
        zend_hash_rehash(table);
    }
}

/* Close the file, as the caller would have. One caller goes on: opcache_compile_file()
 * catches the bailout, then names the file in a warning and destroys the handle. That of
 * an include is gone with the opcode, and a name left on its handle stays allocated.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_stream.c zend_destroy_file_handle();
 *       ext/opcache/zend_accelerator_module.c opcache_compile_file() */
static void oxphp_compile_close_file(zend_file_handle *file_handle, const zend_execute_data *caller) {
    if (!file_handle->in_list) {
        return;
    }
    const bool included = caller != NULL && caller->func != NULL && ZEND_USER_CODE(caller->func->type);
    zend_string *name = zend_string_copy(file_handle->filename);
    const bool primary_script = file_handle->primary_script;
    /* That runs PHP for the stream of a user wrapper, with the request half unwound:
     * another must not run meanwhile, nor this one go on from where it started the Fiber
     * it is in, and a fatal there must not take the place of the one the recovery is to
     * start from. */
    const oxphp_bailout_site bailout_frame = oxphp_bailout_frame;
    const bool switch_blocked = oxphp_fiber_switch_block_inside();
    oxphp_park_blocked++;
    zend_try {
        zend_destroy_file_handle(file_handle);
    } zend_end_try();
    oxphp_park_blocked--;
    if (switch_blocked) {
        zend_fiber_switch_unblock();
    }
    oxphp_bailout_frame = bailout_frame;
    if (!included) {
        zend_stream_init_filename_ex(file_handle, name);
        file_handle->primary_script = primary_script;
    }
    zend_string_release(name);
}

/* The text of an eval or the path of an include, where that is a temporary: the opcode
 * gives it up once the compile has returned. One that includes a file once compiles it
 * under its resolved path, and holds that in a local.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_INCLUDE_OR_EVAL;
 *       Zend/zend_execute.c zend_include_or_eval() */
static void oxphp_compile_release_operand(zend_execute_data *caller, zend_string *given) {
    if (caller == NULL || caller->func == NULL || !ZEND_USER_CODE(caller->func->type) ||
        caller->opline->opcode != ZEND_INCLUDE_OR_EVAL) {
        return;
    }
    const zend_op *opline = caller->opline;
    const bool once = opline->extended_value == ZEND_INCLUDE_ONCE || opline->extended_value == ZEND_REQUIRE_ONCE;
    if (opline->op1_type & (IS_TMP_VAR | IS_VAR)) {
        zval *operand = ZEND_CALL_VAR(caller, opline->op1.var);
        if (Z_TYPE_P(operand) == IS_STRING && (once || Z_STR_P(operand) == given)) {
            zend_string *path = Z_STR_P(operand);
            ZVAL_UNDEF(operand);
            zend_string_release(path);
        }
    }
    if (once) {
        zend_string_release(given);
    }
}

/* The copy of an evaluated text the scanner reads, which compile_string() holds in a
 * local: what `yy_start` is at, but for a script converted from another encoding. With
 * a file the scanner reads the handle's buffer instead.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_language_scanner.l compile_string(),
 *       zend_prepare_string_for_scanning(), open_file_for_scanning() */
static void oxphp_compile_release_scanned(const oxphp_compile_mark *mark) {
    unsigned char *text = LANG_SCNG(yy_start);
    if (text != NULL && text != mark->found.lex_state.yy_start && LANG_SCNG(yy_in) == NULL && !CG(multibyte)) {
        zend_string_release((zend_string *) (text - _ZSTR_HEADER_SIZE));
    }
}

static void oxphp_imports_drop(HashTable *imports) {
    if (imports != NULL) {
        zend_hash_destroy(imports);
        efree(imports);
    }
}

/* Undo the innermost compile. One that another is open inside of, in a Fiber that waits,
 * is left: what the compiler is at is the other's, which can still go on. */
static ZEND_COLD void oxphp_compile_abandoned(oxphp_compile_mark *mark) {
    if (oxphp_open_compiles != mark) {
        oxphp_compile_take_off(mark);
        return;
    }
    zend_string *const source = mark->source;
    zend_file_handle *const file_handle = mark->file_handle;
    const oxphp_open_compile_note *note = &oxphp_open_compile;
    const bool building = CG(context).op_array != mark->found.context.op_array;
    const bool noted = building && note->innermost == CG(context).op_array;
    const bool worker = oxphp_schedulers_on_thread != 0;

    if (worker) {
        /* The engine forgets the name on its way out of a compile error. */
        const zend_string *file = noted ? note->innermost->filename : CG(compiled_filename);
        /* Once something has been declared, user code runs in the middle of a compile only
         * to hear of an error in it: as the error handler, or as what its display goes
         * through. */
        const bool unseen = noted && oxphp_errors_heard == mark->errors_heard && !mark->header_callback &&
                            !oxphp_output_goes_through_user_code();
        if (file != NULL) {
            zend_string_addref((zend_string *) file);
        }
        if (noted && note->whole) {
            oxphp_compile_release_open();
        }
        if (file != NULL) {
            oxphp_compile_withdraw(CG(function_table), mark->functions, file, unseen);
            oxphp_compile_withdraw(CG(class_table), mark->classes, file, unseen);
            zend_string_release((zend_string *) file);
        }
        if (mark->counted_included && file_handle != NULL && file_handle->opened_path != NULL) {
            zend_hash_del(&EG(included_files), file_handle->opened_path);
        }
        if (source != NULL) {
            oxphp_compile_release_scanned(mark);
        }
        oxphp_compile_release_operand(mark->caller, source != NULL ? source : file_handle->filename);
    }

    if (building) {
        if (CG(context).brk_cont_array != NULL) {
            efree(CG(context).brk_cont_array);
        }
        if (CG(context).labels != NULL) {
            zend_hash_destroy(CG(context).labels);
            FREE_HASHTABLE(CG(context).labels);
        }
        oxphp_imports_drop(CG(file_context).imports);
        oxphp_imports_drop(CG(file_context).imports_function);
        oxphp_imports_drop(CG(file_context).imports_const);
        if (CG(file_context).current_namespace != NULL) {
            zend_string_release(CG(file_context).current_namespace);
        }
        zend_hash_destroy(&CG(file_context).seen_symbols);
    }

    /* zend_compile() destroys its arena without clearing CG(ast_arena), and from 8.5
     * compile_file() then reports the errors it recorded, through user code that can
     * bail out. Where the flag was up already, as in what displays an error of another
     * compile, it does not tell the two apart, and the arena is left. */
    bool arena_live = CG(ast_arena) != NULL;
#if PHP_VERSION_ID >= 80500
    if (file_handle != NULL && !mark->recording) {
        arena_live = arena_live && (building || (note->in_compilation && !mark->found.in_compilation));
    }
    if (file_handle != NULL) {
        /* Ended whoever started it: compile_file() and OPcache's paths that compile
         * without caching end theirs only on return, nothing resumes a compile a bailout
         * left, and a worker would record every later error instead of reporting it.
         * SYNC: php-src 8.5.14 / 8.6.1 ext/opcache/ZendAccelerator.c
         *       persistent_compile_file() */
        oxphp_recorded_errors_drop();
    }
#endif
    if (arena_live) {
        zend_arena_destroy(CG(ast_arena));
    }

    /* The engine empties these itself on its way out of a compile error, unless showing
     * the error cut it short; not for a fatal in user code that ran in the middle. */
    CG(loop_var_stack).top = 0;
    CG(delayed_oplines_stack).top = 0;
    CG(short_circuiting_opnums).top = 0;
    oxphp_compiler_state_put_copied(&mark->found);
    oxphp_compile_end(mark);
    if (worker && file_handle != NULL) {
        oxphp_compile_close_file(file_handle, mark->caller);
    }
}

/* True when it bailed out. This and the one for a text are functions of their own: the
 * caller's mark is written to while its stack is switched out, and only there is it safe from
 * the longjmp. */
static zend_never_inline bool oxphp_compile_file_bails(zend_file_handle *file_handle, int type,
                                                       zend_op_array **op_array) {
    volatile bool bailed = false;
    zend_try {
        *op_array = oxphp_next_compile_file(file_handle, type);
    } zend_catch {
        bailed = true;
    } zend_end_try();
    return bailed;
}

static zend_op_array *oxphp_compile_file(zend_file_handle *file_handle, int type) {
    oxphp_compile_mark mark;
    zend_op_array *op_array = NULL;
    /* spl_autoload() opens its file itself, not through zend_stream_open_function.
     * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/spl/php_spl.c spl_autoload() */
    oxphp_stream_size_guard(file_handle);
    oxphp_compile_begin(&mark, NULL, file_handle);
    if (oxphp_compile_file_bails(file_handle, type, &op_array)) {
        oxphp_compile_abandoned(&mark);
        zend_bailout();
    }
    oxphp_compile_end(&mark);
    return op_array;
}

/* ── A file that did not load ──
 *
 * What a file declares stays for as long as the worker does, and so does its name among
 * the files include_once passes by. PHP has both go with the request. So one that does not
 * load, for an error in it or in a file it loads ahead of its own class, is taken off
 * again: corrected, or with what it needs there the next time, it loads like any other.
 * Its functions and classes are not destroyed, as they can be in use. */

/* How much was declared and included ahead of a compile, in a slot of the code it gave: for
 * what that code declares to be told from what another include of the file did. Zero where
 * that is not known. */
#define OXPHP_LOAD_MARK_BITS 21

static int oxphp_code_slot = -1;

static uintptr_t oxphp_load_mark(const zend_compiler_globals *cg, const zend_executor_globals *eg,
                                 bool counted_first) {
    const uint32_t functions = zend_hash_num_elements(cg->function_table);
    const uint32_t classes = zend_hash_num_elements(cg->class_table);
    const uint32_t included = zend_hash_num_elements(&eg->included_files) - counted_first;
    if ((functions | classes | included) >> OXPHP_LOAD_MARK_BITS != 0) {
        return 0;
    }
    return functions | (uintptr_t) classes << OXPHP_LOAD_MARK_BITS |
           (uintptr_t) included << (2 * OXPHP_LOAD_MARK_BITS);
}

static void oxphp_unload(zend_string *file, uintptr_t mark) {
    if (mark == 0) {
        return;
    }
    const uint32_t count = (1u << OXPHP_LOAD_MARK_BITS) - 1;
    oxphp_compile_withdraw(CG(function_table), mark & count, file, false);
    oxphp_compile_withdraw(CG(class_table), (mark >> OXPHP_LOAD_MARK_BITS) & count, file, false);
    const zval *included = zend_hash_find(&EG(included_files), file);
    if (included == NULL) {
        return;
    }
    /* Counted, not told by the place: that moves as the table is packed to grow. */
    uint32_t ahead = zend_hash_num_elements(&EG(included_files));
    for (const Bucket *entry = EG(included_files).arData + EG(included_files).nNumUsed - 1;; entry--) {
        ahead -= !Z_ISUNDEF(entry->val);
        if (&entry->val == included) {
            break;
        }
    }
    if (ahead >= mark >> (2 * OXPHP_LOAD_MARK_BITS)) {
        zend_hash_del(&EG(included_files), file);
    }
}

/* The files an exception kept from loading, for the end of the request: until then a
 * second include_once passes one by, as in PHP. One for which there is no room stays. */
#define OXPHP_FAILED_LOADS 16

typedef struct {
    const oxphp_request_fiber *owner;
    zend_string *file;
    zend_string *class_name; /* as the table has it, of one it was linking; NULL where it did not compile */
    uintptr_t mark;
} oxphp_failed_load;

static __thread oxphp_failed_load oxphp_failed_loads[OXPHP_FAILED_LOADS];
static __thread uint32_t oxphp_failed_load_count = 0;

static void oxphp_load_failed(zend_string *file, zend_string *class_name, uintptr_t mark) {
    if (file == NULL || mark == 0 || oxphp_current_fiber == NULL ||
        oxphp_failed_load_count == OXPHP_FAILED_LOADS) {
        return;
    }
    oxphp_failed_loads[oxphp_failed_load_count++] = (oxphp_failed_load) {
        .owner = oxphp_current_fiber,
        .file = zend_string_copy(file),
        .class_name = class_name != NULL ? zend_string_copy(class_name) : NULL,
        .mark = mark,
    };
}

/* At the end of a request or a task. Where the class is there by now, the file has loaded
 * since, and would not load again. */
static void oxphp_unload_failed(const oxphp_request_fiber *fiber) {
    for (uint32_t i = oxphp_failed_load_count; i > 0; i--) {
        const oxphp_failed_load failed = oxphp_failed_loads[i - 1];
        if (failed.owner != fiber) {
            continue;
        }
        oxphp_failed_loads[i - 1] = oxphp_failed_loads[--oxphp_failed_load_count];
        const zend_class_entry *ce =
            failed.class_name != NULL ? zend_hash_find_ptr(CG(class_table), failed.class_name) : NULL;
        if (ce == NULL || !(ce->ce_flags & ZEND_ACC_LINKED)) {
            oxphp_unload(failed.file, failed.mark);
        }
        zend_string_release(failed.file);
        if (failed.class_name != NULL) {
            zend_string_release(failed.class_name);
        }
    }
}

/* Around OPcache's own, which serves most files without a compile. */
static zend_op_array *(*oxphp_next_load_file)(zend_file_handle *, int) = NULL;

static zend_op_array *oxphp_load_file(zend_file_handle *file_handle, int type) {
    if (oxphp_schedulers_on_thread == 0) {
        return oxphp_next_load_file(file_handle, type);
    }
    /* Looked up once, where EG() does it at every use: each is a call, and a small cached
     * file is loaded in the time a few dozen of them take. */
    const zend_executor_globals *const eg = TSRMG_FAST_BULK(executor_globals_offset, zend_executor_globals *);
    const zend_compiler_globals *const cg = TSRMG_FAST_BULK(compiler_globals_offset, zend_compiler_globals *);
    const uintptr_t mark = oxphp_load_mark(cg, eg, oxphp_compile_counts_first(eg->current_execute_data));
    const zend_object *pending = eg->exception;
    zend_op_array *op_array = oxphp_next_load_file(file_handle, type);
    if (op_array != NULL) {
        op_array->reserved[oxphp_code_slot] = (void *) mark;
    }
    if (UNEXPECTED(eg->exception != pending)) {
        oxphp_load_failed(op_array != NULL ? op_array->filename : file_handle->opened_path, NULL, mark);
    }
    return op_array;
}

/* The name that the class the opcode declares goes by in the table; NULL where it declares
 * none. One that has a name of its own takes that on being linked, and has another, the
 * constant next to it, until then.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_DECLARE_CLASS,
 *       ZEND_DECLARE_CLASS_DELAYED, ZEND_DECLARE_ANON_CLASS */
static const zval *oxphp_declared_class(const zend_execute_data *ex) {
    const zend_op_array *op_array = &ex->func->op_array;
    const zend_op *opline = ex->opline;
    if (opline < op_array->opcodes || opline >= op_array->opcodes + op_array->last) {
        return NULL;
    }
    switch (opline->opcode) {
        case ZEND_DECLARE_CLASS:
        case ZEND_DECLARE_CLASS_DELAYED:
        case ZEND_DECLARE_ANON_CLASS:
            return RT_CONSTANT(opline, opline->op1);
        default:
            return NULL;
    }
}

static bool oxphp_frame_is_script(const zend_execute_data *ex);
static inline uint32_t oxphp_in_autoload_count(void);

static bool oxphp_frame_catches(const zend_execute_data *ex) {
    const zend_op_array *op_array = &ex->func->op_array;
    const uint32_t at = ex->opline - op_array->opcodes;
    for (int i = 0; i < op_array->last_try_catch; i++) {
        if (at >= op_array->try_catch_array[i].try_op && at < op_array->try_catch_array[i].catch_op) {
            return true;
        }
    }
    return false;
}

/* An exception thrown while a file links a class: by the engine, with what the class needs
 * not to be had, or by code that loads it. Whether it reaches the file is seen at the end
 * of the request, see oxphp_unload_failed(). */
static void (*oxphp_next_throw_hook)(zend_object *) = NULL;

static void oxphp_throw_hook(zend_object *exception) {
    const zend_execute_data *ex = EG(current_execute_data);
    if (oxphp_schedulers_on_thread != 0 && ex != NULL &&
        (oxphp_in_autoload_count() != 0 ||
         (ex->func != NULL && ZEND_USER_CODE(ex->func->type) && oxphp_declared_class(ex) != NULL))) {
        for (; ex != NULL; ex = ex->prev_execute_data) {
            if (!(ZEND_CALL_INFO(ex) & ZEND_CALL_CODE) || ex->func == NULL || oxphp_frame_is_script(ex)) {
                continue;
            }
            const zval *declared = oxphp_declared_class(ex);
            if (declared != NULL && !oxphp_frame_catches(ex)) {
                const zend_op_array *code = &ex->func->op_array;
                oxphp_load_failed(code->filename, Z_STR_P(declared), (uintptr_t) code->reserved[oxphp_code_slot]);
            }
        }
    }
    if (oxphp_next_throw_hook != NULL) {
        oxphp_next_throw_hook(exception);
    }
}

/* To link a class that OPcache holds, the engine puts a copy of it in the class table and
 * builds that up. These are the latest the thread began on, for one a fatal leaves half
 * built to be put back.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_inheritance.c zend_do_link_class(),
 *       zend_lazy_class_load() */
#define OXPHP_LINKED_FROM 64

static __thread zend_class_entry *oxphp_linked_from[OXPHP_LINKED_FROM];
static __thread uint32_t oxphp_linked_from_next = 0;

static zend_class_entry *(*oxphp_next_inheritance_cache_get)(zend_class_entry *, zend_class_entry *,
                                                             zend_class_entry **) = NULL;

static zend_class_entry *oxphp_inheritance_cache_get(zend_class_entry *ce, zend_class_entry *parent,
                                                     zend_class_entry **traits_and_interfaces) {
    zend_class_entry *linked = oxphp_next_inheritance_cache_get(ce, parent, traits_and_interfaces);
    if (linked == NULL) {
        oxphp_linked_from[oxphp_linked_from_next++ % OXPHP_LINKED_FROM] = ce;
    }
    return linked;
}

static zend_class_entry *oxphp_class_linked_from(const zend_class_entry *half_built) {
    for (uint32_t i = 0; i < OXPHP_LINKED_FROM; i++) {
        zend_class_entry *ce = oxphp_linked_from[i];
        if (ce != NULL && ce->name == half_built->name && ce->info.user.filename == half_built->info.user.filename &&
            ce->info.user.line_start == half_built->info.user.line_start) {
            return ce;
        }
    }
    return NULL;
}

static zend_class_entry *(*oxphp_next_inheritance_cache_add)(zend_class_entry *, zend_class_entry *,
                                                             zend_class_entry *, zend_class_entry **,
                                                             HashTable *) = NULL;

/* A class opcache.preload compiled but could not link, its parent not loaded say, is linked
 * by each request that loads it. OPcache would store the linked copy in memory a restart
 * frees, and the copy's address in the class as compiled, which a restart keeps as it is: the
 * next request to load the class would read whatever is at that address by then. The answer
 * is the one OPcache gives a request that runs without the cache, whose copy stays in the
 * memory of the request.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/opcache/ZendAccelerator.c
 *       zend_accel_inheritance_cache_add(), preload_restart() */
static zend_class_entry *oxphp_inheritance_cache_add(zend_class_entry *ce, zend_class_entry *proto,
                                                     zend_class_entry *parent,
                                                     zend_class_entry **traits_and_interfaces,
                                                     HashTable *dependencies) {
    if (proto->ce_flags & ZEND_ACC_PRELOADED) {
        return NULL;
    }
    return oxphp_next_inheritance_cache_add(ce, proto, parent, traits_and_interfaces, dependencies);
}

/* OPcache puts its hooks in as the last thing a module startup does. */
static void oxphp_fiber_after_startup(void) {
    if (oxphp_code_slot >= 0) {
        oxphp_next_load_file = zend_compile_file;
        zend_compile_file = oxphp_load_file;
        oxphp_next_throw_hook = zend_throw_exception_hook;
        zend_throw_exception_hook = oxphp_throw_hook;
    }
    if (zend_inheritance_cache_get != NULL) {
        oxphp_next_inheritance_cache_get = zend_inheritance_cache_get;
        zend_inheritance_cache_get = oxphp_inheritance_cache_get;
    }
    if (zend_inheritance_cache_add != NULL) {
        oxphp_next_inheritance_cache_add = zend_inheritance_cache_add;
        zend_inheritance_cache_add = oxphp_inheritance_cache_add;
    }
}

static zend_never_inline bool oxphp_compile_string_bails(zend_string *source, const char *filename,
                                                         zend_compile_position position,
                                                         zend_op_array **op_array) {
    volatile bool bailed = false;
    zend_try {
        *op_array = oxphp_next_compile_string(source, filename, position);
    } zend_catch {
        bailed = true;
    } zend_end_try();
    return bailed;
}

static zend_op_array *oxphp_compile_string(zend_string *source, const char *filename,
                                           zend_compile_position position) {
    oxphp_compile_mark mark;
    zend_op_array *op_array = NULL;
    const uintptr_t load_mark =
        oxphp_load_mark(TSRMG_FAST_BULK(compiler_globals_offset, zend_compiler_globals *),
                        TSRMG_FAST_BULK(executor_globals_offset, zend_executor_globals *), false);
    oxphp_compile_begin(&mark, source, NULL);
    if (oxphp_compile_string_bails(source, filename, position, &op_array)) {
        oxphp_compile_abandoned(&mark);
        zend_bailout();
    }
    oxphp_compile_end(&mark);
    if (op_array != NULL && oxphp_code_slot >= 0) {
        op_array->reserved[oxphp_code_slot] = (void *) load_mark;
    }
    return op_array;
}

/* The compiler's part of a stack, kept while that is switched out. */
typedef struct {
    oxphp_compiler_state *outermost;
    oxphp_compile_mark *open;
    oxphp_open_compile_note note;
} oxphp_compiler_cells;

static void oxphp_compiler_cells_out(oxphp_compiler_cells *cells) {
    cells->outermost = oxphp_compiler_outermost;
    if (oxphp_compiler_outermost == NULL) {
        return;
    }
    oxphp_compiler_state_swap(oxphp_compiler_outermost);
    cells->open = oxphp_open_compiles;
    cells->note = oxphp_open_compile;
    oxphp_compiler_outermost = NULL;
    oxphp_open_compiles = NULL;
}

static void oxphp_compiler_cells_in(const oxphp_compiler_cells *cells) {
    oxphp_compiler_outermost = cells->outermost;
    if (cells->outermost == NULL) {
        return;
    }
    oxphp_open_compiles = cells->open;
    oxphp_open_compile = cells->note;
    oxphp_compiler_state_swap(cells->outermost);
}

/* The compiles a Fiber that waits is in the middle of, whose C stack is about to go: in
 * `kept`, or among the thread's where every fiber shares them.
 * `undo`: where the code of its frames can still be read. */
static void oxphp_compiles_leave_fiber(const zend_fiber_context *context, const oxphp_compiler_cells *kept,
                                       bool undo) {
    /* The running stack can be in the middle of a compile too. */
    oxphp_compiler_cells running;
    if (kept != NULL) {
        oxphp_compiler_cells_out(&running);
        oxphp_compiler_cells_in(kept);
    }
    oxphp_compile_mark *mark = oxphp_open_compiles;
    while (mark != NULL) {
        if (mark->within != context) {
            mark = mark->outer;
            continue;
        }
        if (undo && mark == oxphp_open_compiles) {
            oxphp_open_compile_take_note();
            oxphp_compile_abandoned(mark);
        } else {
            oxphp_compile_take_off(mark);
        }
        /* From the start: closing the file can let go of another Fiber, and its marks with it. */
        mark = oxphp_open_compiles;
    }
    if (kept != NULL) {
        /* A scan around them, or what was not undone. */
        if (oxphp_compiler_outermost != NULL) {
            CG(loop_var_stack).top = 0;
            CG(delayed_oplines_stack).top = 0;
            CG(short_circuiting_opnums).top = 0;
            oxphp_compiler_state_put_copied(oxphp_compiler_outermost);
            oxphp_compiler_leave(oxphp_compiler_outermost);
        }
        oxphp_compiler_cells_in(&running);
    }
}

/* The one bailout the callback above never sees: a write to a request that has
 * been cancelled ends the request with zend_bailout() directly, with no error
 * reported ahead of it. Left unrecorded, the release walk has no frame to start
 * from and gives back nothing, so everything the request was holding at that
 * write stays allocated for the life of the worker, per request, with nothing in
 * the log. Reached by a write that comes before the interrupt: a request
 * cancelled while it was parked, whose interrupt was raised against a worker
 * that was not running it, resuming into a write; or a stream writing after its
 * client left and before the interrupt reaches it. And by the flush that finds
 * the client gone: oxphp_bridge_flush() checks again after the send that
 * recorded CLIENT_ABORT, so a stream that had sent its headers, and did not
 * call ignore_user_abort(true), ends here, in that same flush.
 *
 * A write is made from inside an opcode or an internal call, which leaves the
 * chain in the states the walk already handles for a fatal raised there — an
 * internal function reporting one, an opcode running out of memory — so it has
 * to be sound from every frame this records already. The chain, that is: what
 * giving those frames back runs is not always the same after a write as after a
 * fatal, and oxphp_recover() says how.
 *
 * Recorded the way the callback records, context and all, because the bailout is
 * the same one: a write made from inside a Fiber the request is running ends
 * that fiber first and the request after it, exactly as a fatal raised there
 * does, and leaves the request the same frames to give back along the same
 * route. */
void oxphp_fiber_record_cancel_bailout_frame(void) {
    /* And inside a cURL callback outside a worker, for the abandon that holds the
     * bailout; nothing else there reads the record a fatal leaves too. */
    if (oxphp_current_fiber != NULL
        || (oxphp_schedulers_on_thread == 0 && oxphp_callback_stacks_open != 0)) {
        oxphp_record_bailout_frame();
    }
    if (oxphp_compile_is_open()) {
        oxphp_open_compile_take_note();
    }
}

/* The writes a recovery's user code makes are the end of a request that is over,
 * not a script that has to be stopped — so a client that has left has them
 * dropped instead of ending the step they are made in. Not once a fatal has
 * been raised in the recovery: displaying that fatal is a write too, and a
 * write that returns lets the engine go on to flag every object alive on the
 * thread as destructed, the requests multiplexed beside this one included,
 * where one that bails out stops it short of that.
 *
 * Nor for longer than OXPHP_RECOVERY_WRITE_GRACE_NS after the first write it
 * dropped. The writes go nowhere, so a finite tail — closing a document, a last
 * event, an output handler's flush — is over in far less. What outlasts it is a
 * loop whose only exit is a failed write, an endless event loop or fpassthru()
 * of an upstream that does not end, and with parking held off for the whole
 * recovery and no time limit on a stream that asked for none, it would hold the
 * thread and every request on it until the server is stopped. Counted from the
 * first dropped write, so the work a destructor does before it writes is not
 * charged to it. Past it the write ends the step it is made in, as it would
 * outside a recovery — with an exception pending too: fpassthru() of a stream
 * that does not end goes on writing under the throw of an output handler, and
 * nothing in its loop looks at the slot. The exception such a bailout carries
 * out of the step is left to the drop after it (oxphp_recovery_drop_raised()).
 * SYNC: php-src/main/streams/streams.c _php_stream_passthru() */
#define OXPHP_RECOVERY_WRITE_GRACE_NS (1000LL * 1000 * 1000)

/* When the recovery the thread is in first dropped a write; 0 before that. */
static __thread int64_t oxphp_recovery_writes_since_ns = 0;

bool oxphp_fiber_recovery_absorbs_writes(void) {
    if (oxphp_recovery_depth == 0 || oxphp_fatal_bailed) {
        return false;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const int64_t now_ns = (int64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
    if (oxphp_recovery_writes_since_ns == 0) {
        oxphp_recovery_writes_since_ns = now_ns;
    }
    return now_ns - oxphp_recovery_writes_since_ns < OXPHP_RECOVERY_WRITE_GRACE_NS;
}

/* Server messages go to the SAPI's logger, which is the server log, rather than
 * through php_log_err(). With error_log naming a file, that one writes the line
 * only there, and builds it with emalloc first — which on a path past a bailout,
 * with the failed request's memory still held, can run past memory_limit again
 * and bail out of code that has not finished its own cleanup; and it leaves
 * PG(in_error_log) up when it does, which silences every later line PHP logs
 * on the thread.
 * SYNC: php-src/main/main.c php_log_err_with_severity() */
void oxphp_log_server(const char *line) {
    if (sapi_module.log_message != NULL) {
        sapi_module.log_message(line, OXPHP_LOG_SERVER);
    }
}

static void oxphp_exec_timer_minit(void);
static void oxphp_call_cells_minit(void);
static void oxphp_error_handler_call_observer(int type, zend_string *file, uint32_t line,
                                              zend_string *message);
static zend_result oxphp_fiber_post_startup(void);
static void oxphp_object_handlers_minit(void);
static zend_result (*oxphp_fiber_next_post_startup_cb)(void) = NULL;

void oxphp_fiber_minit(void) {
    if (!oxphp_next_error_cb) {
        /* Installed from MINIT, not from a later hook. A zend_extension that
         * replaces zend_error_cb — Xdebug — does it in its own RINIT, every
         * request, after any post-startup install of ours, so no install point of
         * ours can wrap it. What decides whether the recorder is reached is only
         * what zend_error_cb held when that extension ran its MINIT: the extension
         * saves that callback and, outside its develop mode, chains to it.
         * Installing at MINIT puts the recorder in that slot before the extension's
         * MINIT records it. Under Xdebug's develop mode the extension chains to no
         * one, so a fatal there is never recorded and its abandoned frames leak
         * rather than being released — a safe degradation under a dev-only
         * extension, not corruption.
         * SYNC: xdebug 3.5.3 src/base/base.c — xdebug_base_minit saves the current
         *       cb, xdebug_base_rinit installs xdebug's, xdebug_error_cb skips the
         *       chain to the saved cb in develop mode. */
        oxphp_next_error_cb = zend_error_cb;
        zend_error_cb = oxphp_bailout_frame_cb;
        /* Its own list, walked only when the engine destroys a fiber context —
         * registering it costs nothing anywhere else, and in particular does not
         * turn on the observation of calls. */
        zend_observer_fiber_destroy_register(oxphp_fiber_hand_on_bailout_frame);
        oxphp_call_cells_minit();
        /* Its own list too, walked only as an error is raised. */
        zend_observer_error_register(oxphp_error_handler_call_observer);
        oxphp_fiber_next_post_startup_cb = zend_post_startup_cb;
        zend_post_startup_cb = oxphp_fiber_post_startup;
    }

    if (!oxphp_next_compile_file) {
        /* At MINIT, ahead of OPcache's post-startup install: OPcache then wraps
         * zend_compile_file and calls it for every file it does not serve from
         * cache. */
        oxphp_next_compile_file = zend_compile_file;
        zend_compile_file = oxphp_compile_file;
        oxphp_next_compile_string = zend_compile_string;
        zend_compile_string = oxphp_compile_string;
    }

    oxphp_bridge_set_after_startup_fn(oxphp_fiber_after_startup);
    oxphp_exec_timer_minit();
    oxphp_object_handlers_minit();

    memset(&oxphp_fiber_loop_fn, 0, sizeof(oxphp_fiber_loop_fn));
    oxphp_fiber_loop_fn.type = ZEND_INTERNAL_FUNCTION;
    oxphp_fiber_loop_fn.fn_flags = ZEND_ACC_PUBLIC;
    oxphp_fiber_loop_fn.function_name =
        zend_string_init_interned("oxphp fiber loop", sizeof("oxphp fiber loop") - 1, 1);
    oxphp_fiber_loop_fn.handler = oxphp_fiber_loop_handler;
}

/* ZVAL_UNDEF on function_name is load-bearing: zend_fiber_execute and
 * zend_fiber_object_free both zval_ptr_dtor it, and that is a no-op on UNDEF. */
void oxphp_fiber_loop_fci(zend_fcall_info *fci, zend_fcall_info_cache *fcc) {
    memset(fci, 0, sizeof(*fci));
    memset(fcc, 0, sizeof(*fcc));
    fci->size = sizeof(*fci);
    ZVAL_UNDEF(&fci->function_name);
    fcc->function_handler = (zend_function *)&oxphp_fiber_loop_fn;
}

/* One a request or a task runs in, as against one its code made. */
static bool oxphp_fiber_is_ours(const zend_fiber *fiber) {
    return fiber->fci_cache.function_handler == (const zend_function *) &oxphp_fiber_loop_fn;
}

/* ─── Forward declarations ─────────────────────────────── */

static void oxphp_claim_release_fiber(oxphp_request_fiber *fiber);
static void oxphp_fiber_forget_io_names(oxphp_request_fiber *fiber);
static void oxphp_claim_reset_if_empty(void);
static inline void oxphp_fiber_clear_suspend(oxphp_request_fiber *fiber);
static void oxphp_session_restore(oxphp_request_fiber *fiber);
static void oxphp_session_settle(oxphp_request_fiber *fiber);
static void oxphp_url_rewriter_drop(oxphp_request_fiber *fiber);

/* ─── Scans that run user code in the middle ──────────── */

/* What the INI scanner and parser are at. The engine saves none of it for a scan inside
 * another.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_ini_scanner.l init_ini_scanner(),
 *       shutdown_ini_scanner(); Zend/zend_ini_parser.y zend_parse_ini_file(),
 *       zend_parse_ini_string(); ext/standard/basic_functions.c
 *       php_ini_parser_cb_with_sections() */
typedef struct {
    zend_ini_scanner_globals scanner;
    struct _zend_ini_parser_param *parser_param;
    bool unbuffered_errors;
    zval active_section;
} oxphp_ini_scan_found;

/* As oxphp_compiler_outermost is, for INI scans. */
static __thread oxphp_ini_scan_found *oxphp_ini_scan_outermost = NULL;

static void oxphp_ini_scan_take(oxphp_ini_scan_found *found) {
    found->scanner = *TSRMG_FAST_BULK(ini_scanner_globals_offset, zend_ini_scanner_globals *);
    found->parser_param = CG(ini_parser_param);
    found->unbuffered_errors = CG(ini_parser_unbuffered_errors);
    ZVAL_COPY_VALUE(&found->active_section, &BG(active_ini_file_section));
}

static void oxphp_ini_scan_put(const oxphp_ini_scan_found *found) {
    *TSRMG_FAST_BULK(ini_scanner_globals_offset, zend_ini_scanner_globals *) = found->scanner;
    CG(ini_parser_param) = found->parser_param;
    CG(ini_parser_unbuffered_errors) = found->unbuffered_errors;
    ZVAL_COPY_VALUE(&BG(active_ini_file_section), &found->active_section);
}

static void oxphp_ini_scan_swap(oxphp_ini_scan_found *found) {
    oxphp_ini_scan_found live;
    oxphp_ini_scan_take(&live);
    oxphp_ini_scan_put(found);
    *found = live;
}

/* True when it bailed out. A function of its own: the caller's record of the scan is
 * written to while its stack is switched out, and only there is it safe from the longjmp. */
static zend_never_inline bool oxphp_scan_call(zif_handler orig, INTERNAL_FUNCTION_PARAMETERS) {
    volatile bool bailed = false;
    /* Not in a Fiber the application started: the count would stay up for as long as the
     * Fiber is kept suspended. */
    const bool parks_held = !oxphp_in_application_fiber();
    oxphp_park_blocked += parks_held;
    zend_try {
        orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    } zend_catch {
        bailed = true;
    } zend_end_try();
    oxphp_park_blocked -= parks_held;
    return bailed;
}

void oxphp_language_scan_held(zif_handler orig, INTERNAL_FUNCTION_PARAMETERS) {
    oxphp_compiler_state found;
    oxphp_compiler_enter(&found);
    const bool bailed = oxphp_scan_call(orig, INTERNAL_FUNCTION_PARAM_PASSTHRU);
    if (bailed && CG(ast_arena) != NULL) {
        zend_arena_destroy(CG(ast_arena));
    }
    oxphp_compiler_leave(&found);
    if (bailed) {
        zend_bailout();
    }
}

void oxphp_ini_scan_held(zif_handler orig, INTERNAL_FUNCTION_PARAMETERS) {
    oxphp_ini_scan_found found;
    oxphp_ini_scan_take(&found);
    const bool outermost = oxphp_ini_scan_outermost == NULL;
    if (outermost) {
        oxphp_ini_scan_outermost = &found;
    }
    const bool bailed = oxphp_scan_call(orig, INTERNAL_FUNCTION_PARAM_PASSTHRU);
    if (outermost) {
        oxphp_ini_scan_outermost = NULL;
    }
    oxphp_ini_scan_put(&found);
    if (bailed) {
        zend_bailout();
    }
}

/* ─── VM stack rewind after a bailout ─────────────────── */

/* The engine's cells for the calls in progress on a stack; see "The engine's
 * cells for a call in progress" below. */
typedef struct {
    unsigned serialize_lock;
    struct php_serialize_data *serialize_data;
    unsigned serialize_level;
    struct php_unserialize_data *unserialize_data;
    unsigned unserialize_level;
    zend_fcall_info user_compare_fci;
    zend_fcall_info_cache user_compare_fci_cache;
    const char *user_stream_opening;
    bool in_user_include;
} oxphp_call_cells;

/* What a stack keeps while it is switched out. */
typedef struct {
    oxphp_call_cells calls;
    oxphp_recorded_errors recorded;
    oxphp_compiler_cells compiler;
    oxphp_ini_scan_found *ini_scan;
} oxphp_stack_cells;

/* Where a point the worker can return to found them, with how many class names
 * the request was autoloading there. */
typedef struct {
    oxphp_call_cells cells;
    uint32_t autoloading;
} oxphp_call_cells_mark;

/* The index into zend_fiber_context.reserved where a fiber switched out with a
 * call open keeps its set; -1 when the engine had no index left to give. */
static int oxphp_call_cells_slot = -1;

static inline void oxphp_call_cells_copy_out(oxphp_call_cells *cells) {
    cells->serialize_lock = BG(serialize_lock);
    cells->serialize_data = BG(serialize).data;
    cells->serialize_level = BG(serialize).level;
    cells->unserialize_data = BG(unserialize).data;
    cells->unserialize_level = BG(unserialize).level;
    cells->user_compare_fci = BG(user_compare_fci);
    cells->user_compare_fci_cache = BG(user_compare_fci_cache);
    cells->user_stream_opening = FG(user_stream_current_filename);
    cells->in_user_include = PG(in_user_include);
}

static inline void oxphp_call_cells_copy_in(const oxphp_call_cells *cells) {
    BG(serialize_lock) = cells->serialize_lock;
    BG(serialize).data = cells->serialize_data;
    BG(serialize).level = cells->serialize_level;
    BG(unserialize).data = cells->unserialize_data;
    BG(unserialize).level = cells->unserialize_level;
    BG(user_compare_fci) = cells->user_compare_fci;
    BG(user_compare_fci_cache) = cells->user_compare_fci_cache;
    FG(user_stream_current_filename) = cells->user_stream_opening;
    PG(in_user_include) = cells->in_user_include;
}

/* The engine's table of the class names whose autoloaders are running. PHP 8.6
 * embeds it in the executor globals under a new name; before 8.6 it is NULL
 * until the thread's first autoload allocates it. */
static inline HashTable *oxphp_in_autoload(void) {
#if PHP_VERSION_ID >= 80600
    return &EG(autoload_current_classnames);
#else
    return EG(in_autoload);
#endif
}

static inline uint32_t oxphp_in_autoload_count(void) {
    HashTable *names = oxphp_in_autoload();

    return names != NULL ? zend_hash_num_elements(names) : 0;
}

static inline void oxphp_call_cells_note(oxphp_call_cells_mark *mark) {
    oxphp_call_cells_copy_out(&mark->cells);
    mark->autoloading = oxphp_in_autoload_count();
}

/* Put the running stack's cells back to what the mark found, once a bailout has
 * ended every call made above it: what those calls left counted open would
 * otherwise be taken for a call in progress by the next one on this stack. A
 * call open at the mark is still in progress below it, and keeps its count and
 * its table. The tables of the ended calls are given up, as
 * oxphp_call_cells_reset() gives them up.
 *
 * Without an index every fiber on the thread shares those cells, and the counts
 * past the mark can be a suspended fiber's call: left as PHP leaves them.
 *
 * The class names are the running request's or task's, and are split by
 * insertion order. A name is added by zend_lookup_class_ex() as it calls the
 * autoloaders and deleted by that same call once they return, and the table
 * refuses a name it already holds, so the names standing at the mark come
 * first and every later one was added by a call the bailout ended. A Fiber of
 * the request left suspended inside an autoloader adds and deletes its names
 * out of that order, and so can leave the split off by as many names as it
 * holds: its classes then go unguarded while it waits, or names the bailout
 * left stay until the request ends.
 * SYNC: php-src/Zend/zend_execute_API.c zend_lookup_class_ex() */
static void oxphp_call_cells_return_to(const oxphp_call_cells_mark *mark) {
    if (oxphp_call_cells_slot >= 0) {
        oxphp_call_cells_copy_in(&mark->cells);
        /* What a bailout left as they were displayed past oxphp_show_error(), which
         * Xdebug's develop mode never calls: no mark is taken while a class is linked. From
         * PHP 8.5 on the next fatal error on the thread, of whatever request, reports those
         * still recorded ahead of itself.
         * SYNC: php-src 8.5.14 / 8.6.1 Zend/zend.c zend_error_zstr_at(); Xdebug 3.5.3
         *       src/base/base.c xdebug_error_cb() */
        if (UNEXPECTED(oxphp_errors_are_recorded())) {
            oxphp_recorded_errors_drop();
        }
    }

    HashTable *names = oxphp_in_autoload();
    if (names == NULL) {
        return;
    }
    Bucket *name;
    ZEND_HASH_MAP_REVERSE_FOREACH_BUCKET(names, name) {
        if (zend_hash_num_elements(names) <= mark->autoloading) {
            break;
        }
        zend_hash_del_bucket(names, name);
    } ZEND_HASH_FOREACH_END();
}

/* Turn the thread's output layer back on where PHP has turned it off. A buffer
 * started or ended while OG(running) names a handler makes PHP free every
 * handler and clear PHP_OUTPUT_ACTIVATED, which only a request startup sets
 * again: until then whatever any request on the thread echoes goes to the
 * process's stdout. The bit is the thread's, the rest of OG(flags) is left.
 *
 * The stack is made anew where its memory is gone: zend_stack_destroy() keeps
 * the size it had, and the next push would write through the NULL it leaves.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 main/output.c php_output_lock_error(),
 *       php_output_deactivate(), php_output_write(); Zend/zend_stack.c */
static void oxphp_output_reactivate(void) {
    if (EXPECTED(OG(flags) & PHP_OUTPUT_ACTIVATED)) {
        return;
    }
    if (OG(handlers).elements == NULL) {
        zend_stack_init(&OG(handlers), sizeof(php_output_handler *));
    }
    OG(flags) |= PHP_OUTPUT_ACTIVATED;
}

static bool oxphp_output_handler_stands(const php_output_handler *handler) {
    php_output_handler **handlers = zend_stack_base(&OG(handlers));
    for (int i = 0; i < zend_stack_count(&OG(handlers)); i++) {
        if (handlers[i] == handler) {
            return true;
        }
    }
    return false;
}

/* Take back the note that an output handler is running, which PHP clears only as
 * the handler returns: left up after a bailout out of one, it makes the next
 * buffer started or ended turn output off, as above. Not the note that stood at
 * the mark: that handler goes on — a request parked inside its own, whose output
 * is back on the thread ahead of its slice.
 *
 * The handler the bailout left is disabled, so that what it was given goes to
 * nobody unfiltered and it is not called again; PHP writes past a disabled one.
 * It is looked for on the stack first: a handler can be freed while the note
 * names it, by an error handler that ends its buffer.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 main/output.c php_output_handler_op(),
 *       php_output_stack_pop() */
static void oxphp_output_put_back(const php_output_handler *running_at_mark) {
    oxphp_output_reactivate();
    if (EXPECTED(OG(running) == NULL) || OG(running) == running_at_mark) {
        return;
    }
    if (oxphp_output_handler_stands(OG(running))) {
        OG(running)->flags |= PHP_OUTPUT_HANDLER_DISABLED;
    }
    OG(running) = NULL;
}

#if PHP_VERSION_ID >= 80500
/* The levels the application's error handler was last set for. From 8.5 the
 * engine sets them to none while it shows the errors recorded ahead of a fatal,
 * and puts them back only as that returns: a bailout out of showing one, from an
 * output handler that gets it, would leave the handler deaf for good.
 * SYNC: php-src 8.5.14 / 8.6.1 Zend/zend.c zend_error_zstr_at(),
 *       Zend/zend_builtin_functions.c */
static __thread int oxphp_error_handler_mask = 0;

/* How many handlers the stack of them held where the engine's "none" was taken off
 * while it still shows errors: it goes back on once the stack is down to that many.
 * 0 for none, since the first handler ever set is already one on it. */
static __thread int oxphp_error_handler_deaf_at = 0;

/* Over a bailout out of showing them, or where one may have been. */
static void oxphp_error_handler_mask_put_back(void) {
    oxphp_error_handler_deaf_at = 0;
    if (EG(user_error_handler_error_reporting) == 0) {
        EG(user_error_handler_error_reporting) = oxphp_error_handler_mask;
    }
}

/* The "none" in force, if any, off the thread for now: ahead of a handler that an
 * output handler sets, which would have the engine keep it for a restore past a
 * bailout to bring back, and for what the worker runs while a request parks in an
 * output handler. */
static void oxphp_error_handler_deaf_lift(void) {
    if (UNEXPECTED(EG(user_error_handler_error_reporting) == 0 && oxphp_error_handler_mask != 0)) {
        oxphp_error_handler_deaf_at = zend_stack_count(&EG(user_error_handlers));
        EG(user_error_handler_error_reporting) = oxphp_error_handler_mask;
    }
}

static void oxphp_error_handler_deaf_again(void) {
    if (UNEXPECTED(oxphp_error_handler_deaf_at != 0
            && zend_stack_count(&EG(user_error_handlers)) <= oxphp_error_handler_deaf_at)) {
        EG(user_error_handler_error_reporting) = 0;
        oxphp_error_handler_deaf_at = 0;
    }
}
#endif

/* Where the VM stack stood at a point the loop can return to, and in which
 * context: the VM stack is the context's own, so a frame recorded in any other
 * one is not on it. */
typedef struct {
    zend_vm_stack stack;
    zval *top;
    zval *end;
    zend_execute_data *execute_data;
    zend_fiber_context *context;
    zend_fiber *active_fiber; /* what Fiber::getCurrent() answers there */
    uint32_t switch_blocks;   /* see oxphp_switch_blocks() */
    const php_output_handler *running_output; /* see oxphp_output_put_back() */
    oxphp_call_cells_mark cells;
} oxphp_vm_stack_mark;

/* Defined with the application's error handler. */
static void oxphp_error_handler_put_back(const oxphp_vm_stack_mark *mark);
static void oxphp_error_handler_put_back_swallowed(void);
static void oxphp_error_handler_calls_of_nobody_note(void);

/* The scheduler's own frame as the thread's first scheduler was made. Not a
 * blank one: the serve loop can be entered from inside a call that is still to
 * return — of a declare(ticks) function, for which PHP blocks fiber switching. */
static __thread oxphp_vm_stack_mark oxphp_scheduler_mark;

/* How many times fiber switching is blocked on this thread. The engine keeps the
 * count private and answers only whether it is above zero, so it is read by
 * lifting the blocks and putting them back; it is rarely more than one.
 * SYNC: php-src 8.4.28 / 8.5.13 Zend/zend_fibers.c zend_fiber_switch_blocked() */
static uint32_t oxphp_switch_blocks(void) {
    uint32_t n = 0;
    while (zend_fiber_switch_blocked()) {
        zend_fiber_switch_unblock();
        n++;
    }
    for (uint32_t i = 0; i < n; i++) {
        zend_fiber_switch_block();
    }
    return n;
}

/* The signals the thread blocks while no pcntl handler runs: what it blocked as
 * its scheduler was made. */
static __thread sigset_t oxphp_thread_signals;

/* pcntl's globals, private to it. An entry is a signal received, or one to
 * receive the next in; what follows the link is not read here.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/pcntl/php_pcntl.h */
typedef struct oxphp_pcntl_entry {
    struct oxphp_pcntl_entry *next;
} oxphp_pcntl_entry;

typedef struct {
    HashTable php_signal_table;
#if PHP_VERSION_ID < 80500
    int processing_signal_queue;
    oxphp_pcntl_entry *head, *tail, *spares;
    int last_error;
    volatile char pending_signals;
    bool async_signals;
    unsigned num_signals;
#else
    bool processing_signal_queue;
    volatile bool pending_signals;
    bool async_signals;
    uint16_t num_signals;
    int last_error;
    oxphp_pcntl_entry *head, *tail, *spares;
#endif
} oxphp_pcntl_globals;

/* NULL without the extension, or with one laid out otherwise. */
static oxphp_pcntl_globals *oxphp_pcntl_globals_here(void) {
    zend_module_entry *pcntl = zend_hash_str_find_ptr(&module_registry, ZEND_STRL("pcntl"));
    if (pcntl == NULL || pcntl->globals_size != sizeof(oxphp_pcntl_globals)) {
        return NULL;
    }
    return TSRMG_BULK(*pcntl->globals_id_ptr, oxphp_pcntl_globals *);
}

/* Every entry pcntl has allocated on this thread. It allocates them in
 * pcntl_signal() alone, when it has no spare one, and a dispatch keeps the queue
 * it runs in a C local: past a bailout out of a handler nothing else names the
 * entries of that queue. Allocated outside the request's memory, which can be
 * what has run out. */
static __thread struct {
    oxphp_pcntl_entry **items;
    uint32_t count;
} oxphp_pcntl_entries;

bool oxphp_fiber_pcntl_is_out_of_entries(void) {
    const oxphp_pcntl_globals *globals = oxphp_pcntl_globals_here();
    return globals != NULL && globals->spares == NULL;
}

static bool oxphp_pcntl_list_has(const oxphp_pcntl_entry *list, const oxphp_pcntl_entry *entry) {
    while (list != NULL && list != entry) {
        list = list->next;
    }
    return list != NULL;
}

static bool oxphp_pcntl_entry_noted(const oxphp_pcntl_entry *entry) {
    for (uint32_t i = 0; i < oxphp_pcntl_entries.count; i++) {
        if (oxphp_pcntl_entries.items[i] == entry) {
            return true;
        }
    }
    return false;
}

void oxphp_fiber_pcntl_note_entries(void) {
    oxphp_pcntl_globals *globals = oxphp_pcntl_globals_here();
    if (globals == NULL) {
        return;
    }
    /* A signal moves an entry from one list to the other. */
    sigset_t all, standing;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &standing);
    oxphp_pcntl_entry *lists[] = {globals->spares, globals->head};
    uint32_t found = 0;
    for (int i = 0; i < 2; i++) {
        for (oxphp_pcntl_entry *entry = lists[i]; entry != NULL; entry = entry->next) {
            found++;
        }
    }
    oxphp_pcntl_entry **items = realloc(oxphp_pcntl_entries.items,
                                        (oxphp_pcntl_entries.count + found) * sizeof(*items));
    if (items != NULL) {
        oxphp_pcntl_entries.items = items;
        for (int i = 0; i < 2; i++) {
            for (oxphp_pcntl_entry *entry = lists[i]; entry != NULL; entry = entry->next) {
                if (!oxphp_pcntl_entry_noted(entry)) {
                    items[oxphp_pcntl_entries.count++] = entry;
                }
            }
        }
    }
    pthread_sigmask(SIG_SETMASK, &standing, NULL);
}

void oxphp_fiber_pcntl_forget_entries(void) {
    free(oxphp_pcntl_entries.items);
    oxphp_pcntl_entries.items = NULL;
    oxphp_pcntl_entries.count = 0;
}

/* Put the queue of an abandoned dispatch back, as pcntl does after a handler that
 * threw: the signal whose handler ran is done with, and those behind it wait for
 * the next dispatch, ahead of any that came since. They are the entries on
 * neither list, still linked in the order they came in. Signals are blocked. */
static void oxphp_pcntl_queue_put_back(oxphp_pcntl_globals *globals) {
    oxphp_pcntl_entry *handled = NULL;
    for (uint32_t i = 0; i < oxphp_pcntl_entries.count; i++) {
        oxphp_pcntl_entry *entry = oxphp_pcntl_entries.items[i];
        /* The first of them is the one the rest of the queue hangs from. */
        if (!oxphp_pcntl_list_has(globals->spares, entry)
                && !oxphp_pcntl_list_has(globals->head, entry)
                && (handled == NULL || oxphp_pcntl_list_has(entry, handled))) {
            handled = entry;
        }
    }
    if (handled != NULL) {
        oxphp_pcntl_entry *rest = handled->next;
        handled->next = globals->spares;
        globals->spares = handled;
        if (rest != NULL) {
            oxphp_pcntl_entry *last = rest;
            while (last->next != NULL) {
                last = last->next;
            }
            last->next = globals->head;
            if (globals->head == NULL) {
                globals->tail = last;
            }
            globals->head = rest;
        }
    }
    globals->pending_signals = globals->head != NULL;
    if (globals->pending_signals && globals->async_signals) {
        zend_atomic_bool_store_ex(&EG(vm_interrupt), true);
    }
}

/* Undo what pcntl puts on the thread around the handlers of pcntl_signal() and
 * takes off only as they return: every signal blocked, the one the engine's time
 * limit arrives as among them, the note that keeps the dispatch from being
 * entered again, and the queue it took off the thread. Nothing to undo where the
 * note is down: the abandoned call was a declare(ticks) function of the
 * application's.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/pcntl/pcntl.c
 *       pcntl_signal_dispatch() */
static void oxphp_pcntl_dispatch_abandoned(void) {
    oxphp_pcntl_globals *globals = oxphp_pcntl_globals_here();
    if (globals == NULL || !globals->processing_signal_queue) {
        return;
    }
    oxphp_pcntl_queue_put_back(globals);
    globals->processing_signal_queue = 0;
    pthread_sigmask(SIG_SETMASK, &oxphp_thread_signals, NULL);
}

/* A declare(ticks) function. Private to ext/standard, whose list of them tells
 * whether they are laid out as here.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/standard/basic_functions.c */
typedef struct {
#if PHP_VERSION_ID < 80500
    zend_fcall_info fci;
    zend_fcall_info_cache fci_cache;
#else
    zend_fcall_info_cache fci_cache;
    zval *params;
    uint32_t param_count;
#endif
    bool calling;
} oxphp_tick_function;

static zend_llist *oxphp_tick_functions_here(void) {
    zend_llist *functions = BG(user_tick_functions);
    return functions != NULL && functions->size == sizeof(oxphp_tick_function) ? functions : NULL;
}

/* The declare(ticks) functions the thread's first scheduler was made inside a call
 * of, which goes on for as long as the loop does. PHP refuses to unregister one
 * that is running, so the entries stay where they are. */
static __thread struct {
    const oxphp_tick_function **items;
    uint32_t count;
} oxphp_tick_functions_outside;

static void oxphp_tick_functions_outside_forget(void) {
    free(oxphp_tick_functions_outside.items);
    oxphp_tick_functions_outside.items = NULL;
    oxphp_tick_functions_outside.count = 0;
}

static void oxphp_tick_functions_outside_note(void) {
    oxphp_tick_functions_outside_forget();
    zend_llist *functions = oxphp_tick_functions_here();
    if (functions == NULL) {
        return;
    }
    oxphp_tick_functions_outside.items =
        pemalloc(zend_llist_count(functions) * sizeof(*oxphp_tick_functions_outside.items), 1);
    for (zend_llist_element *el = functions->head; el != NULL; el = el->next) {
        const oxphp_tick_function *function = (const oxphp_tick_function *) el->data;
        if (function->calling) {
            oxphp_tick_functions_outside.items[oxphp_tick_functions_outside.count++] = function;
        }
    }
}

static bool oxphp_tick_function_is_outside(const oxphp_tick_function *function) {
    for (uint32_t i = 0; i < oxphp_tick_functions_outside.count; i++) {
        if (oxphp_tick_functions_outside.items[i] == function) {
            return true;
        }
    }
    return false;
}

/* Take the mark of a running call off the declare(ticks) functions. PHP takes it
 * off only as the call returns; left up, the function is never called again, nor
 * can it be unregistered. Off all of them but those the loop itself is inside: no
 * request parks inside one, and no other recovery is made from inside one that
 * goes on.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/standard/basic_functions.c
 *       user_tick_function_call(), user_tick_function_compare() */
static void oxphp_tick_functions_abandoned(void) {
    zend_llist *functions = oxphp_tick_functions_here();
    if (functions == NULL) {
        return;
    }
    for (zend_llist_element *el = functions->head; el != NULL; el = el->next) {
        oxphp_tick_function *function = (oxphp_tick_function *) el->data;
        if (!oxphp_tick_function_is_outside(function)) {
            function->calling = false;
        }
    }
}

/* The declare(ticks) functions on the list as the thread's serve loop began:
 * the worker script's, which every request is called on the ticks of. Any other
 * entry was registered by a request, or by PHP the worker ran between two, and
 * is let go of with it, as the engine destroys the list as a request ends
 * (RSHUTDOWN(basic)). Kept by the entries' addresses, which hold while they are
 * on the list; one that a request unregisters is struck off as it goes, before
 * its address can be handed to another entry.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/standard/basic_functions.c
 *       PHP_RSHUTDOWN_FUNCTION(basic), PHP_FUNCTION(register_tick_function) */
static __thread struct {
    const oxphp_tick_function **items;
    uint32_t count;
} oxphp_tick_functions_boot;

static void oxphp_tick_functions_boot_forget(void) {
    pefree(oxphp_tick_functions_boot.items, 1);
    oxphp_tick_functions_boot.items = NULL;
    oxphp_tick_functions_boot.count = 0;
}

static void oxphp_tick_functions_boot_note(void) {
    oxphp_tick_functions_boot_forget();
    zend_llist *functions = oxphp_tick_functions_here();
    if (functions == NULL || zend_llist_count(functions) == 0) {
        return;
    }
    oxphp_tick_functions_boot.items =
        pemalloc(zend_llist_count(functions) * sizeof(*oxphp_tick_functions_boot.items), 1);
    for (zend_llist_element *el = functions->head; el != NULL; el = el->next) {
        oxphp_tick_functions_boot.items[oxphp_tick_functions_boot.count++] =
            (const oxphp_tick_function *) el->data;
    }
}

static bool oxphp_tick_function_is_boot(const oxphp_tick_function *function) {
    for (uint32_t i = 0; i < oxphp_tick_functions_boot.count; i++) {
        if (oxphp_tick_functions_boot.items[i] == function) {
            return true;
        }
    }
    return false;
}

/* Unlink every entry that is not the worker script's onto the end of `chain`.
 * Lets go of nothing, so runs no PHP. A walk of the list the engine has under
 * way here stands on an entry that stays allocated, and reads its link to the
 * next only once the function it calls returns. As a request parks or ends,
 * that can only be the walk the serve loop was entered from, out of one of the
 * script's tick functions — fiber switching is blocked inside any other — which
 * stands on the script's entry, which stays. Inside unregister_tick_function(),
 * called from a tick function, the entries are linked again in the order they
 * had before that call returns. */
static void oxphp_tick_functions_take(oxphp_tick_chain *chain) {
    zend_llist *functions = oxphp_tick_functions_here();
    if (functions == NULL) {
        return;
    }
    zend_llist_element *el = functions->head;
    while (el != NULL) {
        zend_llist_element *next = el->next;
        if (!oxphp_tick_function_is_boot((const oxphp_tick_function *) el->data)) {
            if (el->prev != NULL) {
                el->prev->next = el->next;
            } else {
                functions->head = el->next;
            }
            if (el->next != NULL) {
                el->next->prev = el->prev;
            } else {
                functions->tail = el->prev;
            }
            functions->count--;
            el->prev = chain->tail;
            el->next = NULL;
            if (chain->tail != NULL) {
                chain->tail->next = el;
            } else {
                chain->head = el;
            }
            chain->tail = el;
            chain->count++;
        }
        el = next;
    }
}

/* Link `chain` back in at the end of the list it was taken off, which stands
 * for the thread's life once anything has been registered. */
static void oxphp_tick_functions_put(oxphp_tick_chain *chain) {
    zend_llist *functions = oxphp_tick_functions_here();
    if (chain->head == NULL || functions == NULL) {
        return;
    }
    chain->head->prev = functions->tail;
    if (functions->tail != NULL) {
        functions->tail->next = chain->head;
    } else {
        functions->head = chain->head;
    }
    functions->tail = chain->tail;
    functions->count += chain->count;
    memset(chain, 0, sizeof(*chain));
}

/* Link `chain` in ahead of the entries left on the list. */
static void oxphp_tick_functions_put_ahead(oxphp_tick_chain *chain) {
    zend_llist *functions = oxphp_tick_functions_here();
    if (chain->head == NULL || functions == NULL) {
        return;
    }
    chain->tail->next = functions->head;
    if (functions->head != NULL) {
        functions->head->prev = chain->tail;
    } else {
        functions->tail = chain->tail;
    }
    functions->head = chain->head;
    functions->count += chain->count;
    memset(chain, 0, sizeof(*chain));
}

/* unregister_tick_function() takes off the first entry equal to its callable,
 * and the worker script's come first on the list: a request that registered the
 * script's own callable and unregisters it would take the script's entry off for
 * the worker's life, and keep its own, to be let go of with it. So the call is
 * made with every other entry linked in ahead of the script's, and the script's
 * are linked in ahead again after it, whatever the destructors of what it let go
 * of registered or unregistered meanwhile.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/standard/basic_functions.c
 *       PHP_FUNCTION(unregister_tick_function); Zend/zend_llist.c
 *       zend_llist_del_element() */
void oxphp_fiber_note_tick_function_unregistering(void) {
    oxphp_tick_chain others = {0};
    oxphp_tick_functions_take(&others);
    oxphp_tick_functions_put_ahead(&others);
}

void oxphp_fiber_note_tick_function_unregistered(void) {
    zend_llist *functions = oxphp_tick_functions_here();
    uint32_t kept = 0;
    for (uint32_t i = 0; i < oxphp_tick_functions_boot.count; i++) {
        bool listed = false;
        for (zend_llist_element *el = functions != NULL ? functions->head : NULL;
             el != NULL && !listed; el = el->next) {
            listed = (const oxphp_tick_function *) el->data == oxphp_tick_functions_boot.items[i];
        }
        if (listed) {
            oxphp_tick_functions_boot.items[kept++] = oxphp_tick_functions_boot.items[i];
        }
    }
    oxphp_tick_functions_boot.count = kept;
    oxphp_tick_chain others = {0};
    oxphp_tick_functions_take(&others);
    oxphp_tick_functions_put(&others);
}

/* Let go of the entries on `chain` through the list's destructor, which
 * releases the callable and its arguments and so can run a destructor: one
 * that registers another puts it on the list, not on the chain. Each entry
 * comes off the chain first, so after a bailout in one the rest are still on
 * it for the next call. */
static void oxphp_tick_functions_drop(oxphp_tick_chain *chain) {
    zend_llist *functions = oxphp_tick_functions_here();
    if (functions == NULL) {
        return;
    }
    while (chain->head != NULL) {
        zend_llist_element *el = chain->head;
        chain->head = el->next;
        if (chain->head != NULL) {
            chain->head->prev = NULL;
        } else {
            chain->tail = NULL;
        }
        chain->count--;
        if (functions->dtor != NULL) {
            functions->dtor(el->data);
        }
        pefree(el, functions->persistent);
    }
}

/* What PHP the worker ran with no request current, or a request's end left
 * behind, registered: nobody's. Kept here between the take and the drop so a
 * release run again after a bailout goes on with the rest. */
static __thread oxphp_tick_chain oxphp_tick_functions_unowned;

static void oxphp_tick_functions_release_unowned(void) {
    oxphp_tick_functions_take(&oxphp_tick_functions_unowned);
    oxphp_tick_functions_drop(&oxphp_tick_functions_unowned);
}

static bool oxphp_tick_functions_unowned_stand(void) {
    zend_llist *functions = oxphp_tick_functions_here();
    if (oxphp_tick_functions_unowned.head != NULL || functions == NULL) {
        return oxphp_tick_functions_unowned.head != NULL;
    }
    for (zend_llist_element *el = functions->head; el != NULL; el = el->next) {
        if (!oxphp_tick_function_is_boot((const oxphp_tick_function *) el->data)) {
            return true;
        }
    }
    return false;
}

/* The shutdown functions come off the thread because what stands in the
 * registry while the loop serves is a request's or nobody's: left there, the
 * script's would be let go of before its first request, and not run as the
 * script ends. */
void oxphp_scheduler_own_registrations(oxphp_fiber_scheduler *sched) {
    sched->boot_shutdown_functions = BG(user_shutdown_function_names);
    BG(user_shutdown_function_names) = NULL;
    oxphp_tick_functions_boot_note();
}

/* What still stands in the registry goes after the script's, as registered
 * later: moved over by the pointer the registry keeps each entry behind, one
 * registered under a name replacing the script's of that name as a later
 * registration does, and the emptied registry freed without its destructor.
 * Every tick function stays the script's from here, as the engine's own
 * request shutdown goes on to treat them all.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/standard/basic_functions.c
 *       register_user_shutdown_function(), append_user_shutdown_function(),
 *       user_shutdown_function_dtor() */
void oxphp_scheduler_release_registrations(oxphp_fiber_scheduler *sched) {
    HashTable *boot = sched->boot_shutdown_functions;
    sched->boot_shutdown_functions = NULL;
    oxphp_tick_functions_boot_forget();
    /* Whatever release rounds that all bailed out left nobody's goes back on the
     * list the script's end destroys, so the chain points into no heap after it. */
    oxphp_tick_functions_put(&oxphp_tick_functions_unowned);
    if (boot == NULL) {
        return;
    }
    HashTable *standing = BG(user_shutdown_function_names);
    BG(user_shutdown_function_names) = boot;
    if (standing != NULL) {
        zend_string *name;
        zval *entry;
        ZEND_HASH_FOREACH_STR_KEY_VAL(standing, name, entry) {
            if (name != NULL) {
                zend_hash_update(boot, name, entry);
            } else {
                zend_hash_next_index_insert_new(boot, entry);
            }
        } ZEND_HASH_FOREACH_END();
        standing->pDestructor = NULL;
        zend_hash_destroy(standing);
        FREE_HASHTABLE(standing);
    }
}

/* Lift the blocks on fiber switching a bailout left above `depth`. The engine
 * blocks it around a declare(ticks) handler and pcntl's signal dispatch with no
 * catch of its own, and lifts the block only as that call returns; after a
 * bailout out of it only the next executor startup would, which a worker never
 * reaches. Left up, every Fiber the thread starts after it throws, and nothing
 * on it parks.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_TICKS;
 *       ext/pcntl/pcntl.c pcntl_signal_dispatch(); Zend/zend_fibers.c
 *       zend_fiber_init() */
static void oxphp_switch_blocks_return_to(uint32_t depth) {
    uint32_t blocks = oxphp_switch_blocks();
    if (EXPECTED(blocks <= depth)) {
        return;
    }
    oxphp_pcntl_dispatch_abandoned();
    oxphp_tick_functions_abandoned();
    for (; blocks > depth; blocks--) {
        zend_fiber_switch_unblock();
    }
}

/* Give up what was pushed on the VM stack since it stood at these three, and the
 * pages opened for it: the engine links them newest first. */
static void oxphp_vm_stack_return_to(zend_vm_stack stack, zval *top, zval *end) {
    while (EG(vm_stack) != stack) {
        zend_vm_stack prev = EG(vm_stack)->prev;
        efree(EG(vm_stack));
        EG(vm_stack) = prev;
    }
    EG(vm_stack_top) = top;
    EG(vm_stack_end) = end;
}

static inline void oxphp_vm_stack_save(oxphp_vm_stack_mark *mark) {
    mark->stack = EG(vm_stack);
    mark->top = EG(vm_stack_top);
    mark->end = EG(vm_stack_end);
    mark->execute_data = EG(current_execute_data);
    mark->context = EG(current_fiber_context);
    mark->active_fiber = EG(active_fiber);
    mark->switch_blocks = oxphp_switch_blocks();
    mark->running_output = OG(running);
    oxphp_call_cells_note(&mark->cells);
}

/* What a step of a recovery can leave changed under the next one, back to what
 * the mark found: the current fiber (see the top of oxphp_recover()), the cells
 * of the calls in progress on this stack, the output layer, the application's
 * error handler, and fiber switching. The recovery runs on the stack the mark was
 * taken on, which is the one whose cells these are. */
static void oxphp_recovery_put_back(const oxphp_vm_stack_mark *mark) {
    ZEND_ASSERT(EG(current_fiber_context) == mark->context);
    EG(active_fiber) = mark->active_fiber;
    oxphp_call_cells_return_to(&mark->cells);
    oxphp_output_put_back(mark->running_output);
    oxphp_error_handler_put_back(mark);
#if PHP_VERSION_ID >= 80500
    oxphp_error_handler_mask_put_back();
#endif
    oxphp_switch_blocks_return_to(mark->switch_blocks);
}

/* Raised by a recovery, and read (and lowered) by the worker's serve loop at the next
 * moment no request is in flight. Per thread: the recovery and the loop that reads
 * this run on the same worker thread. An async task thread has no such loop, so there
 * it is raised for nobody to read, which costs nothing. */
static __thread oxphp_recovery_kind oxphp_recovery_pending = OXPHP_RECOVERY_NONE;

oxphp_recovery_kind oxphp_fiber_take_recovery(void) {
    oxphp_recovery_kind pending = oxphp_recovery_pending;
    oxphp_recovery_pending = OXPHP_RECOVERY_NONE;
    return pending;
}

/* Fibers this thread has created rather than taken from the free list. A
 * finished fiber goes back on the free list whole, its VM stack and Fiber object
 * included, and a dead one taken off it gets new ones in place of the old, so
 * this only goes up while a worker serves. Per thread because the heap it is read
 * against is: the serve loop compares it with the memory usage of its own thread.
 * The task scheduler's creation site counts too, but task fibers only exist on
 * async worker threads, and no serve loop runs on those to read the figure. */
static __thread uint64_t oxphp_fibers_created = 0;

uint64_t oxphp_fiber_pool_heap_bytes(void) {
    return oxphp_fibers_created
         * (ZEND_FIBER_VM_STACK_SIZE + sizeof(oxphp_request_fiber) + sizeof(zend_fiber));
}

/* ── The frames a bailout abandoned ────────────────────────────────────────────
 *
 * Nothing but the worker gives back what they held: a fiber outlives the request
 * that fataled on it, and the memory a request runs on is reclaimed only when the
 * worker exits. Done before the rewind, which frees the pages they stand on.
 *
 * Giving a value back can run its destructor, and one that throws, fatals or calls
 * exit() bails out of the release. The release then goes on where it stopped
 * (oxphp_frame_walk), so everything below takes a value out of the frame before it
 * lets go of it. What was inside that one value, an array say, and not reached yet
 * is lost with the bailout. */

/* Whether `opcode`, of the frame below, which runs `caller`, ran `ex` by calling
 * zend_execute_ex(), as the engine does once an extension has replaced that function.
 * It then flags the frame ZEND_CALL_TOP, like code run from C, whose result goes to a C
 * local rather than to the slot of that opcode.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_INCLUDE_OR_EVAL,
 *       ZEND_DO_FCALL, ZEND_CALL_TRAMPOLINE; Zend/zend_compile.c zend_get_call_op() */
static bool oxphp_frame_run_by(const zend_execute_data *ex, const zend_op_array *caller, uint8_t opcode) {
    if (zend_execute_ex == execute_ex || caller == NULL || !(ZEND_CALL_INFO(ex) & ZEND_CALL_TOP)) {
        return false;
    }
    const zend_execute_data *prev = ex->prev_execute_data;
    const zend_op *opline = prev->opline;
    if (opline < caller->opcodes || opline >= caller->opcodes + caller->last || opline->opcode != opcode) {
        return false;
    }
    return ex->return_value ==
           (opline->result_type == IS_UNUSED ? NULL : ZEND_CALL_VAR(prev, opline->result.var));
}

static const zend_op_array *oxphp_frame_code(const zend_execute_data *ex);

/* Whether the frame is of a script run from C. After a bailout its code may be gone:
 * zend_eval_stringl() frees what it ran on the way out. An include that such a script
 * ran through a replaced zend_execute_ex() cannot be told from one, and is taken for it.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute_API.c zend_eval_stringl() */
static bool oxphp_frame_is_script(const zend_execute_data *ex) {
    const uint32_t script = ZEND_CALL_CODE | ZEND_CALL_TOP;
    return ex != NULL && ex->func != NULL && (ZEND_CALL_INFO(ex) & script) == script &&
           !oxphp_frame_run_by(ex, oxphp_frame_code(ex->prev_execute_data), ZEND_INCLUDE_OR_EVAL);
}

/* The frame the engine makes up for an attribute, to have its constructor called as if from
 * the place it is written at: of a function with no code and no name that passes for a
 * trampoline, with nothing of its own.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_attributes.c zend_get_attribute_object() */
static bool oxphp_frame_is_attribute(const zend_execute_data *ex) {
    return ex != NULL && ex->func != NULL && ZEND_USER_CODE(ex->func->type) &&
           (ex->func->common.fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE) && ex->func->common.function_name == NULL;
}

/* The PHP code a frame runs, or NULL for one that has none or whose code may be gone. */
static const zend_op_array *oxphp_frame_code(const zend_execute_data *ex) {
    return ex != NULL && ex->func != NULL && !oxphp_frame_is_script(ex) && ZEND_USER_CODE(ex->func->type)
               ? &ex->func->op_array
               : NULL;
}

/* Not told for what a script ran through a replaced zend_execute_ex(). */
static bool oxphp_frame_called_from_c(const zend_execute_data *ex) {
    const zend_execute_data *prev = ex->prev_execute_data;
    return (ZEND_CALL_INFO(ex) & ZEND_CALL_TOP) &&
           (zend_execute_ex == execute_ex ||
            !(oxphp_frame_is_script(prev) || oxphp_frame_run_by(ex, oxphp_frame_code(prev), ZEND_DO_FCALL)));
}

/* Where the symbol table of nested code goes once that code has left it: to the
 * frame that shares it. One with no variables of its own is never handed the table
 * (the engine skips the attach), so it is marked to pass it on at its own exit.
 * Only to a frame the table is actually shared with: a chain a bailout abandoned
 * is not one this code built. */
static void oxphp_reattach_symbol_table(zend_execute_data *owner, const zend_array *symbol_table) {
    const zend_op_array *code = oxphp_frame_code(owner);
    if (code == NULL || !(ZEND_CALL_INFO(owner) & ZEND_CALL_HAS_SYMBOL_TABLE) ||
        owner->symbol_table != symbol_table) {
        return;
    }
    if (code->last_var > 0) {
        zend_attach_symbol_table(owner);
    } else {
        ZEND_ADD_CALL_FLAG(owner, ZEND_CALL_NEEDS_REATTACH);
    }
}

/* Hand an include's symbol table to the frame that included it, the way
 * zend_leave_helper does: an include runs on that frame's table, and entering it
 * points the table's entries at its own CV slots while the including frame keeps
 * copies of the values it has stopped owning. Detaching alone gives the values to
 * the table; the release then gives up both the table's copy and the including
 * frame's, one too many for every name they share.
 *
 * `already_detached`: the engine had detached the frame before a bailout stopped it
 * from leaving. Its CV slots are all IS_UNDEF, and detaching it again would delete
 * live entries from the shared table; only the second half is owed.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h zend_leave_helper */
static void oxphp_hand_symbol_table_down(zend_execute_data *ex, bool already_detached) {
    const bool has_vars = ex->func->op_array.last_var > 0;
    if (has_vars && !already_detached) {
        zend_detach_symbol_table(ex);
    }
    if (has_vars || (ZEND_CALL_INFO(ex) & ZEND_CALL_NEEDS_REATTACH)) {
        oxphp_reattach_symbol_table(ex->prev_execute_data, ex->symbol_table);
    }
}

/* zend_detach_symbol_table() for a script run from C, which cannot be read through its
 * code, see oxphp_frame_is_script(): told from the table, by what leads to the frame's
 * slots. Those stand on one page of the VM stack, and nothing else in use is above them.
 * Other entries can lead to a script that another request is paused in.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute_API.c
 *       zend_detach_symbol_table() */
typedef struct {
    const zval *start;
    const zval *end;
} oxphp_script_slots;

static int oxphp_detach_script_var(zval *value, void *arg) {
    const oxphp_script_slots *slots = arg;
    if (Z_TYPE_P(value) != IS_INDIRECT || Z_INDIRECT_P(value) < slots->start || Z_INDIRECT_P(value) >= slots->end) {
        return ZEND_HASH_APPLY_KEEP;
    }
    ZVAL_COPY_VALUE(value, Z_INDIRECT_P(value));
    return Z_TYPE_P(value) == IS_UNDEF ? ZEND_HASH_APPLY_REMOVE : ZEND_HASH_APPLY_KEEP;
}

static void oxphp_detach_script(zend_vm_stack stack, zend_execute_data *ex) {
    for (zend_vm_stack page = stack; page != NULL; page = page->prev) {
        if ((zval *) ex >= ZEND_VM_STACK_ELEMENTS(page) && (zval *) ex < page->end) {
            oxphp_script_slots slots = {(zval *) ex, page->end};
            zend_hash_apply_with_argument(ex->symbol_table, oxphp_detach_script_var, &slots);
            return;
        }
    }
}

/* zend_destroy_static_vars(), with the table off its slot before anything in it is
 * destroyed. Under OPcache the slot is one per thread and file, and a worker keeps
 * it: a destructor that bails out halfway would leave it naming a table in pieces,
 * which the next include of the file reads and destroys again. */
static void oxphp_destroy_static_vars(zend_op_array *op_array) {
    if (ZEND_MAP_PTR(op_array->static_variables_ptr)) {
        HashTable *table = ZEND_MAP_PTR_GET(op_array->static_variables_ptr);
        if (table != NULL) {
            ZEND_MAP_PTR_SET(op_array->static_variables_ptr, NULL);
            zend_array_destroy(table);
        }
    }
}

/* Around the zend_execute_ex() an extension put in the engine's place. The engine
 * destroys the static variables of an include run that way itself, after the call
 * has returned and its frame is gone: a fatal in a destructor there leaves the slot
 * as oxphp_destroy_static_vars() says, and no frame for the recovery to find it by.
 * Destroyed here, they are off the slot before the engine looks.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_INCLUDE_OR_EVAL */
static void (*oxphp_next_execute_ex)(zend_execute_data *) = NULL;

/* Disabled at startup, the JIT cannot be turned on later. Written before any PHP
 * thread exists.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/opcache/jit/zend_jit.c zend_jit_config() */
static bool oxphp_jit_can_run = true;

static void oxphp_execute_ex(zend_execute_data *ex) {
    /* No code is gone yet, a script's included. */
    const zend_execute_data *prev = ex->prev_execute_data;
    const zend_op_array *caller =
        prev != NULL && prev->func != NULL && ZEND_USER_CODE(prev->func->type) ? &prev->func->op_array : NULL;
    zend_op_array *op_array =
        (ZEND_CALL_INFO(ex) & ZEND_CALL_CODE) && oxphp_frame_run_by(ex, caller, ZEND_INCLUDE_OR_EVAL)
            ? &ex->func->op_array
            : NULL;
    oxphp_next_execute_ex(ex);
    if (op_array != NULL) {
        oxphp_destroy_static_vars(op_array);
    }
}

/* PHP calls zend_post_startup_cb once per process, after every extension has started
 * and before any PHP thread exists. Only around a replacement: with the engine's own
 * function replaced, PHP calls leave the VM and the JIT turns itself off. */
static zend_result oxphp_fiber_post_startup(void) {
    if (oxphp_fiber_next_post_startup_cb != NULL && oxphp_fiber_next_post_startup_cb() != SUCCESS) {
        return FAILURE;
    }
    if (zend_execute_ex != execute_ex) {
        oxphp_next_execute_ex = zend_execute_ex;
        zend_execute_ex = oxphp_execute_ex;
    }
    const char *jit = zend_ini_string("opcache.jit", sizeof("opcache.jit") - 1, 0);
    oxphp_jit_can_run = jit != NULL && strcasecmp(jit, "disable") != 0;
    return SUCCESS;
}

typedef enum {
    OXPHP_FRAME_UNREAD = 0,
    OXPHP_FRAME_NOTHING,  /* owns nothing, or another frame answers for it */
    OXPHP_FRAME_CALL,     /* a call not entered yet */
    OXPHP_FRAME_INTERNAL, /* also a __call() trampoline: arguments and no variables */
    OXPHP_FRAME_SCRIPT,   /* code run from C */
    OXPHP_FRAME_INCLUDE,
    OXPHP_FRAME_FUNCTION,
} oxphp_frame_kind;

/* Where the release is. Read after a bailout, so always through a volatile. */
typedef struct {
    zend_execute_data *ex;
    oxphp_frame_kind kind;
    bool opened;     /* what the frame held in flight has been counted */
    bool left;       /* the engine was giving that up itself, for an exception */
    bool moved;      /* an include's symbol table handed on, a generator's calls put back */
    uint32_t range;  /* the next of the function's live ranges to release */
    uint32_t tries;  /* how many of its try elements are still to be looked at */
    /* The frame released before this one, and whether C called it as the user's error
     * handler: the opcode this frame stands on had then raised an error. Or to destroy
     * something, an object or a generator: the engine can then have been unwinding this
     * frame for an exception, or an error handler that returned was letting go of its
     * variables. */
    const zend_execute_data *above;
    bool warned;
    bool destroyed;
    bool unloaded;       /* the frame is of a file that did not load */
    bool above_unloaded; /* and so was that one */
    bool heaps_emptied; /* oxphp_empty_locked_heaps() has run for this walk */
    /* The object that frame was called for, where that was an operand here, and whether C
     * code had a reference to the second operand, an offset, meanwhile. */
    const zend_object *served;
    bool offset_held;
    zend_vm_stack stack; /* the one the frames are on */
} oxphp_frame_walk;

static void oxphp_release_values(zval *value, uint32_t count) {
    for (; count > 0; count--, value++) {
        zval held;
        ZVAL_COPY_VALUE(&held, value);
        ZVAL_UNDEF(value);
        zval_ptr_dtor(&held);
    }
}

static void oxphp_release_args(zend_execute_data *call) {
    oxphp_release_values(ZEND_CALL_ARG(call, 1), ZEND_CALL_NUM_ARGS(call));
}

static void oxphp_release_named_args(zend_execute_data *call) {
    if (ZEND_CALL_INFO(call) & ZEND_CALL_HAS_EXTRA_NAMED_PARAMS) {
        ZEND_DEL_CALL_FLAG(call, ZEND_CALL_HAS_EXTRA_NAMED_PARAMS);
        zend_free_extra_named_params(call->extra_named_params);
    }
}

/* A trampoline owns the name the method was called by until the call is made.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_CALL_TRAMPOLINE;
 *       Zend/zend_closures.c Closure::__invoke() */
static void oxphp_free_trampoline(zend_function *func) {
    zend_string_release_ex(func->common.function_name, 0);
    zend_free_trampoline(func);
}

static int oxphp_symbol_out(zval *value) {
    (void) value;
    return ZEND_HASH_APPLY_REMOVE;
}

/* Emptied entry by entry first: zend_symtable_clean() frees the values in place,
 * and a script the worker's closure includes has all its variables in here. Never
 * the globals, which outlive every request the worker serves. */
static void oxphp_release_symbol_table(zend_execute_data *ex) {
    if ((ZEND_CALL_INFO(ex) & ZEND_CALL_HAS_SYMBOL_TABLE) && ex->symbol_table != &EG(symbol_table)) {
        zend_hash_apply(ex->symbol_table, oxphp_symbol_out);
        ZEND_DEL_CALL_FLAG(ex, ZEND_CALL_HAS_SYMBOL_TABLE);
        zend_clean_and_cache_symbol_table(ex->symbol_table);
    }
}

/* ── The calls a frame had begun and not made ── */

/* SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute.c cleanup_unfinished_calls() */
static bool oxphp_op_begins_call(const zend_op *opline) {
    switch (opline->opcode) {
        case ZEND_INIT_FCALL:
        case ZEND_INIT_FCALL_BY_NAME:
        case ZEND_INIT_NS_FCALL_BY_NAME:
        case ZEND_INIT_DYNAMIC_CALL:
        case ZEND_INIT_USER_CALL:
        case ZEND_INIT_METHOD_CALL:
        case ZEND_INIT_STATIC_METHOD_CALL:
        case ZEND_INIT_PARENT_PROPERTY_HOOK_CALL:
        case ZEND_NEW:
            return true;
    }
    return false;
}

typedef struct {
    const zend_op *begin;
    const zend_op *sent; /* the last opcode to pass it an argument, if any has */
    bool resized;        /* its frame may be larger than `begin` made it */
} oxphp_open_call;

/* The innermost call open at `opline`, read backwards from it.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute.c cleanup_unfinished_calls() */
static bool oxphp_open_call_at(const zend_op_array *op_array, const zend_op *opline,
                               oxphp_open_call *open) {
    uint32_t made = 0;
    open->sent = NULL;
    open->resized = false;
    for (; opline >= op_array->opcodes; opline--) {
        if (oxphp_op_begins_call(opline)) {
            if (made == 0) {
                open->begin = opline;
                return true;
            }
            made--;
            continue;
        }
        switch (opline->opcode) {
#if PHP_VERSION_ID >= 80600
            case ZEND_CALLABLE_CONVERT_PARTIAL:
#endif
            case ZEND_DO_FCALL:
            case ZEND_DO_ICALL:
            case ZEND_DO_UCALL:
            case ZEND_DO_FCALL_BY_NAME:
            case ZEND_CALLABLE_CONVERT:
                made++;
                break;
            case ZEND_SEND_VAL:
            case ZEND_SEND_VAL_EX:
            case ZEND_SEND_VAR:
            case ZEND_SEND_VAR_EX:
            case ZEND_SEND_FUNC_ARG:
            case ZEND_SEND_REF:
            case ZEND_SEND_VAR_NO_REF:
            case ZEND_SEND_VAR_NO_REF_EX:
            case ZEND_SEND_USER:
            case ZEND_SEND_ARRAY:
            case ZEND_SEND_UNPACK:
            case ZEND_CHECK_UNDEF_ARGS:
                if (made == 0) {
                    if (open->sent == NULL) {
                        open->sent = opline;
                    }
                    open->resized |= opline->op2_type == IS_CONST || opline->opcode == ZEND_SEND_ARRAY ||
                                     opline->opcode == ZEND_SEND_UNPACK;
                }
                break;
        }
    }
    return false;
}

/* How many arguments have been passed to an open call, the last one perhaps counted
 * ahead of being stored. */
static uint32_t oxphp_args_passed(const zend_execute_data *call, const zend_op *sent) {
    if (sent == NULL) {
        return 0;
    }
    const bool counts = sent->op2_type == IS_CONST || sent->opcode == ZEND_SEND_ARRAY ||
                        sent->opcode == ZEND_SEND_UNPACK || sent->opcode == ZEND_CHECK_UNDEF_ARGS;
    return counts ? ZEND_CALL_NUM_ARGS(call) : sent->op2.num;
}

/* Whether the last argument passed to an open call may not be stored, by `sent`, the
 * opcode a fatal came from the middle of. The slot then holds whatever the stack held
 * there. An undefined variable is warned about before its null is written, and a value
 * that has to be passed by reference before it is, by which time an array's named key
 * has been counted. Told to be stored are:
 *
 *   - the argument that "Only variables should be passed by reference" is about, where
 *     `warned` tells that from a time limit or a cancellation noticed on a jump to the
 *     opcode, which has not run then;
 *   - the last one counted where a named argument fills a gap, or is collected by a
 *     variadic. Which slot is its own is in the opcode's cache; for a function that is
 *     not cached this cannot be told.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_SEND_VAR,
 *       ZEND_SEND_USER, ZEND_SEND_VAR_NO_REF, ZEND_SEND_VAR_NO_REF_EX, ZEND_SEND_ARRAY,
 *       ZEND_SEND_UNPACK; Zend/zend_execute.c zend_handle_named_arg() */
static bool oxphp_last_arg_in_doubt(const zend_execute_data *execute_data, const zend_execute_data *call,
                                    const zend_op *sent, bool warned) {
    const uint32_t num_args = ZEND_CALL_NUM_ARGS(call);
    switch (sent->opcode) {
        case ZEND_SEND_UNPACK:
        case ZEND_CHECK_UNDEF_ARGS:
            return false;
        case ZEND_SEND_ARRAY:
            return ARG_MUST_BE_SENT_BY_REF(call->func, num_args);
        case ZEND_SEND_VAR_NO_REF:
        case ZEND_SEND_VAR_NO_REF_EX:
            if (warned) {
                return false;
            }
            break;
    }
    if (sent->op2_type == IS_CONST) {
        void **cache = CACHE_ADDR(sent->result.num);
        const uintptr_t slot = (uintptr_t) cache[1];
        if (cache[0] == (void *) ((uintptr_t) call->func->common.arg_info | 1) &&
            (slot == call->func->common.num_args || slot + 1 != num_args)) {
            return false;
        }
    }
    return true;
}

/* The function the opcode that began a call last found, where it keeps one.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_INIT_FCALL,
 *       ZEND_INIT_METHOD_CALL, ZEND_INIT_STATIC_METHOD_CALL, ZEND_NEW */
static zend_function *oxphp_function_begun(const zend_execute_data *execute_data, const zend_op *begin) {
    switch (begin->opcode) {
        case ZEND_INIT_FCALL:
        case ZEND_INIT_FCALL_BY_NAME:
        case ZEND_INIT_NS_FCALL_BY_NAME:
            return CACHED_PTR(begin->result.num);
        case ZEND_INIT_METHOD_CALL:
        case ZEND_INIT_STATIC_METHOD_CALL:
            return begin->op2_type == IS_CONST ? CACHED_PTR(begin->result.num + sizeof(void *)) : NULL;
        case ZEND_NEW: {
            zend_class_entry *ce = begin->op1_type == IS_CONST ? CACHED_PTR(begin->op2.num) : NULL;
            return ce != NULL ? ce->constructor : NULL;
        }
    }
    return NULL;
}

static bool oxphp_on_vm_stack(zend_vm_stack stack, const char *start, size_t size) {
    for (zend_vm_stack page = stack; page != NULL; page = page->prev) {
        if (start >= (const char *) ZEND_VM_STACK_ELEMENTS(page) && start + size <= (const char *) page->end) {
            return true;
        }
    }
    return false;
}

/* The frame of the innermost call open at `opline`, by where it has to stand: the
 * outermost open call right after the frame that makes it, each other right after
 * the one outside it. For a call that EX(call) does not lead to; `linked` is false
 * where the call itself may not name the one outside it. `end` is where that frame
 * ends, or the calling frame's own end with no call open. NULL for both where this
 * cannot be told for certain: an argument that resized a frame, a function the
 * opcode does not cache, a frame that opened a page of the VM stack, a generator,
 * which is not on that stack. */
static zend_execute_data *oxphp_open_call_frame(zend_vm_stack stack, zend_execute_data *execute_data,
                                                const zend_op *opline, bool linked, const char **end) {
    oxphp_open_call open;
    if (!oxphp_open_call_at(&EX(func)->op_array, opline, &open)) {
        *end = (ZEND_CALL_INFO(execute_data) & ZEND_CALL_GENERATOR)
                   ? NULL
                   : (const char *) execute_data +
                         zend_vm_calc_used_stack(ZEND_CALL_NUM_ARGS(execute_data), EX(func));
        return NULL;
    }
    const zend_execute_data *outer = oxphp_open_call_frame(stack, execute_data, open.begin - 1, true, end);
    zend_execute_data *call = (zend_execute_data *) *end;
    zend_function *func = open.resized ? NULL : oxphp_function_begun(execute_data, open.begin);
    *end = NULL;
    if (call == NULL || func == NULL) {
        return NULL;
    }
    const size_t size = zend_vm_calc_used_stack(open.begin->extended_value, func);
    if (!oxphp_on_vm_stack(stack, (const char *) call, size) || call->func != func ||
        (linked && call->prev_execute_data != outer)) {
        return NULL;
    }
    *end = (const char *) call + size;
    return call;
}

/* Whether what `value` names is being given up: its last reference is gone, and what
 * the fatal came from is a destructor, its own or of something in it. The fatal then
 * flags every object as destructed, so that is asked of the snapshot taken ahead of it.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_objects_API.c zend_objects_store_del();
 *       Zend/zend_variables.c rc_dtor_func() */
static bool oxphp_given_up(const zval *value) {
    if (Z_TYPE_P(value) == IS_OBJECT) {
        return (OBJ_FLAGS(Z_OBJ_P(value)) & IS_OBJ_DESTRUCTOR_CALLED) &&
               !oxphp_destructed_by_the_fatal(Z_OBJ_P(value));
    }
    return Z_REFCOUNTED_P(value) && Z_REFCOUNT_P(value) == 0;
}

/* Whether the engine was giving up `call` for an exception. It marks none of what it
 * has given up, so this looks from the end of its order back: up to the one it was at,
 * everything is whole.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute.c cleanup_unfinished_calls() */
static bool oxphp_call_given_up(zend_execute_data *call) {
    zval held;
    if (call->func->common.fn_flags & ZEND_ACC_CLOSURE) {
        ZVAL_OBJ(&held, ZEND_CLOSURE_OBJECT(call->func));
        if (oxphp_given_up(&held)) {
            return true;
        }
    }
    if ((ZEND_CALL_INFO(call) & ZEND_CALL_HAS_EXTRA_NAMED_PARAMS) &&
        GC_REFCOUNT(call->extra_named_params) == 0) {
        return true;
    }
    if ((ZEND_CALL_INFO(call) & ZEND_CALL_RELEASE_THIS) && oxphp_given_up(&call->This)) {
        return true;
    }
    for (uint32_t i = ZEND_CALL_NUM_ARGS(call); i > 0; i--) {
        if (oxphp_given_up(ZEND_CALL_ARG(call, i))) {
            return true;
        }
    }
    return false;
}

/* Make EX(call) lead to every call the frame had begun and not made, and set each
 * one's argument count to what may be released. The list is paired with the
 * opcodes, so it is dropped where the two disagree on how many calls are open.
 * Three things part them, and the call missing is then looked for by its place:
 *
 *   - The engine takes a call off the list before it reports its function
 *     #[\Deprecated], or #[\NoDiscard].
 *   - A call whose skipped argument is having its default evaluated links back to
 *     this frame, and the engine keeps the link to the call outside it in a C local.
 *   - The tracing JIT links a call it begins only once a later opcode needs the link,
 *     and it judges that passing an argument never does; yet an undefined variable
 *     passed is warned about. It links every other call before it begins the next,
 *     so the one missing is the innermost.
 *
 * And dropped where the engine had begun to give the calls up itself, or can have: with
 * something being destroyed and the last argument in doubt, that one may be what is, and
 * those ahead of it are gone then.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_DO_FCALL,
 *       ZEND_DO_FCALL_BY_NAME; Zend/zend_execute.c zend_handle_undef_args(),
 *       start_fake_frame(); ext/opcache/jit/zend_jit.c zend_jit_needs_call_chain();
 *       zend_jit_ir.c zend_jit_push_call_frame(), zend_jit_send_var() */
static void oxphp_settle_open_calls(const volatile oxphp_frame_walk *walk, const zend_op *bailed) {
    zend_execute_data *execute_data = walk->ex;
    const zend_execute_data *above = walk->above;
    const bool warned = walk->warned;
#if PHP_VERSION_ID >= 80500
    const uint32_t reported = ZEND_ACC_DEPRECATED | ZEND_ACC_NODISCARD;
#else
    const uint32_t reported = ZEND_ACC_DEPRECATED;
#endif
    const zend_op_array *op_array = &EX(func)->op_array;
    const zend_op *from = bailed;
    const char *end;
    oxphp_open_call open;

    if (oxphp_op_begins_call(bailed)) {
        from--; /* not linked, nor pushed, when a fatal comes out of it */
    } else if (warned && (bailed->opcode == ZEND_DO_FCALL || bailed->opcode == ZEND_DO_FCALL_BY_NAME)) {
        zend_execute_data *call = oxphp_open_call_frame(walk->stack, execute_data, bailed - 1, true, &end);
        if (call != NULL && end == (const char *) above && call->prev_execute_data == EX(call) &&
            (call->func->common.fn_flags & reported)) {
            EX(call) = call;
            from--;
        }
    }

    uint32_t opened = 0;
    for (const zend_op *opline = from; oxphp_open_call_at(op_array, opline, &open); opline = open.begin - 1) {
        opened++;
    }
    if (opened > 0 && EX(call) != NULL && EX(call)->prev_execute_data == execute_data) {
        oxphp_open_call_at(op_array, from, &open);
        zend_execute_data *outer = oxphp_open_call_frame(walk->stack, execute_data, open.begin - 1, true, &end);
        EX(call)->prev_execute_data = end == (const char *) EX(call) ? outer : NULL;
    } else {
        uint32_t linked = 0;
        for (const zend_execute_data *call = EX(call); call != NULL; call = call->prev_execute_data) {
            linked++;
        }
        if (warned && linked + 1 == opened) {
            zend_execute_data *call = oxphp_open_call_frame(walk->stack, execute_data, from, false, &end);
            if (call != NULL && end == (const char *) above) {
                call->prev_execute_data = EX(call);
                EX(call) = call;
                linked++;
            }
        }
        if (linked != opened) {
            EX(call) = NULL;
            return;
        }
    }

    bool in_doubt = false;
    const zend_op *opline = from;
    for (zend_execute_data *call = EX(call);
         call != NULL && oxphp_open_call_at(op_array, opline, &open);
         call = call->prev_execute_data, opline = open.begin - 1) {
        ZEND_CALL_NUM_ARGS(call) = oxphp_args_passed(call, open.sent);
        if (open.sent == bailed && ZEND_CALL_NUM_ARGS(call) > 0 &&
            oxphp_last_arg_in_doubt(execute_data, call, bailed, warned)) {
            ZEND_CALL_NUM_ARGS(call)--;
            in_doubt = true;
        }
    }
    if (EX(call) != NULL && ((in_doubt && walk->destroyed) || oxphp_call_given_up(EX(call)))) {
        EX(call) = NULL;
    }
}

/* The frames of the calls are not freed, as the engine frees them here: it gives
 * back the VM stack page a call opened, asserting it is the top one, which for a
 * frame below the innermost one it is not. The rewind gives the pages back. */
static void oxphp_release_open_calls(zend_execute_data *execute_data) {
    zend_execute_data *call;
    while ((call = EX(call)) != NULL) {
        oxphp_release_args(call);
        if (ZEND_CALL_INFO(call) & ZEND_CALL_RELEASE_THIS) {
            ZEND_DEL_CALL_FLAG(call, ZEND_CALL_RELEASE_THIS);
            OBJ_RELEASE(Z_OBJ(call->This));
        }
        oxphp_release_named_args(call);
        EX(call) = call->prev_execute_data;
        if (call->func->common.fn_flags & ZEND_ACC_CLOSURE) {
            OBJ_RELEASE(ZEND_CLOSURE_OBJECT(call->func));
        } else if (call->func->common.fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE) {
            oxphp_free_trampoline(call->func);
        }
    }
}

/* An interpolated string is built as a row of pieces, and the opcode that adds one
 * converts the value first and writes the piece after: the opcode the fatal stopped
 * has written none. */
static void oxphp_release_rope(zend_string **rope, const zend_op *last, const zend_op *bailed) {
    uint32_t pieces = last->opcode == ZEND_ROPE_INIT ? 1 : last->extended_value + 1;
    if (last == bailed) {
        pieces--;
    }
    for (uint32_t i = 0; i < pieces; i++) {
        zend_string_release_ex(rope[i], 0);
    }
}

/* Whether what the slot is for, as the frame stands at this opcode, can be a $this that
 * ZEND_FETCH_THIS made. The JIT may have left the slot as it was then, with no reference
 * taken, for as long as nothing is called through an opcode of its own. A branch made to
 * end in the slot leaves by the jump right after, over what the others put there.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/opcache/jit/zend_jit_trace.c
 *       zend_jit_may_delay_fetch_this() */
static bool oxphp_slot_is_for_this(const zend_op_array *op_array, const zend_op *opline, uint32_t slot) {
    for (const zend_op *from = op_array->opcodes; from < opline; from++) {
        if (from->opcode != ZEND_FETCH_THIS || from->result.var != slot) {
            continue;
        }
        const zend_op *next = from + 1;
        if (next->opcode == ZEND_JMP) {
            next = OP_JMP_ADDR(next, next->op1);
        }
        while (next < opline && !((next->result_type & (IS_VAR | IS_TMP_VAR)) && next->result.var == slot)) {
            next++;
        }
        if (next == opline) {
            return true;
        }
    }
    return false;
}

/* zend_cleanup_unfinished_execution() without the calls, and moved past a range
 * before what it holds is given up.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute.c cleanup_live_vars() */
static void oxphp_release_temporaries(volatile oxphp_frame_walk *walk, const zend_op *bailed) {
    zend_execute_data *ex = walk->ex;
    const zend_op_array *op_array = &ex->func->op_array;
    const uint32_t op_num = (uint32_t) (bailed - op_array->opcodes);
    while (walk->range < (uint32_t) op_array->last_live_range) {
        const zend_live_range *range = &op_array->live_range[walk->range];
        walk->range++;
        const uint32_t kind = range->var & ZEND_LIVE_MASK;
        if (range->start > op_num || op_num >= range->end || (walk->left && kind != ZEND_LIVE_SILENCE)) {
            continue;
        }
        zval *var = ZEND_CALL_VAR(ex, range->var & ~ZEND_LIVE_MASK);
        switch (kind) {
            case ZEND_LIVE_LOOP:
                if (Z_TYPE_P(var) != IS_ARRAY && Z_FE_ITER_P(var) != (uint32_t) -1) {
                    zend_hash_iterator_del(Z_FE_ITER_P(var));
                }
                ZEND_FALLTHROUGH;
            case ZEND_LIVE_TMPVAR:
                if (!oxphp_jit_can_run ||
                    !oxphp_slot_is_for_this(op_array, bailed, range->var & ~ZEND_LIVE_MASK)) {
                    oxphp_release_values(var, 1);
                }
                break;
            case ZEND_LIVE_NEW:
                zend_object_store_ctor_failed(Z_OBJ_P(var));
                OBJ_RELEASE(Z_OBJ_P(var));
                break;
            case ZEND_LIVE_ROPE: {
                const zend_op *last = bailed;
                while ((last->opcode != ZEND_ROPE_ADD && last->opcode != ZEND_ROPE_INIT) ||
                       last->result.var != (range->var & ~ZEND_LIVE_MASK)) {
                    last--;
                }
                oxphp_release_rope((zend_string **) var, last, bailed);
                break;
            }
            case ZEND_LIVE_SILENCE:
                if (E_HAS_ONLY_FATAL_ERRORS(EG(error_reporting)) && !E_HAS_ONLY_FATAL_ERRORS(Z_LVAL_P(var))) {
                    EG(error_reporting) = Z_LVAL_P(var);
                }
                break;
        }
    }
}

/* What the `finally` block of `element` has put off, if it is being run: the value a
 * `return` was leaving with, or the exception on its way out. No live range covers
 * either. IS_UNDEF for neither; `take` takes it out of the frame.
 * ZEND_DISCARD_EXCEPTION, a `return` inside the block, gives it up itself.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_FAST_CALL,
 *       ZEND_DISCARD_EXCEPTION */
static zval oxphp_put_off(zend_execute_data *ex, const zend_try_catch_element *element,
                          const zend_op *bailed, bool take) {
    const zend_op *opcodes = ex->func->op_array.opcodes;
    const uint32_t op_num = (uint32_t) (bailed - opcodes);
    zval held;
    ZVAL_UNDEF(&held);
    if (element->finally_op == 0 || op_num < element->finally_op || op_num > element->finally_end) {
        return held;
    }
    const uint32_t var = opcodes[element->finally_end].op1.var;
    if (bailed->opcode == ZEND_DISCARD_EXCEPTION && bailed->op1.var == var) {
        return held;
    }
    zval *fast_call = ZEND_CALL_VAR(ex, var);
    const uint32_t left_from = Z_OPLINE_NUM_P(fast_call);
    if (Z_OBJ_P(fast_call) != NULL) {
        ZVAL_OBJ(&held, Z_OBJ_P(fast_call));
        if (take) {
            Z_OBJ_P(fast_call) = NULL;
        }
    } else if (left_from != (uint32_t) -1 && (opcodes[left_from].op2_type & (IS_TMP_VAR | IS_VAR))) {
        zval *value = ZEND_CALL_VAR(ex, opcodes[left_from].op2.var);
        ZVAL_COPY_VALUE(&held, value);
        if (take) {
            ZVAL_UNDEF(value);
        }
    }
    return held;
}

static void oxphp_release_put_off(volatile oxphp_frame_walk *walk, const zend_op *bailed) {
    while (walk->tries > 0) {
        walk->tries--;
        zval held = oxphp_put_off(walk->ex, &walk->ex->func->op_array.try_catch_array[walk->tries], bailed, true);
        zval_ptr_dtor(&held);
    }
}

/* Whether an exception leaving the frame, or going to a `catch` or a `finally` block of
 * it, had the engine past the calls in what it gives up on the way. A destructor run
 * there finds the opline back on the opcode that threw, as if that were still running.
 * The engine empties what a live range covers, but not an object being constructed, nor
 * what a block has put off, so those are told by the one it was at, looking from the end
 * of its order back: up to that one, everything is whole.
 *
 * An exception a `finally` block had put off leaves from an opcode that does not save
 * its opline. `bailed` is then some earlier opcode, and what that one had in flight can
 * have moved on, so nothing of the frame is released by it.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_FAST_RET,
 *       zend_dispatch_try_catch_finally_helper; Zend/zend_execute.c cleanup_live_vars();
 *       Zend/zend_objects.c zend_objects_destroy_object() */
static bool oxphp_frame_left_by_exception(zend_execute_data *ex, const zend_op *bailed) {
    const zend_op_array *op_array = &ex->func->op_array;
    const uint32_t op_num = (uint32_t) (bailed - op_array->opcodes);
    for (int i = op_array->last_live_range; i > 0; i--) {
        const zend_live_range *range = &op_array->live_range[i - 1];
        if (range->start > op_num || op_num >= range->end) {
            continue;
        }
        const uint32_t kind = range->var & ZEND_LIVE_MASK;
        const zval *var = ZEND_CALL_VAR(ex, range->var & ~ZEND_LIVE_MASK);
        if (((kind == ZEND_LIVE_TMPVAR || kind == ZEND_LIVE_LOOP) && Z_ISUNDEF_P(var)) ||
            (kind == ZEND_LIVE_NEW && oxphp_given_up(var))) {
            return true;
        }
    }
    for (int i = 0; i < op_array->last_try_catch; i++) {
        const zval held = oxphp_put_off(ex, &op_array->try_catch_array[i], bailed, false);
        if (oxphp_given_up(&held)) {
            return true;
        }
    }
    return false;
}

/* Whether the opcode gives its temporary operands up only once a method it called for
 * one of them has returned, in the VM and in the JIT's code for it. ZEND_CASE and the two
 * of a list never do for the first, which is in its live range still.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h; ext/opcache/jit/zend_jit_ir.c,
 *       zend_jit_helpers.c */
static bool oxphp_opcode_holds_operands(uint8_t opcode) {
    switch (opcode) {
        case ZEND_CONCAT:
        case ZEND_FAST_CONCAT:
        case ZEND_IS_EQUAL:
        case ZEND_IS_NOT_EQUAL:
        case ZEND_IS_SMALLER:
        case ZEND_IS_SMALLER_OR_EQUAL:
        case ZEND_SPACESHIP:
        case ZEND_CASE:
        case ZEND_FETCH_DIM_R:
        case ZEND_FETCH_DIM_W:
        case ZEND_FETCH_DIM_RW:
        case ZEND_FETCH_DIM_IS:
        case ZEND_FETCH_DIM_FUNC_ARG:
        case ZEND_FETCH_DIM_UNSET:
        case ZEND_FETCH_LIST_R:
        case ZEND_FETCH_LIST_W:
        case ZEND_FETCH_OBJ_R:
        case ZEND_FETCH_OBJ_W:
        case ZEND_FETCH_OBJ_RW:
        case ZEND_FETCH_OBJ_IS:
        case ZEND_FETCH_OBJ_FUNC_ARG:
        case ZEND_FETCH_OBJ_UNSET:
        case ZEND_ASSIGN_DIM:
        case ZEND_ASSIGN_OBJ:
        case ZEND_ASSIGN_DIM_OP:
        case ZEND_ASSIGN_OBJ_OP:
        case ZEND_PRE_INC_OBJ:
        case ZEND_PRE_DEC_OBJ:
        case ZEND_POST_INC_OBJ:
        case ZEND_POST_DEC_OBJ:
        case ZEND_UNSET_DIM:
        case ZEND_UNSET_OBJ:
        case ZEND_ISSET_ISEMPTY_DIM_OBJ:
        case ZEND_ISSET_ISEMPTY_PROP_OBJ:
            return true;
        default:
            return false;
    }
}

/* Whether the first operand can be one the JIT took no reference for: what the opcode
 * just before read out of an array or a property for this one alone, or a $this that it
 * did not even put in the slot. Code the JIT has not compiled is not told from the rest,
 * and leaves its reference.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/opcache/jit/zend_jit.c
 *       zend_jit_may_avoid_refcounting(); zend_jit_trace.c zend_jit_may_delay_fetch_this() */
static bool oxphp_operand_may_be_borrowed(const zend_op_array *op_array, const zend_op *opline) {
    if (!oxphp_jit_can_run || !(opline->op1_type & (IS_VAR | IS_TMP_VAR))) {
        return false;
    }
    bool this_delayed = false;
    bool read_borrowed = false;
    switch (opline->opcode) {
        case ZEND_FETCH_OBJ_R:
        case ZEND_FETCH_OBJ_IS:
        case ZEND_FETCH_OBJ_FUNC_ARG:
            this_delayed = read_borrowed = opline->op2_type == IS_CONST;
            break;
        case ZEND_FETCH_OBJ_W:
        case ZEND_ASSIGN_OBJ:
        case ZEND_ASSIGN_OBJ_OP:
        case ZEND_PRE_INC_OBJ:
        case ZEND_PRE_DEC_OBJ:
        case ZEND_POST_INC_OBJ:
        case ZEND_POST_DEC_OBJ:
            this_delayed = opline->op2_type == IS_CONST;
            break;
        case ZEND_FETCH_DIM_R:
        case ZEND_FETCH_DIM_IS:
        case ZEND_FETCH_DIM_FUNC_ARG:
            read_borrowed = true;
            break;
        case ZEND_ISSET_ISEMPTY_DIM_OBJ:
            read_borrowed = !(opline->extended_value & ZEND_ISEMPTY);
            break;
        default:
            break;
    }
    if (this_delayed && oxphp_slot_is_for_this(op_array, opline, opline->op1.var)) {
        return true;
    }
    const zend_op *from = opline - 1;
    if (!read_borrowed || !(from->result_type & (IS_VAR | IS_TMP_VAR)) || from->result.var != opline->op1.var) {
        return false;
    }
    switch (from->opcode) {
        case ZEND_FETCH_DIM_R:
        case ZEND_FETCH_DIM_IS:
        case ZEND_FETCH_DIM_FUNC_ARG:
        case ZEND_FETCH_LIST_R:
        case ZEND_FETCH_OBJ_R:
        case ZEND_FETCH_OBJ_IS:
        case ZEND_FETCH_OBJ_FUNC_ARG:
            return true;
        default:
            return false;
    }
}

/* `only`: no other value than this object, unless NULL. `copied`: C code has a reference
 * to the value as well. That one is not given up for what a variable shares, which can be
 * another value by now. */
static void oxphp_release_operand(zend_execute_data *ex, uint8_t type, znode_op op, const zend_object *only,
                                  bool copied) {
    if (type & (IS_VAR | IS_TMP_VAR)) {
        zval *value = ZEND_CALL_VAR(ex, op.var);
        if (only == NULL || (Z_TYPE_P(value) == IS_OBJECT && Z_OBJ_P(value) == only)) {
            if (copied && Z_REFCOUNTED_P(value) && !Z_ISREF_P(value)) {
                Z_DELREF_P(value);
            }
            oxphp_release_values(value, 1);
        }
    }
}

static bool oxphp_operand_is(const zend_execute_data *ex, uint8_t type, znode_op op, const zend_object *object);

/* The temporaries the opcode itself consumes, as it stands in a method it called for
 * walk->served: past their live ranges, and given back by the opcode only once it is done
 * with them. */
static void oxphp_release_operands(const volatile oxphp_frame_walk *walk, const zend_op *opline) {
    zend_execute_data *ex = walk->ex;
    const zend_op_array *op_array = &ex->func->op_array;
    const zend_op *data = opline + 1;
    const zend_object *only = oxphp_opcode_holds_operands(opline->opcode) ? NULL : walk->served;
    /* The JIT can have the key of an element of an array in a register, and what the slot
     * was used for before is in there still. An object is given its key in the slot. Asked
     * here, as the first operand is given up below.
     * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/opcache/jit/zend_jit_ir.c
     *       zend_jit_assign_dim(), zend_jit_assign_dim_op() */
    const bool op2_in_slot =
        !oxphp_jit_can_run || (opline->opcode != ZEND_ASSIGN_DIM && opline->opcode != ZEND_ASSIGN_DIM_OP) ||
        oxphp_operand_is(ex, opline->op1_type, opline->op1, walk->served);

    if (!oxphp_operand_may_be_borrowed(op_array, opline)) {
        /* The string an object is joined to has a reference more while the object is
         * converted.
         * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_operators.c concat_function();
         *       Zend/zend_vm_def.h ZEND_FAST_CONCAT */
        const bool copied = (opline->opcode == ZEND_CONCAT || opline->opcode == ZEND_FAST_CONCAT) &&
                            (opline->op1_type & (IS_VAR | IS_TMP_VAR)) &&
                            Z_TYPE_P(ZEND_CALL_VAR(ex, opline->op1.var)) == IS_STRING;
        oxphp_release_operand(ex, opline->op1_type, opline->op1, only, copied);
    }
    if (op2_in_slot) {
        oxphp_release_operand(ex, opline->op2_type, opline->op2, only, walk->offset_held);
    }
    if (data < op_array->opcodes + op_array->last && data->opcode == ZEND_OP_DATA) {
        oxphp_release_operand(ex, data->op1_type, data->op1, only, false);
    }
}

/* What a PHP frame held in flight at the opcode the bailout left it on: the calls
 * it had begun, and the temporaries the engine tracks by live range — the subject
 * of a foreach, an operand waiting for the other one, an object whose constructor
 * has not returned, the pieces of an interpolated string. The engine releases
 * them when an exception leaves a frame from that opcode, which a bailout skips.
 *
 * That release is sound only at an opcode that was running, with every temporary
 * in range of it live, and the engine's exception unwinding depends on the same:
 * a handler saves its opline before anything that can raise an error, and the
 * JIT stores the opline and every temporary that may need releasing before any
 * such point — though not always the calls it had begun, see
 * oxphp_settle_open_calls(). A fatal is raised from those same points, and from a
 * destructor that this very release runs, see oxphp_frame_left_by_exception().
 *
 * `leaving`: the engine was past all of it, on its way out of the frame.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute.c cleanup_live_vars();
 *       ext/opcache/jit/zend_jit.c ZREG_STORE for live-range temporaries;
 *       ext/opcache/jit/zend_jit_ir.c zend_jit_set_ip() */
static void oxphp_release_in_flight(volatile oxphp_frame_walk *walk, bool leaving) {
    zend_execute_data *ex = walk->ex;
    const zend_op_array *op_array = &ex->func->op_array;
    const zend_op *bailed = ex->opline;
    if (bailed < op_array->opcodes || bailed >= op_array->opcodes + op_array->last) {
        return;
    }
    if (!walk->opened) {
        walk->opened = true;
        walk->left = leaving || oxphp_frame_left_by_exception(ex, bailed);
        if (walk->left) {
            ex->call = NULL;
        } else {
            walk->tries = (uint32_t) op_array->last_try_catch;
            /* Past the end of the rope's live range. The opcode gives the pieces up
             * itself once a conversion has thrown. */
            if (bailed->opcode == ZEND_ROPE_END && !walk->destroyed) {
                oxphp_release_rope((zend_string **) ZEND_CALL_VAR(ex, bailed->op1.var), bailed, bailed);
            }
            oxphp_settle_open_calls(walk, bailed);
        }
    }
    /* Calls before temporaries: an object whose constructor had not returned is
     * held by both, and the temporary's release is the last one. */
    oxphp_release_open_calls(ex);
    oxphp_release_temporaries(walk, bailed);
    if (walk->served != NULL) {
        oxphp_release_operands(walk, bailed);
    }
    oxphp_release_put_off(walk, bailed);
}

/* ── The other things a frame can own ── */

/* SplFileObject names the path it is opening without a reference of its own, and
 * takes one once the stream is open; until then the path is its caller's. Released
 * with the object, it would be given up twice. The path of the stream itself is
 * set right after that reference is taken.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/spl/spl_directory.c
 *       SplFileObject::__construct(), spl_filesystem_object_create_type(),
 *       spl_filesystem_file_open() */
static spl_filesystem_object *oxphp_spl_file(zend_object *object) {
    return (spl_filesystem_object *) ((char *) object - offsetof(spl_filesystem_object, std));
}

static void oxphp_forget_borrowed_path(const zval *file) {
    if (Z_TYPE_P(file) == IS_OBJECT && instanceof_function(Z_OBJCE_P(file), spl_ce_SplFileObject)) {
        spl_filesystem_object *intern = oxphp_spl_file(Z_OBJ_P(file));
        if (intern->orig_path == NULL) {
            intern->file_name = NULL;
        }
    }
}

/* The same for one no frame leads to: openFile() called from C, or with no use for
 * its result, builds it in a C local. Found by the path it shares with `info`, and
 * given the reference, since another stack can be opening the same file. */
static void oxphp_own_borrowed_paths(zend_object *info) {
    zend_string *path = oxphp_spl_file(info)->file_name;
    for (uint32_t i = 1; path != NULL && i < EG(objects_store).top; i++) {
        zend_object *object = EG(objects_store).object_buckets[i];
        if (IS_OBJ_VALID(object) && instanceof_function(object->ce, spl_ce_SplFileObject) &&
            oxphp_spl_file(object)->file_name == path && oxphp_spl_file(object)->orig_path == NULL) {
            zend_string_addref(path);
        }
    }
}

/* The result an internal function was building when the fatal came. The call
 * opcode hands it a slot of the calling frame, and a call that never returns
 * leaves there what it had built — array_map() the array it was filling. The
 * slot lies past the live ranges of that opcode, so no other release reaches it.
 *
 * Only a call the caller's own call opcode made: a call made by
 * zend_call_function() is flagged ZEND_CALL_TOP and builds its result in a C
 * local of whoever called it. And where the JIT can have compiled the caller, only
 * a call that no observer's begin handler watches: the VM nulls the slot before it
 * runs those, but the JIT runs them first, so a fatal raised in one leaves the slot
 * as an earlier opcode left it.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_DO_ICALL, ZEND_DO_FCALL,
 *       ZEND_DO_FCALL_BY_NAME; ext/opcache/jit/zend_jit_ir.c zend_jit_do_fcall();
 *       Zend/zend_observer.c zend_observer_fcall_install() */
static void oxphp_release_internal_result(zend_execute_data *call, zend_execute_data *caller) {
    const zend_op_array *op_array = (ZEND_CALL_INFO(call) & ZEND_CALL_TOP) ? NULL : oxphp_frame_code(caller);
    if (op_array == NULL) {
        return;
    }
    const zend_op *opline = caller->opline;
    if ((op_array->fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE) || opline < op_array->opcodes ||
        opline >= op_array->opcodes + op_array->last || opline->result_type == IS_UNUSED ||
        (opline->opcode != ZEND_DO_ICALL && opline->opcode != ZEND_DO_FCALL &&
         opline->opcode != ZEND_DO_FCALL_BY_NAME)) {
        return;
    }
    if (ZEND_OBSERVER_ENABLED && oxphp_jit_can_run &&
        (RUN_TIME_CACHE(&call->func->common) == NULL ||
         *ZEND_OBSERVER_DATA(call->func) != ZEND_OBSERVER_NONE_OBSERVED)) {
        return;
    }
    zval *result = ZEND_CALL_VAR(caller, opline->result.var);
    if (call->func->common.scope == spl_ce_SplFileInfo) {
        oxphp_forget_borrowed_path(result); /* openFile() */
    }
    oxphp_release_values(result, 1);
}

/* Whether `ex` is a call the engine made the current frame without entering it,
 * to evaluate a default its caller did not pass: a named argument that skips a
 * parameter whose default is a constant expression — `new Dep()`, a class
 * constant to autoload — runs PHP that way. The call is linked to the frame
 * that was current as if it had been entered, until the evaluation ends.
 *
 * Either the frame below was making the call, from the opcode that fills in its
 * defaults (where that cannot be read, see oxphp_frame_is_script(), it still lists the
 * call, which a frame does until it enters one), or zend_call_function() was, and left it on the parameter whose
 * default it is evaluating, with that slot still undefined. A call that was
 * entered stands on that opcode only for a parameter it was passed, or one past
 * its argument count.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute.c zend_handle_undef_args(),
 *       start_fake_frame(); Zend/zend_execute_API.c zend_call_function() */
static bool oxphp_frame_evaluating_defaults(zend_execute_data *ex, zend_execute_data *prev) {
    const zend_op_array *caller = oxphp_frame_code(prev);
    if (caller == NULL) {
        if (oxphp_frame_is_script(prev) && prev->call == ex) {
            return true;
        }
    } else if (prev->call == ex && prev->opline >= caller->opcodes && prev->opline < caller->opcodes + caller->last &&
               prev->opline->opcode == ZEND_CHECK_UNDEF_ARGS) {
        return true;
    }
    if (!(ZEND_CALL_INFO(ex) & ZEND_CALL_TOP) || !ZEND_USER_CODE(ex->func->type)) {
        return false;
    }
    const zend_op_array *op_array = &ex->func->op_array;
    const zend_op *opline = ex->opline;
    if (opline < op_array->opcodes || opline >= op_array->opcodes + op_array->last ||
        (opline->opcode != ZEND_RECV && opline->opcode != ZEND_RECV_INIT)) {
        return false;
    }
    uint32_t arg = (uint32_t)(opline - op_array->opcodes);
    return arg < ZEND_CALL_NUM_ARGS(ex) && Z_ISUNDEF_P(ZEND_CALL_VAR_NUM(ex, arg));
}

/* Whether `ex` is the constructor of an object a constant expression makes: the
 * default of a parameter, `$d = new Dep()`, or a `const`. Or of an attribute, or of an
 * object among its arguments. The engine holds the object in a C local until the
 * constructor returns, and no frame has that reference.
 * Asked by the class, since the evaluation can call other code from the same opcode:
 * an autoloader, for that class.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_ast.c ZEND_AST_NEW;
 *       Zend/zend_compile.c zend_compile_const_expr_new(),
 *       zend_compile_const_expr_class_reference() (8.5, 8.6) */
static bool oxphp_frame_constructs_constant(const zend_execute_data *ex) {
    const zend_execute_data *prev = ex->prev_execute_data;
    const uint32_t flags = ZEND_CALL_TOP | ZEND_CALL_HAS_THIS | ZEND_CALL_RELEASE_THIS;
    const zend_op_array *op_array = oxphp_frame_code(prev);
    if ((ZEND_CALL_INFO(ex) & flags) != (ZEND_CALL_TOP | ZEND_CALL_HAS_THIS) ||
        !(ex->func->common.fn_flags & ZEND_ACC_CTOR) || op_array == NULL) {
        return false;
    }
    if (oxphp_frame_is_attribute(prev)) {
        return true;
    }
    const zend_op *opline = prev->opline;
    if (opline < op_array->opcodes || opline >= op_array->opcodes + op_array->last ||
        (opline->opcode != ZEND_RECV_INIT && opline->opcode != ZEND_DECLARE_CONST
#if PHP_VERSION_ID >= 80500
         && opline->opcode != ZEND_DECLARE_ATTRIBUTED_CONST
#endif
         )) {
        return false;
    }
    const zval *value = RT_CONSTANT(opline, opline->op2);
    if (Z_TYPE_P(value) != IS_CONSTANT_AST || Z_ASTVAL_P(value)->kind != ZEND_AST_NEW) {
        return false;
    }
    zend_ast *name = Z_ASTVAL_P(value)->child[0];
    return (name->attr >> ZEND_CONST_EXPR_NEW_FETCH_TYPE_SHIFT) != ZEND_FETCH_CLASS_DEFAULT ||
           zend_string_equals_ci(zend_ast_get_str(name), Z_OBJCE(ex->This)->name);
}

static bool oxphp_operand_is(const zend_execute_data *ex, uint8_t type, znode_op op, const zend_object *object) {
    if (!(type & (IS_CV | IS_VAR | IS_TMP_VAR))) {
        return false;
    }
    const zval *value = ZEND_CALL_VAR(ex, op.var);
    if (Z_TYPE_P(value) == IS_INDIRECT) {
        value = Z_INDIRECT_P(value);
    }
    ZVAL_DEREF(value);
    return Z_TYPE_P(value) == IS_OBJECT && Z_OBJ_P(value) == object;
}

/* Whether the object is an operand of the opcode the frame is at, $this included: one that
 * ZEND_FETCH_THIS made may not be in its slot under the JIT. */
static bool oxphp_frame_works_on(const zend_execute_data *ex, const zend_object *object) {
    const zend_op_array *op_array = &ex->func->op_array;
    const zend_op *opline = ex->opline;
    if (opline < op_array->opcodes || opline >= op_array->opcodes + op_array->last) {
        return false;
    }
    const uint32_t op1_kind = ZEND_VM_OP1_FLAGS(zend_get_opcode_flags(opline->opcode)) & ZEND_VM_OP_MASK;
    const bool op1_is_this = (opline->op1_type == IS_UNUSED && op1_kind == ZEND_VM_OP_THIS) ||
                             ((opline->op1_type & (IS_VAR | IS_TMP_VAR)) &&
                              oxphp_slot_is_for_this(op_array, opline, opline->op1.var));
    const zend_op *data = opline + 1;
    return (op1_is_this && Z_OBJ(ex->This) == object) ||
           oxphp_operand_is(ex, opline->op1_type, opline->op1, object) ||
           oxphp_operand_is(ex, opline->op2_type, opline->op2, object) ||
           ((opline->opcode == ZEND_RECV || opline->opcode == ZEND_RECV_INIT) &&
            oxphp_operand_is(ex, IS_CV, opline->result, object)) ||
           (data < op_array->opcodes + op_array->last && data->opcode == ZEND_OP_DATA &&
            oxphp_operand_is(ex, data->op1_type, data->op1, object));
}

/* Whether the opcode takes a reference of its own to the object it was given, for as
 * long as it works on it.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute.c zend_fetch_dimension_address(),
 *       zend_fetch_dimension_address_read(), zend_binary_assign_op_obj_dim(),
 *       zend_assign_op_overloaded_property(), zend_pre_incdec_overloaded_property(),
 *       zend_post_incdec_overloaded_property(); Zend/zend_vm_def.h ZEND_ASSIGN_DIM;
 *       the same in ext/opcache/jit/zend_jit_helpers.c */
static bool oxphp_opcode_holds_object(uint8_t opcode) {
    switch (opcode) {
        case ZEND_FETCH_DIM_R:
        case ZEND_FETCH_DIM_W:
        case ZEND_FETCH_DIM_RW:
        case ZEND_FETCH_DIM_IS:
        case ZEND_FETCH_DIM_FUNC_ARG:
        case ZEND_FETCH_DIM_UNSET:
        case ZEND_FETCH_LIST_R:
        case ZEND_FETCH_LIST_W:
        case ZEND_ASSIGN_DIM:
        case ZEND_ASSIGN_DIM_OP:
        case ZEND_ASSIGN_OBJ_OP:
        case ZEND_PRE_INC_OBJ:
        case ZEND_PRE_DEC_OBJ:
        case ZEND_POST_INC_OBJ:
        case ZEND_POST_DEC_OBJ:
            return true;
        default:
            return false;
    }
}

/* A generator's frame has the flags of such a call and a reference to This of its own. */
static bool oxphp_frame_is_method_called_from_c(const zend_execute_data *ex) {
    return (ZEND_CALL_INFO(ex) & (ZEND_CALL_HAS_THIS | ZEND_CALL_RELEASE_THIS)) == ZEND_CALL_HAS_THIS &&
           oxphp_frame_called_from_c(ex);
}

/* Whether `ex` is a method the engine called to do what an opcode of the frame below
 * asked of an object: convert it to a string, give it a property or an element, count
 * or iterate it. `held` is how many references to the object C code then had in its
 * locals, and `offset_held` whether it had one to the offset of the element. Below an
 * internal function this cannot be told from a callback, for which none is held, and an
 * object that no operand names may be called for anything.
 *
 * The standard handlers hold one, and so do count() and the iterator a foreach starts.
 * ArrayObject and SplFixedArray have handlers that call the method without;
 * SplObjectStorage has its own pass the call on to the standard ones. An
 * error handler, told by its four arguments, can be any method of an operand.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_object_handlers.c
 *       zend_std_cast_object_tostring(), zend_std_read_property(), zend_call_get_hook(),
 *       zend_std_read_dimension() and their siblings; Zend/zend_interfaces.c
 *       zend_user_it_new_iterator(), zend_user_it_get_iterator(); Zend/zend_execute.c
 *       zend_fe_reset_iterator(); Zend/zend_vm_def.h ZEND_COUNT;
 *       ext/spl/spl_array.c, ext/spl/spl_fixedarray.c, ext/spl/spl_observer.c */
static bool oxphp_frame_serves_operand(const zend_execute_data *ex, uint32_t *held, bool *offset_held) {
    const zend_execute_data *below = ex->prev_execute_data;
    if (!oxphp_frame_is_method_called_from_c(ex) || ZEND_CALL_NUM_ARGS(ex) == 4 ||
        oxphp_frame_code(below) == NULL) {
        return false;
    }
    const zend_function *func = ex->func;
    const zend_object *object = Z_OBJ(ex->This);
    if (!oxphp_frame_works_on(below, object)) {
        return false;
    }
    const zend_class_entry *ce = object->ce;
    if (func == ce->__tostring) {
        *held = 1;
        return true;
    }
    const uint8_t opcode = below->opline->opcode;
    const zend_class_arrayaccess_funcs *access = ce->arrayaccess_funcs_ptr;
    const zend_class_iterator_funcs *iteration = ce->iterator_funcs_ptr;
    if (func == ce->__get || func == ce->__set || func == ce->__isset || func == ce->__unset ||
        func->common.prop_info != NULL) {
        *held = 1;
    } else if (access != NULL && (func == access->zf_offsetget || func == access->zf_offsetset ||
                                  func == access->zf_offsetexists || func == access->zf_offsetunset)) {
        const zend_object_handlers *handlers = object->handlers;
        *held = instanceof_function(ce, spl_ce_SplObjectStorage) ||
                (handlers->read_dimension == zend_std_read_dimension &&
                 handlers->write_dimension == zend_std_write_dimension &&
                 handlers->has_dimension == zend_std_has_dimension &&
                 handlers->unset_dimension == zend_std_unset_dimension);
        *offset_held = *held != 0;
    } else if (opcode == ZEND_COUNT) {
        *held = object->handlers->count_elements == NULL;
    } else if (iteration != NULL && func == iteration->zf_new_iterator) {
        *held = 0;
    } else if ((opcode == ZEND_FE_RESET_R || opcode == ZEND_FE_RESET_RW) && iteration != NULL &&
               (func == iteration->zf_rewind || func == iteration->zf_valid)) {
        *held = 1;
    } else {
        return false;
    }
    *held += oxphp_opcode_holds_object(opcode);
    return true;
}

/* `name` is what a variable of the application's holds by now, not always a property's name. */
static void oxphp_lower_guard_named(const zend_array *guards, const zval *name, uint32_t guard) {
    ZVAL_DEREF(name);
    const uintptr_t marks =
        Z_TYPE_P(name) == IS_STRING ? (uintptr_t) zend_hash_find_ptr(guards, Z_STR_P(name)) : 0;
    if (marks != 0) {
        *(uint32_t *) (marks & ~(uintptr_t) 1) &= ~guard; /* the low bit is a flag of the table's own */
    }
}

/* While __get() runs for a property, the engine has the property marked, for __get()
 * to reach it and not itself, and so with the other three; under empty(), __get() runs
 * with the mark of __isset() up too. Left standing on an object the worker keeps,
 * the mark would have the method passed by for that property from then on.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_object_handlers.c
 *       zend_get_property_guard(), zend_get_guard_value(), zend_std_has_property() */
static void oxphp_lower_property_guard(const zend_execute_data *ex) {
    if (!oxphp_frame_is_method_called_from_c(ex)) {
        return;
    }
    zend_object *object = Z_OBJ(ex->This);
    const zend_class_entry *ce = object->ce;
    const uint32_t guard = ex->func == ce->__get     ? ZEND_GUARD_PROPERTY_GET | ZEND_GUARD_PROPERTY_ISSET
                           : ex->func == ce->__set   ? ZEND_GUARD_PROPERTY_SET
                           : ex->func == ce->__isset ? ZEND_GUARD_PROPERTY_ISSET
                           : ex->func == ce->__unset ? ZEND_GUARD_PROPERTY_UNSET
                                                     : 0;
    if (guard == 0 || !(ce->ce_flags & ZEND_ACC_USE_GUARDS)) {
        return;
    }
    zval *guards = object->properties_table + ce->default_properties_count;
    if (Z_TYPE_P(guards) == IS_STRING) { /* one property is marked, and no other */
        Z_GUARD_P(guards) &= ~guard;
    } else if (Z_TYPE_P(guards) == IS_ARRAY) {
        oxphp_lower_guard_named(Z_ARRVAL_P(guards), ZEND_CALL_ARG(ex, 1), guard);
        /* The method can have assigned to that argument. The opcode it runs for names the
         * property as its second operand. */
        const zend_op_array *code = oxphp_frame_code(ex->prev_execute_data);
        const zend_op *opline = ex->prev_execute_data != NULL ? ex->prev_execute_data->opline : NULL;
        if (code == NULL || opline < code->opcodes || opline >= code->opcodes + code->last) {
            return;
        }
        if (opline->op2_type == IS_CONST) {
            oxphp_lower_guard_named(Z_ARRVAL_P(guards), RT_CONSTANT(opline, opline->op2), guard);
        } else if (opline->op2_type != IS_UNUSED) {
            oxphp_lower_guard_named(Z_ARRVAL_P(guards), ZEND_CALL_VAR(ex->prev_execute_data, opline->op2.var),
                                    guard);
        }
    }
}

/* json_encode(), var_dump(), a comparison and others mark each array and object before
 * they go into it, to tell one that holds itself. Left standing by a fatal in the code
 * they call from there, the marks have a value the worker keeps pass for recursive from
 * then on. A walk of another request over the same value puts its marks back as it comes
 * by again.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_types.h GC_PROTECT_RECURSION(),
 *       ZEND_GUARD_OR_GC_PROTECT_RECURSION(); Zend/zend_object_handlers.c
 *       zend_get_recursion_guard() */
#define OXPHP_RECURSION_MARKS (ZEND_GUARD_RECURSION_DEBUG | ZEND_GUARD_RECURSION_EXPORT | ZEND_GUARD_RECURSION_JSON)

static HashTable *oxphp_array_of(zval *value) {
    if (Z_TYPE_P(value) == IS_INDIRECT) {
        value = Z_INDIRECT_P(value);
    }
    ZVAL_DEREF(value);
    return Z_TYPE_P(value) == IS_ARRAY ? Z_ARRVAL_P(value) : NULL;
}

/* ArrayObject is gone into by its array, of which and the object only one is marked, and
 * two SplObjectStorage are compared by the tables inside them; both stand at the start of
 * what the object is part of. What else of PHP's own holds values is marked itself.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/spl/spl_array.c spl_array_object,
 *       spl_array_get_properties_for(), spl_array_compare_objects(); ext/spl/spl_observer.c
 *       spl_SplObjectStorage, spl_object_storage_compare_objects() */
static HashTable *oxphp_object_table(zend_object *object) {
    void *whole = (char *) object - object->handlers->offset;
    if (instanceof_function(object->ce, spl_ce_SplObjectStorage)) {
        return whole;
    }
    return instanceof_function(object->ce, spl_ce_ArrayObject) || instanceof_function(object->ce, spl_ce_ArrayIterator)
        ? oxphp_array_of(whole) : NULL;
}

/* The table or an array in it. */
static bool oxphp_table_is_marked(HashTable *table) {
    if (table == NULL || GC_IS_RECURSIVE(table)) {
        return table != NULL;
    }
    zval *element;
    ZEND_HASH_FOREACH_VAL(table, element) {
        const HashTable *array = oxphp_array_of(element);
        if (array != NULL && GC_IS_RECURSIVE(array)) {
            return true;
        }
    } ZEND_HASH_FOREACH_END();
    return false;
}

/* The object or an array it holds. array_walk() marks those alone, and has the table of
 * properties built for it. */
static bool oxphp_object_is_marked(zend_object *object) {
    const uint32_t *guard = zend_get_recursion_guard(object);
    return GC_IS_RECURSIVE(object) || (guard != NULL && (*guard & OXPHP_RECURSION_MARKS)) ||
        oxphp_table_is_marked(oxphp_object_table(object)) || oxphp_table_is_marked(object->properties);
}

/* One that threads can share is never marked, holds none that is, and is not written to. */
static void oxphp_note_table(HashTable *tables, HashTable *table) {
    if (table != NULL && !(GC_FLAGS(table) & GC_IMMUTABLE)) {
        zend_hash_index_add_ptr(tables, (zend_ulong) (uintptr_t) table >> 3, table);
    }
}

static void oxphp_note_statics(HashTable *tables, HashTable *functions) {
    zend_function *function;
    ZEND_HASH_MAP_FOREACH_PTR(functions, function) {
        if (function->type == ZEND_USER_FUNCTION && ZEND_MAP_PTR(function->op_array.static_variables_ptr)) {
            oxphp_note_table(tables, ZEND_MAP_PTR_GET(function->op_array.static_variables_ptr));
        }
    } ZEND_HASH_FOREACH_END();
}

/* What an object holds past its properties is told by the collector's handler. Not asked
 * of a generator or a Fiber, which can be one the fatal has left half released, nor of
 * ArrayObject, which would make itself a table of properties for it. */
static void oxphp_lower_object_marks(zend_object *object, HashTable *tables) {
    uint32_t *guard = zend_get_recursion_guard(object);
    GC_UNPROTECT_RECURSION(object);
    if (guard != NULL) {
        *guard &= ~OXPHP_RECURSION_MARKS;
    }
    HashTable *table = oxphp_object_table(object);
    oxphp_note_table(tables, table);
    oxphp_note_table(tables, object->properties);
    for (int i = 0; i < object->ce->default_properties_count; i++) {
        oxphp_note_table(tables, oxphp_array_of(&object->properties_table[i]));
    }
    const bool is_array = table != NULL && table != (void *) ((char *) object - object->handlers->offset);
    if (!is_array && object->handlers->get_gc != zend_std_get_gc && object->ce != zend_ce_generator &&
        object->ce != zend_ce_fiber) {
        zval *held;
        int count;
        table = object->handlers->get_gc(object, &held, &count);
        for (int i = 0; i < count; i++) {
            oxphp_note_table(tables, oxphp_array_of(&held[i]));
        }
        oxphp_note_table(tables, table);
    }
}

/* Every mark there is. Where one stands, others can be on what nothing leads to from it:
 * the array jsonSerialize() returned is gone with the call, and can be part of one kept in
 * a static variable. */
static void oxphp_lower_every_mark(zval *value) {
    /* Grows as it is gone through. Not from the request's memory, which can be used up. */
    HashTable *const tables = pemalloc(sizeof(HashTable), true);
    zend_hash_init(tables, 64, NULL, NULL, true);
    volatile bool bailed_out = false;
    zend_try {
        oxphp_note_table(tables, oxphp_array_of(value));
        for (uint32_t i = 1; i < EG(objects_store).top; i++) {
            zend_object *object = EG(objects_store).object_buckets[i];
            if (IS_OBJ_VALID(object) && !(OBJ_FLAGS(object) & IS_OBJ_FREE_CALLED)) {
                oxphp_lower_object_marks(object, tables);
            }
        }
        oxphp_note_table(tables, &EG(symbol_table));
        oxphp_note_statics(tables, CG(function_table));
        zend_class_entry *ce;
        ZEND_HASH_MAP_FOREACH_PTR(CG(class_table), ce) {
            zval *statics = ce->default_static_members_count > 0 ? CE_STATIC_MEMBERS(ce) : NULL;
            for (int i = 0; statics != NULL && i < ce->default_static_members_count; i++) {
                oxphp_note_table(tables, oxphp_array_of(&statics[i]));
            }
            if (ce->type == ZEND_USER_CLASS) {
                oxphp_note_statics(tables, &ce->function_table);
            }
        } ZEND_HASH_FOREACH_END();
        for (uint32_t i = 0; i < tables->nNumUsed; i++) {
            HashTable *table = Z_PTR(tables->arData[i].val);
            GC_UNPROTECT_RECURSION(table);
            zval *element;
            ZEND_HASH_FOREACH_VAL(table, element) {
                oxphp_note_table(tables, oxphp_array_of(element));
            } ZEND_HASH_FOREACH_END();
        }
    } zend_catch {
        bailed_out = true;
    } zend_end_try();
    zend_hash_destroy(tables);
    pefree(tables, true);
    if (bailed_out) {
        zend_bailout();
    }
}

/* From what a walk started with or had come to.
 * `through`: an array whose elements are compared, or that is gone over by a callback, has
 * no mark itself. */
static void oxphp_lower_recursion_marks(zval *value, bool through) {
    if (Z_TYPE_P(value) == IS_INDIRECT) {
        value = Z_INDIRECT_P(value);
    }
    ZVAL_DEREF(value);
    bool marked = false;
    if (Z_TYPE_P(value) == IS_OBJECT) {
        marked = !(OBJ_FLAGS(Z_OBJ_P(value)) & IS_OBJ_FREE_CALLED) && oxphp_object_is_marked(Z_OBJ_P(value));
    } else if (Z_TYPE_P(value) == IS_ARRAY) {
        marked = GC_IS_RECURSIVE(Z_ARRVAL_P(value)) || (through && oxphp_table_is_marked(Z_ARRVAL_P(value)));
        zval *element;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(value), element) {
            if (marked || !through) {
                break;
            }
            ZVAL_DEREF(element);
            marked = Z_TYPE_P(element) == IS_OBJECT && oxphp_object_is_marked(Z_OBJ_P(element));
        } ZEND_HASH_FOREACH_END();
    }
    if (marked) {
        oxphp_lower_every_mark(value);
    }
}

/* False once the opcode has given the operand up, and with it those before it. */
static bool oxphp_lower_operand_marks(const zend_execute_data *ex, uint8_t type, znode_op operand) {
    if (type & (IS_CV | IS_VAR | IS_TMP_VAR)) {
        zval *value = ZEND_CALL_VAR(ex, operand.var);
        if (oxphp_given_up(value)) {
            return false;
        }
        oxphp_lower_recursion_marks(value, false);
    }
    return true;
}

/* The same for a function called without a frame. Its opcode looks for an interrupt, the
 * time limit's among them, once it has given its operands up, and the slot of a temporary
 * goes on naming what is gone: an object there has to be among those of the request, and
 * an array cannot be told.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_FRAMELESS_ICALL_2 */
static void oxphp_lower_frameless_marks(const zend_execute_data *ex, uint8_t type, znode_op operand) {
    if (!(type & (IS_CV | IS_VAR | IS_TMP_VAR))) {
        return;
    }
    zval *value = ZEND_CALL_VAR(ex, operand.var);
    bool stands = type == IS_CV;
    if (!stands && Z_TYPE_P(value) == IS_OBJECT) {
        for (uint32_t i = 1; !stands && i < EG(objects_store).top; i++) {
            stands = EG(objects_store).object_buckets[i] == Z_OBJ_P(value);
        }
    }
    if (stands) {
        oxphp_lower_recursion_marks(value, false);
    }
}

/* The marks left behind from the frame down: from what a function was given, with a frame
 * of its own or without one, or from the operands of a comparison, and on the object a
 * method was called for, which what is walked need not hold. An opcode gives its operands
 * up in their order. A comparison marks the left one of its two, which of the functions
 * called without a frame is the first argument to in_array(), min() and max(), and the
 * first or the third to clamp().
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h ZEND_IS_EQUAL;
 *       Zend/zend_object_handlers.c zend_std_compare_objects(); Zend/zend_hash.c
 *       zend_hash_compare() */
static void oxphp_lower_walk_marks(const zend_execute_data *ex, oxphp_frame_kind kind) {
    if (kind == OXPHP_FRAME_INTERNAL) {
        for (uint32_t i = 1; i <= ZEND_CALL_NUM_ARGS(ex); i++) {
            oxphp_lower_recursion_marks(ZEND_CALL_ARG(ex, i), true);
        }
        return;
    }
    if (kind == OXPHP_FRAME_FUNCTION && oxphp_frame_is_method_called_from_c(ex)) {
        zval object;
        ZVAL_OBJ(&object, Z_OBJ(ex->This));
        oxphp_lower_recursion_marks(&object, false);
    }
    if (kind != OXPHP_FRAME_FUNCTION && kind != OXPHP_FRAME_INCLUDE) {
        return;
    }
    const zend_op *opline = ex->opline;
    const zend_op_array *op_array = &ex->func->op_array;
    if (opline < op_array->opcodes || opline >= op_array->opcodes + op_array->last) {
        return;
    }
    switch (opline->opcode) {
        case ZEND_FRAMELESS_ICALL_3:
            oxphp_lower_frameless_marks(ex, (opline + 1)->op1_type, (opline + 1)->op1);
            ZEND_FALLTHROUGH;
        case ZEND_FRAMELESS_ICALL_2:
            oxphp_lower_frameless_marks(ex, opline->op1_type, opline->op1);
            return;
        case ZEND_IS_EQUAL:
        case ZEND_IS_NOT_EQUAL:
        case ZEND_IS_SMALLER:
        case ZEND_IS_SMALLER_OR_EQUAL:
        case ZEND_SPACESHIP:
        case ZEND_CASE:
            break;
        default:
            return;
    }
    if (oxphp_lower_operand_marks(ex, opline->op2_type, opline->op2)) {
        oxphp_lower_operand_marks(ex, opline->op1_type, opline->op1);
    }
}

/* SplHeap and SplPriorityQueue put an element in its place by moving others one by one,
 * and call compare() with one of them in two places and one in none. A heap released then,
 * as the one of a request that ends on a fatal in there is, frees the first twice. So
 * where the class has a compare() of its own, the heap gets the function below for the
 * engine's, which ahead of each call puts the element on the move where it would stay: the
 * heap then has each once, the collector included in those it tells so. The engine goes on
 * to write over that place.
 * Nothing of the kind is done for a heap PHP compares by itself, where it would cost more
 * than the comparison: see oxphp_empty_locked_heaps().
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/spl/spl_heap.c spl_ptr_heap, spl_heap_object,
 *       spl_ptr_heap_insert(), spl_ptr_heap_delete_top(), spl_ptr_heap_cmp_cb_helper() and
 *       its callers, spl_heap_object_new_ex() */
typedef struct {
    zval *elements;
    void (*ctor)(void *);
    void (*dtor)(void *);
    int (*cmp)(void *, void *, zval *);
#if PHP_VERSION_ID >= 80500
    size_t count;
#else
    int count;
#endif
    int flags;
    size_t max_size;
    size_t elem_size;
} oxphp_heap;

typedef struct { /* up to what is of use here */
    oxphp_heap *heap;
    int flags;
    zend_function *compare; /* NULL where the class has none of its own */
} oxphp_heap_object;

#define OXPHP_HEAP_CORRUPTED 0x1
#define OXPHP_HEAP_LOCKED 0x2
#define OXPHP_HEAP_HAS_ONE_MORE 0x40000000 /* ours: than its count says */

static zend_object *(*oxphp_next_heap_create)(zend_class_entry *) = NULL;

static oxphp_heap_object *oxphp_heap_object_of(const zend_object *object) {
    return (oxphp_heap_object *) ((char *) object - object->handlers->offset);
}

static int oxphp_heap_compare(void *x, void *y, zval *object) {
    if (EG(exception)) {
        return 0;
    }
    const oxphp_heap_object *of = oxphp_heap_object_of(Z_OBJ_P(object));
    oxphp_heap *heap = of->heap;
    const size_t size = heap->elem_size;
    const uint32_t wide = size / sizeof(zval) - 1; /* a queue's element is a value and its priority */
    const size_t offset_y = (uintptr_t) y - (uintptr_t) heap->elements;
    const bool inserted = offset_y >= heap->max_size * size;
    if (inserted) { /* x is the parent of the free place, which is on the way up from the end */
        const size_t parent = ((zval *) x - heap->elements) >> wide;
        size_t place = heap->count;
        while ((place - 1) / 2 != parent) {
            place = (place - 1) / 2;
        }
        memcpy(heap->elements + (place << wide), y, size);
        heap->flags |= OXPHP_HEAP_HAS_ONE_MORE;
    } else { /* y is a child of the free place, and the last element, past the end by now, is to go there */
        const size_t place = ((offset_y / sizeof(zval) >> wide) - 1) / 2;
        memcpy(heap->elements + (place << wide), heap->elements + ((size_t) heap->count << wide), size);
    }
    zval result;
    zend_long order = 0;
    zend_call_known_instance_method_with_2_params(of->compare, Z_OBJ_P(object), &result, (zval *) x + wide,
                                                  (zval *) y + wide);
    if (EXPECTED(!EG(exception))) {
        order = zval_get_long(&result);
        zval_ptr_dtor(&result);
    }
    heap->flags &= ~OXPHP_HEAP_HAS_ONE_MORE;
    return ZEND_NORMALIZE_BOOL(order);
}

static zend_object *oxphp_heap_create(zend_class_entry *ce) {
    zend_object *object = oxphp_next_heap_create(ce);
    const oxphp_heap_object *of = oxphp_heap_object_of(object);
    /* A worker's boot has no scheduler yet, and what it makes the requests use. */
    if (of->compare != NULL && (oxphp_schedulers_on_thread != 0 || oxphp_bridge_is_worker_mode())) {
        of->heap->cmp = oxphp_heap_compare;
    }
    return object;
}

/* Unlocked, and marked as the engine marks one whose compare() threw. */
static void oxphp_settle_heap(const oxphp_heap_object *of) {
    if (of->heap->flags & OXPHP_HEAP_LOCKED) {
        of->heap->count += (of->heap->flags & OXPHP_HEAP_HAS_ONE_MORE) != 0;
        of->heap->flags = OXPHP_HEAP_CORRUPTED;
    }
}

/* The heaps that PHP was comparing in by itself, which calls code of an element or an
 * error handler. Which element is there twice is not known, so they are emptied, and what
 * they held stays allocated. No frame tells them: a heap is gone over by more than its own
 * methods. One that another request waits in is emptied too. */
static void oxphp_empty_locked_heaps(void) {
    for (uint32_t i = 1; i < EG(objects_store).top; i++) {
        const zend_object *object = EG(objects_store).object_buckets[i];
        if (IS_OBJ_VALID(object) && object->ce->create_object == oxphp_heap_create &&
            !(OBJ_FLAGS(object) & IS_OBJ_FREE_CALLED)) {
            const oxphp_heap_object *of = oxphp_heap_object_of(object);
            if (of->compare == NULL && (of->heap->flags & OXPHP_HEAP_LOCKED)) {
                of->heap->count = 0;
                of->heap->flags = OXPHP_HEAP_CORRUPTED;
            }
        }
    }
}

/* ArrayObject and ArrayIterator are sorted by the function of the method's name. They
 * refuse to be written to for as long, and a C local has a reference to their array, through
 * the one the function gets as its argument.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/spl/spl_array.c spl_array_object,
 *       spl_array_method() */
typedef struct { /* up to what is of use here */
    zval array;
    HashTable *sentinel_array;
    uint32_t ht_iter;
    int ar_flags;
    unsigned char sorts;
} oxphp_array_object;

#if PHP_VERSION_ID >= 80600
/* The object zend_call_function() holds a reference to for the length of the call it
 * made: the call's This, which the frame itself has no reference to. Every call made
 * from C goes through it.
 * SYNC: php-src 8.6.1 Zend/zend_execute_API.c zend_call_function() */
static zend_object *oxphp_frame_pinned_object(const zend_execute_data *ex) {
    const uint32_t info = ZEND_CALL_INFO(ex) & (ZEND_CALL_HAS_THIS | ZEND_CALL_CODE | ZEND_CALL_GENERATOR);
    return info == ZEND_CALL_HAS_THIS && oxphp_frame_called_from_c(ex) ? Z_OBJ(ex->This) : NULL;
}
#endif

static oxphp_frame_kind oxphp_frame_kind_of(zend_execute_data *ex) {
    if (ex->func == NULL || oxphp_frame_is_attribute(ex)) {
        return OXPHP_FRAME_NOTHING;
    }
    const uint32_t info = ZEND_CALL_INFO(ex);
    if (info & ZEND_CALL_CODE) {
        return oxphp_frame_is_script(ex) ? OXPHP_FRAME_SCRIPT : OXPHP_FRAME_INCLUDE;
    }
    if (oxphp_frame_evaluating_defaults(ex, ex->prev_execute_data)) {
        /* Never entered: only its arguments are set up, and its variables,
         * temporaries and open calls are whatever the stack held there. What else it
         * owns goes with the frame that was making it; one zend_call_function() was
         * making owns nothing else, since it takes the closure only once the defaults
         * are in, and This is never the frame's. */
        return OXPHP_FRAME_CALL;
    }
    if (info & ZEND_CALL_GENERATOR) {
        return oxphp_frame_generator(ex) != NULL ? OXPHP_FRAME_FUNCTION : OXPHP_FRAME_NOTHING;
    }
    if (!ZEND_USER_CODE(ex->func->type) || (ex->func->common.fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE)) {
        return OXPHP_FRAME_INTERNAL;
    }
    return OXPHP_FRAME_FUNCTION;
}

/* What one of PHP's collections was in the middle of as the frame was abandoned. */
static void oxphp_settle_collections(volatile oxphp_frame_walk *walk) {
    const zend_execute_data *ex = walk->ex;
    if (walk->kind == OXPHP_FRAME_FUNCTION && oxphp_frame_called_from_c(ex)) {
        if (oxphp_frame_is_method_called_from_c(ex) && Z_OBJCE(ex->This)->create_object == oxphp_heap_create &&
            ex->func == oxphp_heap_object_of(Z_OBJ(ex->This))->compare) {
            oxphp_settle_heap(oxphp_heap_object_of(Z_OBJ(ex->This)));
        } else if (!walk->heaps_emptied) {
            walk->heaps_emptied = true;
            oxphp_empty_locked_heaps();
        }
    }
    zend_execute_data *by = ex->prev_execute_data;
    if (walk->kind == OXPHP_FRAME_INTERNAL && by != NULL && oxphp_frame_kind_of(by) == OXPHP_FRAME_INTERNAL &&
        (by->func->common.scope == spl_ce_ArrayObject || by->func->common.scope == spl_ce_ArrayIterator) &&
        zend_string_equals(ex->func->common.function_name, by->func->common.function_name)) {
        oxphp_array_object *sorted = (oxphp_array_object *) ((char *) Z_OBJ(by->This) - Z_OBJ_HT(by->This)->offset);
        sorted->sorts--;
        Z_DELREF_P(ZEND_CALL_ARG(ex, 1)); /* the frame's own goes with its arguments */
    }
}

/* A running generator is in the chain, linked to the frame that resumed it, but its
 * frame belongs to the generator object: allocated on the heap rather than on the
 * VM stack, and released by zend_generator_close(). So it is taken off the generator
 * first, as the close does, or every variable it holds is given up twice.
 *
 * Leaving it to the close is not the alternative it looks like: the close frees the
 * variables and stops only while the engine's unclean-shutdown flag is up, and this
 * worker has to lower that flag to serve anything else. A generator released after
 * that — one a script left in a registry, say — would be closed as if nothing had
 * happened, and the rest of that close walks the frames the interrupted call had
 * half pushed, which the rewind has since given back to the allocator. */
static void oxphp_detach_generator(volatile oxphp_frame_walk *walk) {
    zend_generator *generator = oxphp_frame_generator(walk->ex);
    if (generator == NULL) {
        return;
    }
    /* The calls it had begun when it last yielded go back on the VM stack as it is
     * resumed, but only after what it yields from has been asked for a value. Tried
     * once: that can open a page, and run out of memory doing it. */
    if (UNEXPECTED(generator->frozen_call_stack != NULL) && !walk->moved) {
        walk->moved = true;
        zend_generator_restore_call_stack(generator);
    }
    /* An exception thrown into it gives up what it reads from first, and takes that off
     * it only after. */
    if (oxphp_given_up(&generator->values)) {
        ZVAL_UNDEF(&generator->values);
    }
    generator->execute_data = NULL;
    generator->flags &= ~(ZEND_GENERATOR_CURRENTLY_RUNNING | ZEND_GENERATOR_IN_FIBER);
}

/* Whether the frame, of an include, is of a file that did not get to its end for one that
 * did not load: the one it was loading itself, or one that a class of its own needs.
 * With no frame above it, or that of the error handler, the include failed itself. */
static bool oxphp_frame_did_not_load(const volatile oxphp_frame_walk *walk) {
    const zend_execute_data *ex = walk->ex;
    const zend_op_array *op_array = &ex->func->op_array;
    return oxphp_declared_class(ex) != NULL ||
           (ex->opline >= op_array->opcodes && ex->opline < op_array->opcodes + op_array->last &&
            ex->opline->opcode == ZEND_INCLUDE_OR_EVAL &&
            (walk->above == NULL || walk->warned || walk->above_unloaded));
}

/* A class declared in a function, whose file has loaded: put back as it was, for the
 * function to declare it again. The engine would go on with the half it finds, taking the
 * parent it has for the name of one, and read and write where it must not.
 *
 * A name it has already taken is given back only where user code was running, an
 * autoloader: the opcode fails by itself on a name that is in use too, which can be that of
 * the same class in a request that waits in one.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_compile.c zend_bind_class_in_slot();
 *       Zend/zend_inheritance.c zend_do_link_class() */
static void oxphp_put_class_back(const volatile oxphp_frame_walk *walk) {
    const zend_execute_data *ex = walk->ex;
    const zval *declared = oxphp_declared_class(ex);
    const bool called = walk->above != NULL;
    const bool named = declared != NULL && ex->opline->opcode != ZEND_DECLARE_ANON_CLASS;
    if (declared == NULL || (named && !called)) {
        return;
    }
    zval *entry = zend_hash_find(CG(class_table), Z_STR_P(declared));
    if (entry == NULL) {
        return;
    }
    zend_class_entry *ce = Z_CE_P(entry);
    if (ce->ce_flags & ZEND_ACC_LINKED) { /* by another request, while this one was in its autoloader */
        return;
    }
    const uint32_t begun = ZEND_ACC_RESOLVED_PARENT | ZEND_ACC_RESOLVED_INTERFACES | ZEND_ACC_NEARLY_LINKED;
    if (!(ce->ce_flags & ZEND_ACC_IMMUTABLE) && !(called && !(ce->ce_flags & begun))) {
        zend_class_entry *whole = oxphp_class_linked_from(ce);
        if (whole == NULL) {
            /* Nobody has it as it was: compiled for this worker alone, or linked to a class
             * that is, for which the inheritance cache is not asked. Until the worker
             * is replaced, declaring it is an error: its name is taken, and one without a
             * name asks for a trait that is not there. */
            if (!named) {
                zend_class_name *trait = emalloc(sizeof(zend_class_name));
                trait->name = ZSTR_INIT_LITERAL("OxPHP\\ClassLeftHalfBuiltByAFatal", 0);
                trait->lc_name = ZSTR_INIT_LITERAL("oxphp\\classlefthalfbuiltbyafatal", 0);
                ce->trait_names = trait;
                ce->num_traits = 1;
                if (ce->ce_flags & ZEND_ACC_RESOLVED_PARENT) {
                    ce->parent = NULL;
                }
            }
            oxphp_log_server("oxphp: a fatal left a class half built that cannot be built again — this "
                             "worker is retiring and the pool will replace it");
            oxphp_bridge_schedule_exit();
            return;
        }
        Z_CE_P(entry) = whole;
    }
    if (named) {
        zend_hash_set_bucket_key(CG(class_table), (Bucket *) entry, Z_STR_P(declared + 1));
    }
}

/* Give back what one frame held, and move the walk below it. The move comes before
 * the last release: a closure can free the function the rest is read through. */
static void oxphp_release_frame(volatile oxphp_frame_walk *walk) {
    zend_execute_data *ex = walk->ex;
    if (walk->kind == OXPHP_FRAME_UNREAD) {
        walk->kind = oxphp_frame_kind_of(ex);
        if (walk->kind == OXPHP_FRAME_FUNCTION || walk->kind == OXPHP_FRAME_INTERNAL) {
            oxphp_lower_property_guard(ex); /* while the frame has its arguments */
        }
        oxphp_lower_walk_marks(ex, walk->kind);
        oxphp_settle_collections(walk);
        if (walk->kind == OXPHP_FRAME_INCLUDE && oxphp_frame_did_not_load(walk)) {
            walk->unloaded = true;
            const zend_op_array *file = &ex->func->op_array;
            if (oxphp_code_slot >= 0) {
                oxphp_unload(file->filename, (uintptr_t) file->reserved[oxphp_code_slot]);
            }
        } else if (walk->kind == OXPHP_FRAME_FUNCTION) {
            oxphp_put_class_back(walk);
        }
    }
    const oxphp_frame_kind kind = walk->kind;
    const uint32_t info = ZEND_CALL_INFO(ex);
    const bool generator = (info & ZEND_CALL_GENERATOR) != 0;
    zend_object *owner = NULL;
    uint32_t owned = 1; /* how many references to the owner there are to give back */
    const zend_object *served = NULL;
    bool offset_held = false;
    zend_function *trampoline = NULL;
    zend_op_array *code = NULL;

    switch (kind) {
        case OXPHP_FRAME_UNREAD:
        case OXPHP_FRAME_NOTHING:
            break;

        case OXPHP_FRAME_CALL:
            oxphp_release_args(ex);
            oxphp_release_named_args(ex);
            break;

        case OXPHP_FRAME_INTERNAL:
            if (ex->func->common.scope == spl_ce_SplFileObject && (ex->func->common.fn_flags & ZEND_ACC_CTOR)) {
                oxphp_forget_borrowed_path(&ex->This);
            }
            oxphp_release_args(ex);
            oxphp_release_named_args(ex);
            if (ex->func->common.fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE) {
                trampoline = ex->func;
            }
            if (!ZEND_USER_CODE(ex->func->type)) {
                oxphp_release_internal_result(ex, ex->prev_execute_data);
                if (ex->func->common.scope == spl_ce_SplFileInfo) {
                    oxphp_own_borrowed_paths(Z_OBJ(ex->This));
                }
            }
            break;

        case OXPHP_FRAME_SCRIPT: {
            oxphp_detach_script(walk->stack, ex);
            zend_execute_data *user = ex->prev_execute_data;
            while (user != NULL && oxphp_frame_code(user) == NULL) {
                user = user->prev_execute_data;
            }
            oxphp_reattach_symbol_table(user, ex->symbol_table);
            break;
        }

        case OXPHP_FRAME_INCLUDE: {
            /* A fatal in the destructor of a static variable, as the engine was
             * leaving this frame, finds the symbol table detached and the static
             * one still on its slot, half destroyed: zend_array_destroy() makes
             * it GC_NULL before it runs any destructor. That table is left to
             * leak, and only taken off the slot.
             * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_def.h
             *       zend_leave_helper; Zend/zend_hash.c zend_array_destroy() */
            code = &ex->func->op_array;
            const zend_array *static_vars = ZEND_MAP_PTR(code->static_variables_ptr)
                                                ? ZEND_MAP_PTR_GET(code->static_variables_ptr)
                                                : NULL;
            const bool leaving = static_vars != NULL && GC_TYPE(static_vars) != IS_ARRAY;
            oxphp_release_in_flight(walk, leaving);
            if (!walk->moved) {
                walk->moved = true;
                if (leaving) {
                    ZEND_MAP_PTR_SET(code->static_variables_ptr, NULL);
                }
                oxphp_hand_symbol_table_down(ex, leaving);
            }
            oxphp_destroy_static_vars(code);
            break;
        }

        case OXPHP_FRAME_FUNCTION: {
            const zend_op_array *op_array = &ex->func->op_array;
            if (generator) {
                oxphp_detach_generator(walk);
            }
            oxphp_release_in_flight(walk, false);
            oxphp_release_symbol_table(ex);
            oxphp_release_values(ZEND_CALL_VAR_NUM(ex, 0), op_array->last_var);
            oxphp_release_named_args(ex);
            /* Arguments past the ones the function declares are not variables;
             * func_get_args() is what reads them. */
            if (info & ZEND_CALL_FREE_EXTRA_ARGS) {
                oxphp_release_values(ZEND_CALL_VAR_NUM(ex, op_array->last_var + op_array->T),
                                     ZEND_CALL_NUM_ARGS(ex) - op_array->num_args);
            }
            break;
        }
    }

    /* The one reference a frame holds on what it runs, or C code holds for it: to the
     * object or to the closure, never to both (zend_vm_def.h, zend_leave_helper). The closure of a
     * generator function is not the frame's: zend_generator_free_storage() gives it
     * back through generator->func. */
    if (kind == OXPHP_FRAME_FUNCTION || kind == OXPHP_FRAME_INTERNAL) {
        if (info & ZEND_CALL_RELEASE_THIS) {
            owner = Z_OBJ(ex->This);
        } else if ((info & ZEND_CALL_CLOSURE) && !generator) {
            owner = ZEND_CLOSURE_OBJECT(ex->func);
        } else if (oxphp_frame_constructs_constant(ex)) {
            owner = Z_OBJ(ex->This);
            zend_object_store_ctor_failed(owner);
        } else if (oxphp_frame_serves_operand(ex, &owned, &offset_held)) {
            owner = Z_OBJ(ex->This);
            served = owner;
        }
    }
#if PHP_VERSION_ID >= 80600
    zend_object *pinned = kind == OXPHP_FRAME_FUNCTION || kind == OXPHP_FRAME_INTERNAL || kind == OXPHP_FRAME_CALL
                              ? oxphp_frame_pinned_object(ex)
                              : NULL;
#endif

    /* An error handler is called with four arguments. So is a stream filter, as what the
     * opcode called returns with the stream in a variable: a handler, once the error is
     * raised, or a function, whose call is no longer open. A generator is resumed to be
     * destroyed from every opcode that can leave an argument in doubt or ends a string. */
    const bool from_c = kind != OXPHP_FRAME_SCRIPT && ex->func != NULL && oxphp_frame_called_from_c(ex);
    walk->warned = from_c && !generator && ZEND_CALL_NUM_ARGS(ex) == 4;
    walk->destroyed = generator || (from_c && ex->func->common.scope != NULL &&
                                    ex->func == ex->func->common.scope->destructor);
    walk->served = served;
    walk->offset_held = offset_held;
    walk->above_unloaded = walk->unloaded;
    walk->unloaded = false;
    walk->above = ex;
    walk->ex = ex->prev_execute_data;
    walk->kind = OXPHP_FRAME_UNREAD;
    walk->opened = false;
    walk->left = false;
    walk->moved = false;
    walk->range = 0;
    walk->tries = 0;

    if (kind == OXPHP_FRAME_FUNCTION && generator) {
        efree(ex);
    }
    if (trampoline != NULL) {
        oxphp_free_trampoline(trampoline);
    }
    if (code != NULL) {
        destroy_op_array(code);
        efree_size(code, sizeof(zend_op_array));
    }
#if PHP_VERSION_ID >= 80600
    /* Ahead of the owner, a closure that can be what holds the object. */
    if (pinned != NULL) {
        OBJ_RELEASE(pinned);
    }
#endif
    for (; owner != NULL && owned > 0; owned--) {
        OBJ_RELEASE(owner);
    }
}

/* A generator let go of while it waits at a yield, by a recovery or by the unwinding
 * the engine ends a request with when its memory has run out. Until the recovery ends
 * the unclean-shutdown flag is up, and under it zend_generator_close() leaves
 * the generator's frame allocated, with the subjects of its loops and the arguments
 * of the calls it had begun. After a fatal the engine calls no destructor either,
 * and only that lets go of what this one yields from. PHP has both go with the
 * request's heap. One whose chain is marked as running is left alone: the frame
 * that runs is in the chain the walk follows, or in a fiber's.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_generators.c zend_generator_close(),
 *       zend_generator_dtor_storage(), zend_generator_free_storage() */
static const zend_object_handlers *oxphp_next_generator_handlers = NULL;
static zend_object_handlers oxphp_generator_handlers;

static void oxphp_release_waiting_generator(zend_generator *generator) {
    zend_execute_data *ex = generator->execute_data;
    if (ex == NULL || (zend_generator_get_current(generator)->flags & ZEND_GENERATOR_CURRENTLY_RUNNING)) {
        return;
    }
    ex->prev_execute_data = NULL; /* names the frame that last resumed it */
    /* User code can be what lets go of it, and goes on: the calls put back on the
     * stack for the release come off again, with a page they opened. */
    zend_vm_stack stack = EG(vm_stack);
    oxphp_frame_walk walk = {.ex = ex, .stack = stack};
    zval *top = EG(vm_stack_top);
    zval *end = EG(vm_stack_end);
    oxphp_release_frame(&walk);
    oxphp_vm_stack_return_to(stack, top, end);
}

/* Not while the collector runs, which user code called from a recovery can start: it
 * frees what is in a cycle in any order, a generator ahead of those linked to it,
 * and the engine's own free follows no link. */
static bool oxphp_generators_need_release(void) {
    return (oxphp_recovery_depth != 0 || (oxphp_schedulers_on_thread != 0 && oxphp_engine_reported_oom())) &&
           !oxphp_gc_is_running();
}

static void oxphp_generator_dtor_obj(zend_object *object) {
    if (UNEXPECTED(CG(unclean_shutdown)) && oxphp_generators_need_release()) {
        oxphp_release_waiting_generator((zend_generator *) object);
    }
    oxphp_next_generator_handlers->dtor_obj(object);
}

static void oxphp_generator_free_obj(zend_object *object) {
    zend_generator *generator = (zend_generator *) object;
    if (UNEXPECTED(CG(unclean_shutdown)) && oxphp_generators_need_release()) {
        oxphp_release_waiting_generator(generator);
        if (generator->node.parent != NULL || !Z_ISUNDEF(generator->values)) {
            oxphp_next_generator_handlers->dtor_obj(object);
        }
    }
    /* Still running, it stopped in a Fiber that nothing will resume. The calls it had
     * begun are on that Fiber's VM stack, which can be gone, and the engine ending them
     * would have the top of this one put there. */
    if (UNEXPECTED(generator->execute_data != NULL && (generator->flags & ZEND_GENERATOR_CURRENTLY_RUNNING))) {
        generator->execute_data->call = NULL;
    }
    oxphp_next_generator_handlers->free_obj(object);
}

/* A Fiber let go of while it waits at a suspend, its destructor not called: that is
 * what resumes it to be unwound, and after a fatal the engine calls none. Its C stack is
 * mapped apart from the heap, so no request shutdown frees it either. The C stack goes
 * ahead of the frames, since their release can bail out and none refers to it. Only the first page
 * of the VM stack can be found from the Fiber, and few have another: what stands on one
 * is released all the same, but for the calls it had begun.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_fibers.c zend_fiber_object_destroy(),
 *       zend_fiber_object_free(), zend_fiber_execute() */
static const zend_object_handlers *oxphp_next_fiber_handlers = NULL;
static zend_object_handlers oxphp_fiber_handlers;

static void oxphp_release_waiting_fiber(zend_fiber *fiber) {
    zend_execute_data *frame = fiber->execute_data;
    const zend_execute_data *bottom = fiber->stack_bottom;
    zend_vm_stack page = (zend_vm_stack) ((zval *) bottom - ZEND_VM_STACK_HEADER_SLOTS);
    /* The collector destroys what it found in any order: the code of these frames, or an
     * object in them, can be gone already. What is not garbage then stays allocated. */
    const bool readable = oxphp_schedulers_on_thread != 0 && !oxphp_gc_is_running();
    oxphp_stack_cells *kept =
        oxphp_call_cells_slot >= 0 ? fiber->context.reserved[oxphp_call_cells_slot] : NULL;
    if (oxphp_call_cells_slot < 0) {
        oxphp_compiles_leave_fiber(&fiber->context, NULL, readable);
    } else if (kept != NULL && kept->compiler.outermost != NULL) {
        oxphp_recorded_errors_swap(&kept->recorded);
        oxphp_compiles_leave_fiber(&fiber->context, &kept->compiler, readable);
        oxphp_recorded_errors_swap(&kept->recorded);
    }
    zend_fiber_destroy_context(&fiber->context);
    fiber->context.status = ZEND_FIBER_STATUS_DEAD;
    fiber->execute_data = NULL;
    fiber->stack_bottom = NULL;

    if (readable) {
        oxphp_hold_generators(frame, bottom);
        /* As oxphp_release_waiting_generator() does, for a generator's calls. */
        zend_vm_stack stack = EG(vm_stack);
        zval *top = EG(vm_stack_top);
        zval *end = EG(vm_stack_end);
        oxphp_frame_walk walk = {.ex = frame, .stack = page};
        while (walk.ex != bottom) {
            oxphp_release_frame(&walk);
        }
        oxphp_vm_stack_return_to(stack, top, end);
    }
    efree(page);
}

static void oxphp_fiber_free_obj(zend_object *object) {
    zend_fiber *fiber = (zend_fiber *) object;
    if (UNEXPECTED(fiber->context.status == ZEND_FIBER_STATUS_SUSPENDED) && !oxphp_fiber_is_ours(fiber)) {
        oxphp_release_waiting_fiber(fiber);
    }
    oxphp_next_fiber_handlers->free_obj(object);
}

/* NULL as well for a file run with no PHP code around it. */
static zend_array *oxphp_frame_symbol_table(const zend_execute_data *ex) {
    return (ZEND_CALL_INFO(ex) & ZEND_CALL_HAS_SYMBOL_TABLE) ? ex->symbol_table : NULL;
}

/* An included file and eval()ed code run in the table of variables of the code around
 * them, and the engine's handler reports a table once for each frame that has it: the
 * collector then takes what is in there for garbage while it is in use, or never for it.
 * So the frames inside have an empty one while it looks. The outermost keeps its own: the
 * handler returns the last it came to, and the collector writes to that. Files that run
 * with no PHP code around them have no table to hide: it skips those. Nothing in there
 * bails out: the buffer it fills is all it allocates, and that is put off or ends the
 * process.
 * Returns the outermost frame that has a table, if any.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_fibers.c zend_fiber_object_gc();
 *       Zend/zend_execute.c zend_unfinished_execution_gc_ex() */
static const zend_execute_data *oxphp_hide_shared_tables(zend_execute_data *ex) {
    zend_execute_data *inner = NULL;
    for (; ex != NULL; ex = ex->prev_execute_data) {
        const zend_array *table = oxphp_frame_symbol_table(ex);
        if (table == NULL) {
            continue;
        }
        if (inner != NULL && inner->symbol_table == table) {
            inner->symbol_table = (zend_array *) &zend_empty_array;
        }
        inner = ex;
    }
    return inner;
}

static void oxphp_show_shared_tables(zend_execute_data *ex) {
    zend_execute_data *inner = NULL; /* the innermost frame of those that share the next table */
    for (; ex != NULL; ex = ex->prev_execute_data) {
        zend_array *table = oxphp_frame_symbol_table(ex);
        if (table == NULL) {
            continue;
        }
        if (inner == NULL) {
            inner = ex;
        }
        if (table != &zend_empty_array) {
            for (; inner != ex; inner = inner->prev_execute_data) {
                if (oxphp_frame_symbol_table(inner) != NULL) {
                    inner->symbol_table = table;
                }
            }
            inner = NULL;
        }
    }
}

static HashTable *oxphp_fiber_get_gc(zend_object *object, zval **table, int *num) {
    const zend_fiber *fiber = (zend_fiber *) object;
    const zend_execute_data *outermost = NULL;
    if (fiber->context.status == ZEND_FIBER_STATUS_SUSPENDED && fiber->caller == NULL) {
        outermost = oxphp_hide_shared_tables(fiber->execute_data);
    }
    HashTable *last = oxphp_next_fiber_handlers->get_gc(object, table, num);
    if (outermost != NULL) {
        oxphp_show_shared_tables(fiber->execute_data);
        /* A file run by C code with no PHP code in the Fiber below it: the table is that
         * of the code that started the Fiber.
         * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_vm_execute.h zend_execute();
         *       Zend/zend_execute_API.c zend_rebuild_symbol_table() */
        if (ZEND_CALL_KIND(outermost) == ZEND_CALL_TOP_CODE) {
            last = NULL;
        }
    }
    return last;
}

static void oxphp_fiber_dtor_obj(zend_object *object);

static void oxphp_object_handlers_minit(void) {
    if (oxphp_next_generator_handlers != NULL) {
        return;
    }
    oxphp_next_fiber_handlers = zend_ce_fiber->default_object_handlers;
    oxphp_fiber_handlers = *oxphp_next_fiber_handlers;
    oxphp_fiber_handlers.dtor_obj = oxphp_fiber_dtor_obj;
    oxphp_fiber_handlers.free_obj = oxphp_fiber_free_obj;
    oxphp_fiber_handlers.get_gc = oxphp_fiber_get_gc;
    zend_ce_fiber->default_object_handlers = &oxphp_fiber_handlers;

    oxphp_next_generator_handlers = zend_ce_generator->default_object_handlers;
    oxphp_generator_handlers = *oxphp_next_generator_handlers;
    oxphp_generator_handlers.dtor_obj = oxphp_generator_dtor_obj;
    oxphp_generator_handlers.free_obj = oxphp_generator_free_obj;
    zend_ce_generator->default_object_handlers = &oxphp_generator_handlers;

    oxphp_next_heap_create = spl_ce_SplHeap->create_object;
    spl_ce_SplHeap->create_object = oxphp_heap_create;
    spl_ce_SplMinHeap->create_object = oxphp_heap_create;
    spl_ce_SplMaxHeap->create_object = oxphp_heap_create;
    spl_ce_SplPriorityQueue->create_object = oxphp_heap_create;
}

/* The frame the bailout left this mark's context from: the one the fatal was raised in
 * when that was here, and the call that entered the fiber it was raised in when it was
 * not — handed over as the bailout left that fiber, whose own frames are in
 * oxphp_left_fibers.
 *
 * NULL unless the chain ends exactly on the frame the mark was taken from. A fatal
 * reported from another request's fiber, or a bailout nothing recorded a frame for,
 * leaves a record that has nothing to do with these frames, and freeing along it would
 * be freeing live memory. */
static zend_execute_data *oxphp_bailout_chain(const oxphp_vm_stack_mark *mark) {
    if (oxphp_bailout_frame.context != mark->context) {
        return NULL;
    }
    for (const zend_execute_data *probe = oxphp_bailout_frame.frame; probe != mark->execute_data;
         probe = probe->prev_execute_data) {
        if (probe == NULL) {
            return NULL;
        }
    }
    return oxphp_bailout_frame.frame;
}

/* Keep the chain as the bailout left it while user code runs. Asked for a value, a
 * generator is linked anew to the frame that asks: through a placeholder of its own for
 * one it yields from, so those are taken out of the chain, or by its own frame, unless
 * it is running, so each one in the chain is marked as that.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_generators.c zend_generator_resume(),
 *       zend_generator_throw_exception(), zend_generator_update_current() */
static void oxphp_hold_generators(zend_execute_data *from, const zend_execute_data *bottom) {
    for (zend_execute_data *ex = from; ex != NULL && ex != bottom; ex = ex->prev_execute_data) {
        zend_execute_data *prev = ex->prev_execute_data;
        if (prev != NULL && prev->func == NULL && Z_TYPE(prev->This) == IS_OBJECT &&
            Z_OBJCE(prev->This) == zend_ce_generator) {
            ex->prev_execute_data = prev->prev_execute_data;
        }
        zend_generator *generator = oxphp_frame_generator(ex);
        if (generator != NULL) {
            generator->flags |= ZEND_GENERATOR_CURRENTLY_RUNNING;
        }
    }
}

static bool oxphp_gc_is_running(void) {
    zend_gc_status gc_status;
    zend_gc_get_status(&gc_status);
    return gc_status.active;
}

/* The innermost frame to release, or the mark's own for none. */
static zend_execute_data *oxphp_abandoned_frames(const oxphp_vm_stack_mark *mark) {
    /* Again, for a record the user code run since has left. */
    zend_execute_data *first = oxphp_bailout_chain(mark);
    oxphp_hold_generators(first, mark->execute_data);
    oxphp_bailout_frame.context = NULL;
    oxphp_bailout_frame.frame = NULL;
    if (first == NULL) {
        return mark->execute_data;
    }

    bool through_internal = false;
    for (const zend_execute_data *ex = first; ex != mark->execute_data; ex = ex->prev_execute_data) {
        if (ex->func != NULL && oxphp_frame_code(ex) == NULL) {
            through_internal = true;
        }
    }

    /* What an internal function held in its own C locals is not on any frame and
     * cannot be given back from here: usort() sorts a copy of the array, which
     * keeps every refcounted element alive, and a call that never returns never
     * swaps it in or frees it. Nothing here can say how much that was, so the
     * serve loop is told and measures. */
    if (through_internal) {
        oxphp_recovery_pending = OXPHP_RECOVERY_THROUGH_INTERNAL;
    }
    return first;
}

/* Undo everything the interrupted call left on the VM stack.
 *
 * Only for the bailout path: a normal return has already unwound, and calling
 * this then would be a no-op at best.
 *
 * The fiber's own page is never freed — the mark always sits inside it, because
 * zend_fiber_execute allocated it before calling this loop and points
 * zf->stack_bottom into it for the lifetime of the fiber. */
static inline void oxphp_vm_stack_rewind(const oxphp_vm_stack_mark *mark) {
    oxphp_vm_stack_return_to(mark->stack, mark->top, mark->end);
    EG(current_execute_data) = mark->execute_data;
}

/* Put the collector's guard back to `protect` after a bailout raised it; false,
 * leaving it up, when the bailout interrupted a collection — see the second flag
 * in the comment below.
 *
 * Never down over a collector with no buffer of possible roots. With
 * zend.enable_gc=0 at startup the engine allocates none, and only the guard
 * keeps gc_possible_root() from writing into it once a collection has moved the
 * next free slot to the buffer's first (gc_compact(), PHP 8.4.27 / 8.5.12) — a
 * write into memory the buffer does not have, which ends the process. Keyed on
 * the buffer, not on gc_enabled(): gc_disable() at run time keeps the buffer it
 * has. */
static bool oxphp_gc_put_guard_back(bool protect) {
    zend_gc_status gc_status;
    zend_gc_get_status(&gc_status);
    if (gc_status.active) {
        return false;
    }
    gc_protect(protect || gc_status.buf_size == 0);
    return true;
}

/* The same, retiring the worker when a collection the bailout interrupted
 * keeps the guard up. */
static void oxphp_gc_unprotect_after_bailout(bool protect) {
    if (!oxphp_gc_put_guard_back(protect)) {
        oxphp_log_server("oxphp: a fatal interrupted a cycle collection — the "
                         "collector cannot be restarted in this process, so this "
                         "worker is retiring and the pool will replace it");
        oxphp_bridge_schedule_exit();
    }
}

/* Take off the thread what a fatal raised over the whole of it, where no recovery
 * does: a zend_try of PHP's own caught the fatal — the one around the close()
 * that session_destroy() calls, say — and its request goes on. Runs no PHP. */
static void oxphp_swallowed_fatal_lift(void) {
    CG(unclean_shutdown) = 0;
    oxphp_left_fibers_forget();
    oxphp_destructed_snapshot_restore();
    oxphp_output_reactivate();
#if PHP_VERSION_ID >= 80500
    oxphp_error_handler_mask_put_back();
#endif
    oxphp_gc_unprotect_after_bailout(false);
}

/* At a park after such a fatal. Left standing, its marks are taken for a request
 * the worker serves meanwhile: that one is filed as failed, and three of them in
 * a row retire the worker. The request or task takes the one its own end is
 * filed by with it. */
static void oxphp_swallowed_fatal_park(oxphp_request_fiber *fiber) {
    if (EXPECTED(!CG(unclean_shutdown))) {
        return;
    }
    fiber->php_state.unclean_shutdown = true;
    oxphp_swallowed_fatal_lift();
}

static void oxphp_swallowed_fatal_unpark(oxphp_request_fiber *fiber) {
    if (UNEXPECTED(fiber->php_state.unclean_shutdown)) {
        fiber->php_state.unclean_shutdown = false;
        CG(unclean_shutdown) = 1;
    }
}

/* The slot and the stack set_exception_handler() pushes onto belong to the
 * thread, and a worker never resets them, so what is installed is whatever the
 * last request to call set_exception_handler() left — often not the request a
 * bailout is ending. The engine hands a throw made with no frame beneath it to
 * that handler, which would run another request's code inside this one and write
 * into this one's response, and after a bailout there is no frame. So for the
 * user code run after one, both are taken off the thread and kept here, and the
 * engine finds no handler to call: it reports such a throw as uncaught.
 *
 * Only the call is held off. set_exception_handler() and the functions beside it
 * act on what is kept here while it is (oxphp_exception_handler_state()), so a
 * request that takes its handler off in a destructor still takes it off when a
 * fatal is what runs that destructor.
 * SYNC: php-src/Zend/zend_exceptions.c zend_throw_exception_internal() */
static __thread bool oxphp_exception_handler_hidden = false;
static __thread zval oxphp_hidden_exception_handler;
static __thread zend_stack oxphp_hidden_exception_handlers;

/* True if this call hid the handler, for oxphp_exception_handler_show(); false
 * where it was hidden already, by a caller that shows it when it is done. */
static bool oxphp_exception_handler_hide(void) {
    if (oxphp_exception_handler_hidden) {
        return false;
    }
    ZVAL_COPY_VALUE(&oxphp_hidden_exception_handler, &EG(user_exception_handler));
    ZVAL_UNDEF(&EG(user_exception_handler));
    oxphp_hidden_exception_handlers = EG(user_exception_handlers);
    zend_stack_init(&EG(user_exception_handlers), sizeof(zval));
    oxphp_exception_handler_hidden = true;
    return true;
}

static void oxphp_exception_handler_show(bool hid) {
    if (!hid) {
        return;
    }
    /* Only the engine's own handler call writes them otherwise, and it does not
     * run while the slot is empty. */
    ZEND_ASSERT(Z_ISUNDEF(EG(user_exception_handler)));
    ZEND_ASSERT(zend_stack_is_empty(&EG(user_exception_handlers)));
    ZVAL_COPY_VALUE(&EG(user_exception_handler), &oxphp_hidden_exception_handler);
    EG(user_exception_handlers) = oxphp_hidden_exception_handlers;
    oxphp_exception_handler_hidden = false;
}

bool oxphp_exception_handler_state(zval **slot, zend_stack **stack) {
    if (!oxphp_exception_handler_hidden) {
        return false;
    }
    *slot = &oxphp_hidden_exception_handler;
    *stack = &oxphp_hidden_exception_handlers;
    return true;
}

/* Drop an exception a step of the recovery left standing, unless it is the one
 * the recovery was entered with: that one belongs to the caller, which reads it
 * after the recovery returns. The engine refuses every call made while one is
 * pending, so carried out of here it would silently empty the rest of the
 * request's teardown. Under a guard of its own, because dropping one runs its
 * destructor — the engine's "already destructed" flag is put on the objects that
 * existed when a fatal was raised, and an exception built afterwards is not one
 * of them — and a fatal there would leave from a point where the step's own
 * guard has already been unwound. Drained rather than cleared once, because a
 * destructor that throws in its turn leaves another standing. The current fiber
 * and the call cells go back on both sides of it: the step before may have left
 * them changed, and so may the destructor (see the top of oxphp_recover()). And
 * so does the engine's note that it reported running out of memory, which the
 * user code of the step can leave as well — see oxphp_engine_reported_oom():
 * standing, it would refuse every call into user code the next step makes, the
 * onClose() of a stream filter or the stream_close() of a stream wrapper on a
 * stream the release closes, say. Forgetting it loses nothing: the error has
 * been reported by then, through the error callback.
 *
 * And drained again when a bailout out of the drain leaves one standing. A
 * fatal's report takes a pending exception out of the slot on its way, but a
 * write past the grace (see oxphp_fiber_recovery_absorbs_writes()) bails out
 * with whatever the destructor making it had thrown still there. Bounded as the
 * drain is, since every turn runs a destructor that can do it again; one left
 * past the ceiling is the caller's to meet (see the end of oxphp_recover()).
 * SYNC: php-src/Zend/zend.c zend_error_zstr_at() */
static void oxphp_recovery_drop_raised(const oxphp_vm_stack_mark *mark,
                                       const zend_object *ex_on_entry) {
    oxphp_recovery_put_back(mark);
    for (unsigned turn = 0; EG(exception) && EG(exception) != ex_on_entry; turn++) {
        if (UNEXPECTED(turn == OXPHP_EXCEPTION_DRAIN_LIMIT)) {
            oxphp_log_server("oxphp: a bailout out of an exception's destructor left "
                             "another exception standing on every attempt to drop it — "
                             "the last one is left standing");
            break;
        }
        zend_try {
            oxphp_discard_pending_exception();
        } zend_end_try();
        oxphp_recovery_put_back(mark);
    }
    oxphp_forget_reported_oom();
}

/* At a recovery site reached by CG(unclean_shutdown) rather than by a zend_catch
 * of ours, drop a recorded frame the recovery must not walk. The flag is raised
 * by every bailout and lowered by every recovery, so when one of these sites
 * finds it up a bailout happened in the window — but a frame recorded there is
 * this window's to walk only if the bailout longjmped out of it. _zend_bailout
 * clears EG(current_execute_data) (php-src 8.4.27/8.5.12 Zend/zend.c, read), and
 * nothing between it and the site resumes a VM to set it again, so a NULL value
 * is a bailout that reached here and a non-NULL one is a window that returned
 * normally after an engine zend_try below it swallowed every bailout it took —
 * a shutdown function's session close() caught by the session module's try, say.
 * The frame such a swallow recorded names frames it has already left, and the
 * walk would follow them into memory given back. Dropped so the recovery walks
 * only a frame a window freshly fataled on; the abandoned frames of a swallowed
 * bailout leak instead, which is the safe side — a double free crashes the
 * worker and every request it is multiplexing, a leak costs it memory until the
 * pool recycles it. (EG(current_execute_data) is observed equal to the mark's at
 * such a site, never some third frame, so a plain NULL test is enough and errs
 * toward the leak if it ever were.) */
static void oxphp_drop_swallowed_bailout_frame(void) {
    if (EG(current_execute_data) != NULL) {
        oxphp_bailout_frame.context = NULL;
        oxphp_bailout_frame.frame = NULL;
    }
}

/* Release the frames down to `bottom`, on past a step that bails out. */
static void oxphp_recovery_release_frames(zend_execute_data *from, const zend_execute_data *bottom,
                                          zend_vm_stack stack, const oxphp_vm_stack_mark *mark,
                                          const zend_object *ex_on_entry) {
    volatile oxphp_frame_walk walk = {.ex = from, .stack = stack};
    volatile bool walked = false;
    while (!walked) {
        zend_try {
            while (walk.ex != bottom) {
                oxphp_release_frame(&walk);
            }
            walked = true;
        } zend_end_try();
        if (!walked) {
            /* What the step that bailed out left changed, the guard the bailout
             * raised again included. */
            oxphp_recovery_drop_raised(mark, ex_on_entry);
            oxphp_gc_put_guard_back(false);
        }
    }
}

/* Everything a worker has to undo after a bailout before it can serve anything
 * else: give back what the abandoned frames were holding, rewind the VM stack to
 * the mark, and lower the two flags the engine raised over the whole of it.
 *
 * The order the first flag comes in is not free. The engine raises it for
 * everything a bailout leaves behind, and everything the release above gives up
 * is part of that: a generator whose last reference is one of those variables is
 * closed by giving it up, and closing one is where the flag decides between the
 * safe half of that work and the half that walks a frame the VM left mid-call.
 * Lowered once the request is off that state.
 *
 * The second flag is the cycle collector's, raised by zend_bailout beside the
 * first. Only zend_activate lowers it (and gc_enable(), when it allocates the
 * buffer), and a worker runs zend_activate once for the whole worker rather than
 * once per request — so left alone, the first fatal is the
 * last moment this worker ever buffers a possible root: gc_possible_root()
 * returns immediately, nothing reaches the collector, and no cycle any later
 * request builds is ever collected. Not lowered while a collection is what the
 * bailout interrupted, though: the flag doubles as the collector's own
 * re-entrancy guard, and a run abandoned mid-way is one nothing will finish —
 * its root buffer holds objects already marked as garbage, and lowering the
 * guard on that would hand the next run a half-marked buffer to walk.
 *
 * Which leaves that worker in exactly the state the paragraph above is about,
 * just by a narrower route: the run flag stays up too, so zend_gc_collect_cycles
 * returns without doing anything for as long as the worker lives. In-process
 * repair is not on offer, so the worker is retired instead, by the same route a
 * handler that calls Worker::scheduleExit() takes: it finishes what it is
 * serving and the pool replaces it. Deliberately not a recycle reason of its
 * own — a fatal raised from inside a collection is rare enough that a counter
 * for it would say less than the one it shares. Sharing the route is why it is
 * logged: without a line here a worker retired for this reads, everywhere it
 * can be read, as an application that asked to be recycled.
 *
 * The collector's guard comes down for the release of the abandoned frames,
 * unless oxphp_gc_put_guard_back() keeps it up, and goes back up after it.
 * Under the guard, what the release lets go of is not buffered as a possible
 * root, so a cycle none of whose members was buffered before stays on the heap
 * for as long as the worker lives; and a collection a destructor there asks
 * for, when what it found has destructors to call, reads the guard only after
 * calling them (zend_gc_collect_cycles, PHP 8.4.27 / 8.5.12) and returns still
 * marked as running — the interrupted collection above, retiring the worker for
 * nothing. Memory-safe there: what the frames still hold are counted
 * references, the C frames that held uncounted ones went with the longjmp, the
 * collector walks a fiber's frames only while it is suspended with no caller
 * (zend_fiber_object_gc), which this one is not while it runs the release —
 * parking is held off, see below — even once it has switched into another
 * fiber, the collector's own for destructors or one a destructor starts, and it
 * reads temporaries only on the frames EG(current_execute_data) leads to, which
 * during the release leads to none of these: the bailout cleared it, or it is
 * still the frame the mark was taken at. But the unclean-shutdown flag is still
 * up, and a collection there frees what it finds the way an unclean shutdown
 * does — a generator's frame kept, a user filter's flush refused — garbage
 * other requests on the thread dropped included; and one started by the
 * release's own C code has no frame to hand a destructor's throw to. So the
 * automatic collection stays off for the release, unless userland there turns
 * it back on — gc_enable(false) keeps the buffering and grows the buffer rather
 * than collect — and only a collection userland asks for runs there, which is
 * still better than one left marked as running. Up for the rest of the
 * recovery: the observer walks point EG(current_execute_data) at the frames on
 * the chain, the ones the bailout left mid-call among them, and a collection
 * reads the temporaries of every frame that leads to
 * (zend_gc_remove_root_tmpvars, PHP 8.4.27 / 8.5.12); with the guard up, none
 * starts there from the threshold.
 *
 * discard_pending: drop the exception standing on the way in as well, for the
 * callers that own it — under the same protection as every other step here,
 * since dropping it runs its destructor. */
static void oxphp_recover(const oxphp_vm_stack_mark *mark, bool discard_pending) {
    /* A recovery entered while the engine's out-of-memory note still stands was
     * reached on the delayed-OOM path — the re-bailout after a handler or task
     * that ran out of memory (oxphp_recover_from_reported_oom and the task/handler
     * arms that re-raise on it), where the unwind-exit zend_handle_delayed_oom threw
     * has by now freed every frame above the mark. A frame recorded by this point is
     * therefore not one of them: it is the stale record a bailout swallowed earlier
     * in the same context left behind (a session close() that fatals, say), which the
     * walk below would otherwise follow into memory the unwind already gave back.
     * Dropped here, before the note is forgotten just below so the state can still
     * be read. The one record this discards that was not stale is a genuine
     * bailout raised between the note and this call — a timeout during the unwind
     * — whose abandoned frames then leak rather than being freed twice.
     * SYNC: php-src/Zend/zend_alloc.c zend_handle_delayed_oom() */
    if (oxphp_engine_reported_oom()) {
        oxphp_bailout_frame.context = NULL;
        oxphp_bailout_frame.frame = NULL;
    }

    /* First, the engine's note that it reported running out of memory — see
     * oxphp_engine_reported_oom(). Ahead of everything below because some of it
     * runs user code, which the engine would refuse to call while the note
     * stands; the engine clears it as the first step of a request shutdown, for
     * the shutdown functions that follow. */
    oxphp_forget_reported_oom();

    /* A bailout forwarded out of a fiber started or resumed from here clears the
     * engine's current fiber (zend_fiber_switch_to, PHP 8.4.27 / 8.5.12), and
     * the switch carries that into every request or task this fiber serves next.
     * The user code below asks Fiber::getCurrent(), and its collections run
     * destructors in a fiber only while there is a current one. So it is put
     * back here and again after each step below that runs user code: each can
     * raise that bailout itself, and the next step would run without it. Parking
     * is held off below, but the engine still resumes a suspended fiber the
     * release destroys (zend_fiber_object_destroy, PHP 8.4.27 / 8.5.12), and the
     * collector's, and the user code a step runs may drive a fiber of its own.
     *
     * The call cells go back with it, at the same points: the fatal ended every
     * serialize(), unserialize(), sort and autoload call made above the mark,
     * and left counted open they would make a step's own calls look like ones
     * made inside the dead ones — a serialize() numbering its back-references
     * after a dead call's values, a lookup refused because a dead call was
     * loading the class. */
    oxphp_recovery_put_back(mark);

    /* The operation the fatal interrupted is over, whatever it was in the middle of:
     * the names it left on the fiber go first, ahead of anything below that can run
     * userland, because that userland can wait on a stream of its own and a wait
     * that finds a freed stream named acts on it. Every recovery passes here, so a
     * place that swallows a bailout and recovers need not remember to. */
    if (oxphp_current_fiber != NULL) {
        oxphp_fiber_forget_io_names(oxphp_current_fiber);
    }

    /* Every step from here to the rewind can run application code — an
     * observer's end handler, a filter's onclose(), the destructor of what a
     * frame or an exception held — and all of it runs with the thread still
     * marked by the bailout: CG(unclean_shutdown) and the collector's guard are
     * lowered only at the end. Those marks are the thread's, not the request's,
     * and so is everything else held off below. Each step runs under a zend_try,
     * so the end is reached however a step leaves.
     *
     * No parking. None of our suspend points parks while this is up, so code
     * that sleeps or reads a socket here does it without leaving this frame. A
     * park would hand the thread to another request with the marks still up, and
     * that request would read this one's unclean shutdown as a bailout of its own
     * and be recovered and counted for it. Not the engine's switch block, which
     * would also make Fiber::start() throw in user code whose client runs on
     * fibers; a suspend of the request's own fiber is refused by the scheduler.
     *
     * No exception handler: see oxphp_exception_handler_hide(). A throw made
     * here with no frame beneath it is reported as an uncaught exception, and
     * most such throws then end the step they were raised in. A fatal raised in
     * here stands, and the
     * request is filed as one — even one whose display got no further, as a
     * fatal after a cancelled write is everywhere else. */
    oxphp_hold_generators(oxphp_bailout_chain(mark), mark->execute_data);
    if (oxphp_recovery_pending == OXPHP_RECOVERY_NONE) {
        oxphp_recovery_pending = OXPHP_RECOVERY_PLAIN;
    }
    oxphp_park_blocked++;
    oxphp_recovery_depth++;

    const bool hid_handler = oxphp_exception_handler_hide();

    bool outer_fatal_bailed = oxphp_fatal_bailed;
    oxphp_fatal_bailed = false;

    if (discard_pending) {
        /* The frame the request fataled on, held across the drop as across the
         * observer walk below, for the same reason: a fatal in the destructor of
         * what is dropped records a frame of its own, with nothing beneath it,
         * and the release would start there instead. Kept only when there was
         * one: a recovery entered with none walks the destructor's frames, which
         * are above the mark. */
        oxphp_bailout_site bailout_frame = oxphp_bailout_frame;
        oxphp_recovery_drop_raised(mark, NULL);
        if (bailout_frame.frame != NULL) {
            oxphp_bailout_frame = bailout_frame;
        }
    }

    /* The caller's exception, held for the length of the recovery: the steps
     * below tell a raised one from it by address, and an address is a name only
     * while the object it names is alive — userland that drops this one and
     * throws another can be handed the same address back. None for a caller
     * that asked for the exception to be dropped, once the drop above has ended
     * it; one the drop could not end is taken for the caller's, like one it
     * came in with. */
    zend_object *ex_on_entry = EG(exception);
    if (ex_on_entry != NULL) {
        GC_ADDREF(ex_on_entry);
    }

    /* Close the observer handlers the fatal left open, before anything below
     * touches the frames they were opened on.
     *
     * An observed call is put on a chain the engine keeps per fiber, and taken
     * off it by the return that runs its end handler. A bailout returns from
     * nothing, so every frame it abandons stays on that chain — which is why a
     * request shutdown closes them all as its first step. A worker does not run
     * one between requests, and the rewind below puts the VM stack back exactly
     * where this request started. A request that returns from what it calls
     * leaves that chain as it found it, but the next bailout does not: it
     * abandons frames at the same addresses, so the frame it leaves at the
     * bottom takes the stale head as the frame before it — and the stale head
     * is an address the frame above it has just been written over. The chain
     * then has no end. Nothing reads it while it is merely stale; the loop is
     * found later, by the walk the engine runs on the switch away from a fiber
     * that has died, and that walk does not come back. Meanwhile the frames it
     * names are freed just below, so even a chain that does end names functions
     * that no longer exist.
     *
     * Every open handler, not only the ones above the mark: taking a single
     * frame off the chain is the engine's own arithmetic over the frame layout,
     * and it does not export it. The frames below the mark are the worker's
     * own, and get their end here rather than when the worker finally returns
     * from them.
     *
     * Guarded because an end handler can reach application code: that of an
     * observer another extension registers. A fatal raised in
     * there arrives at a point where nothing has been put back yet — the frames
     * are still held, the stack is still where the fatal left it, both flags are
     * still up — and the bailout target it would take is the caller's, past
     * every one of those. The recovery would be skipped entirely, which for the
     * callers that run this to keep a worker serving is the whole failure they
     * exist to prevent. Caught here instead, and the rest of the recovery runs.
     * The chain is safe to abandon mid-walk: the engine empties the head before
     * walking, so what a fatal drops is the ends still owed, not the loop.
     * What an end handler leaves standing is dropped.
     * SYNC: php-src/main/main.c php_request_shutdown() step 0 */
    if (ZEND_OBSERVER_ENABLED) {
        /* The frame the request fataled on, held across the walk. The walk sets
         * EG(current_execute_data) to each observed frame in turn, and a fatal
         * raised by an end handler is recorded by the error callback like any
         * other — so it would leave behind the frame the walk had reached
         * instead of the one the request bailed out of. The two are not
         * interchangeable: the walk's frame lies further down the chain than the
         * frames it had already passed, and the release below, following that
         * chain, would never reach them. Nothing in the walk reads this, so it
         * simply goes back afterwards. */
        oxphp_bailout_site bailout_frame = oxphp_bailout_frame;
        zend_try {
            zend_observer_fcall_end_all();
        } zend_end_try();
        oxphp_recovery_drop_raised(mark, ex_on_entry);
        oxphp_bailout_frame = bailout_frame;
    }
    /* Before the release below: it frees code the Rust decorators of these calls
     * are found by, and what holds a decorated call open in its frame, which
     * would end the call as one that returned. */
    oxphp_decorator_frames_abandon();

    /* Guarded for the same reason the walk above is, and it is the same code it
     * reaches: giving a frame back gives back what its variables held, and a
     * stream handle is not a leaf — closing one disposes its filter chains, and
     * disposing a userland filter calls the filter object's onclose(). A fatal
     * raised in there is raised inside the recovery, at a point where zend_catch
     * has already handed the bailout target back to the caller's caller, so
     * unguarded it jumps over everything below — the rewind, both flags — and
     * out of the loop that serves requests, which for a worker carrying other
     * requests is the whole failure the callers of this run it to prevent.
     *
     * After a fatal that is usually all the userland it reaches: the engine
     * flags every live object as already destructed on its way into one
     * (zend_objects_store_mark_destructed, just before the bailout), so nothing
     * given back can run a __destruct. A filter's onclose() is an ordinary
     * method call made by the filter's own dtor, which that flag does not
     * cover. A cancelled write bails out with no such flag, and every object
     * whose last reference was one of these frames runs its destructor here,
     * the way the engine would run it at the end of a request. So does a fatal
     * raised on a request that is already cancelled, when its message is
     * displayed unbuffered (display_errors on and no output buffer, which is
     * what PHP does with no ini): the engine displays the error before it sets
     * the flag, the display is a write to that request, and the write bails out
     * first. The interrupt's own "Request cancelled" fatal is one of those.
     *
     * Such a destructor's own writes do not end it: they are the request's end,
     * and a client that has gone has them dropped — see
     * oxphp_fiber_recovery_absorbs_writes(). A throw, a fatal or an exit() in
     * one does, and the walk goes on from the value after it. What the frames of
     * that destructor held is kept: the bailout left them above everything here.
     *
     * What userland throws inside the walk is reported where it is thrown, not
     * left standing: the calls the walk makes run with no current frame beneath
     * them. The drop after it can still meet an Error the engine raised in C
     * and returned with. Not what a reported throw's __toString() throws: with
     * no frame, that is reported in its turn and bailed out of with the slot
     * empty (zend_throw_exception_internal(), 8.4.28, 8.5.13). */
    /* See the comment on this function. Left up when the bailout interrupted
     * a collection: the end of this function retires the worker for it. */
    bool collects_on_its_own = oxphp_gc_put_guard_back(false) && gc_enable(false);
    zend_execute_data *abandoned = oxphp_abandoned_frames(mark);
    while (oxphp_left_fibers != NULL) {
        const oxphp_left_fiber left = oxphp_left_fiber_take();
        oxphp_recovery_release_frames(left.frame, left.bottom, left.stack, mark, ex_on_entry);
        oxphp_vm_stack_free(left.stack);
    }
    oxphp_recovery_release_frames(abandoned, mark->execute_data, EG(vm_stack), mark, ex_on_entry);
    zend_try {
        oxphp_decorator_release_orphans();
    } zend_end_try();
    if (collects_on_its_own) {
        gc_enable(true);
    }
    gc_protect(1);
    oxphp_recovery_drop_raised(mark, ex_on_entry);

    if (ZEND_OBSERVER_ENABLED) {
        /* And close what the recovery's own calls opened. Every call the engine
         * observes goes on the chain as it is made, and comes off it when it
         * returns — so the userland this function reaches puts frames on the
         * chain that a fatal in that same userland then leaves there. They are
         * frames above the mark, which is memory the rewind below hands back,
         * and the chain outlives the request that built it — it belongs to the
         * fiber, and the fiber is handed the next request: a head left naming
         * one of those frames is read by the next walk, on whatever that request
         * has since written over it.
         *
         * That is the failure the drain at the top of this function exists to
         * prevent, arriving through the door this function opens rather than
         * through the request's own frames — and reachable only now that the
         * recovery is something a worker survives.
         *
         * Emptied outright rather than only drained. The drain closes what it
         * can, and a fatal inside it is no worse than a fatal inside the first
         * one — the engine takes the head before it walks, so what is dropped
         * are ends still owed. But the calls the drain makes go on the chain as
         * it makes them, so a fatal in one of those leaves a fresh head behind,
         * and looping on that would hand a handler that fatals every time the
         * power to keep this function from returning. An observer left thinking
         * a call is still open is a wrong number; a frame still named here is a
         * pointer into the stack the next request runs on.
         *
         * The drop goes before the emptying: it is the last userland this
         * function runs, and a fatal in a destructor it runs leaves a head of
         * its own. */
        zend_try {
            zend_observer_fcall_end_all();
        } zend_end_try();
        oxphp_recovery_drop_raised(mark, ex_on_entry);
        EG(current_observed_frame) = NULL;
    }
    oxphp_decorator_frames_abandon();

    /* The caller's exception back where it came in. The last drop above leaves
     * the slot holding it, or empty because a step took it out: chained it
     * under one that step then dropped, lost it with a C local that a bailout
     * took — zend_objects_destroy_object() keeps a pending exception in one
     * while it runs a destructor (8.4.27, 8.5.12) — or had the engine report it
     * on the way into a fatal raised while it stood there, which the caller
     * then reports a second time. Either way it is still the caller's, and the
     * reference held here goes into the slot; a lost one stays counted, and the
     * object is kept. Over another exception only where the drop could not end
     * that one, which is left to leak: released here, outside every guard, it
     * could run a destructor.
     * SYNC: php-src/Zend/zend.c zend_error_zstr_at() */
    if (ex_on_entry != NULL) {
        if (EG(exception) == ex_on_entry) {
            GC_DELREF(ex_on_entry);
        } else {
            EG(exception) = ex_on_entry;
        }
    }

    oxphp_exception_handler_show(hid_handler);

    /* A fatal in here is one inside the recovery this one is nested in too. */
    oxphp_fatal_bailed = outer_fatal_bailed || oxphp_fatal_bailed;

    /* And the note again, for user code above that ran out of memory in its
     * turn — an end handler, a filter's onclose(). A fatal raised in
     * there is caught and the recovery carries on past it; running out of
     * memory in there leaves the note behind as well, and carried out of here it
     * would refuse the caller's next call — a request's shutdown functions — or
     * the next request's handler. */
    oxphp_forget_reported_oom();

    /* And the current fiber and the call cells after the last step, for the
     * caller: see the top of this function. */
    oxphp_recovery_put_back(mark);

    /* Every fatal above recorded its own frame on the way out, and those frames
     * are on the stack the rewind below is about to give back. Left standing,
     * the next recovery in this same request would follow one into frames this
     * one has already released. */
    oxphp_bailout_frame.context = NULL;
    oxphp_bailout_frame.frame = NULL;

    /* The destructed flag off what the fatal found alive, once every step above
     * has released what the failed request held with the flag still on it.
     * Not in a nested recovery: the one it is nested in has steps left. */
    if (oxphp_recovery_depth == 1) {
        oxphp_destructed_snapshot_restore();
        oxphp_recovery_writes_since_ns = 0;
    }

    oxphp_recovery_depth--;
    oxphp_park_blocked--;

    oxphp_vm_stack_rewind(mark);
    CG(unclean_shutdown) = 0;
    oxphp_gc_unprotect_after_bailout(false);
}

static void oxphp_recover_from_bailout(const oxphp_vm_stack_mark *mark) {
    oxphp_recover(mark, false);
}

/* Recovers from running out of memory in user code the worker ran with no
 * request or task current — between two slices of its requests: the save
 * handler a session lets go of, a destructor an ini handler drops as it puts a
 * parked request's directive back; and in the serve loop's own windows. The
 * engine swallowed the bailout its report ended in, so no catch around that
 * code saw it; what is left is the engine's note (see
 * oxphp_engine_reported_oom()) and, with nothing but an internal frame beneath
 * that code, the exception exit() raises, still pending. The next fiber the
 * thread switches into would find both: the
 * exception as if it had been resumed with it, which unwinds it, and the note,
 * under which every callback it calls after that is refused and every
 * destructor skipped — the call that would start a new fiber included. A
 * request that never ran out of memory then ended there, or never started, and
 * answered with an empty body.
 *
 * So it is recovered from here, as those windows recover from a fatal raised in
 * them, and nothing is filed: whose code ran out is not known. The exception
 * is the recovery's to drop, with the rest of what it undoes. Called with no
 * fiber current, because the recovery forgets the stream names of the current
 * one. True if there was one to recover from.
 *
 * A fatal that PHP caught itself in that code ended nothing, so it does not count
 * as one; but no catch saw it either, and its marks are not the next request's.
 * Nor is what the calls it ended left on the thread, which every mark taken later
 * would keep, nor the frame it recorded, which the next recovery here would walk.
 *
 * Every switch into a fiber passes here, so the calls of the error handler made
 * on this frame that have returned are noted as over here: what runs next can
 * leave the thread without its handler, which would then say they were cut
 * short. */
static bool oxphp_recover_from_reported_oom(void) {
    if (UNEXPECTED(CG(unclean_shutdown))) {
        /* Whatever is current: a fatal that was not PHP's to catch has been recovered
         * from by now, and the driver of a pool thread has no frame to tell by. */
        oxphp_bailout_frame.context = NULL;
        oxphp_bailout_frame.frame = NULL;
        oxphp_swallowed_fatal_lift();
        oxphp_recovery_put_back(&oxphp_scheduler_mark);
    }
    bool ran_out = oxphp_engine_reported_oom();
    if (UNEXPECTED(ran_out)) {
        oxphp_vm_stack_mark mark;
        oxphp_vm_stack_save(&mark);
        oxphp_recover(&mark, true);
    }
    oxphp_error_handler_calls_of_nobody_note();
    return ran_out;
}

/* The mark a window on the scheduler's own frame recovers to. What the window
 * finds standing is not its own, and goes first: the mark would keep it. */
static void oxphp_window_mark(oxphp_vm_stack_mark *mark) {
    oxphp_recover_from_reported_oom();
    oxphp_vm_stack_save(mark);
}

/* ─── Pending-exception discard ────────────────────────── */

/* Drop whatever is standing in EG(exception).
 *
 * Slot first, then the object — what zend_clear_exception() does and a release
 * in place does not. The engine refuses to run a destructor on the object
 * EG(exception) still names and makes that refusal a core error, so an
 * exception class declaring __destruct — one handing back a lock, a temp file
 * or an open handle on the way out — released at its last reference while the
 * slot still names it raises a fatal instead of being discarded, and the
 * destructor it was refused never runs later either: the store flags the object
 * as destructed before asking for it.
 *
 * Draining rather than clearing once, because a destructor that does run is
 * user code and can throw, and zend_clear_exception() does not look at the slot
 * again after the release. What an exception left standing here costs depends
 * on the caller and is never nothing: zend_call_function returns SUCCESS
 * without calling anything while one is pending, so a request's shutdown
 * functions would be skipped in order and in silence, and a reset between
 * requests would hand the next request an exception it never raised.
 *
 * Bounded, because the drain does not end on its own. Two classes whose
 * destructors throw each other free one object and allocate one per turn, so
 * memory never grows and no memory limit arrives; the new throw does not even
 * chain onto the old one, since the slot is already empty when it is raised.
 * Nor is the execution deadline a bound to lean on: a streaming script is told
 * to call set_time_limit(0), and the reset a worker runs between requests rolls
 * the ini back — which disarms the timer without arming it again — well before
 * it gets here. What would end the spin is then something outside the discard
 * ending the request: the deadline where it is still in force, the client going
 * away where it is not. So the last object is dropped with its destructor
 * refused rather than run: IS_OBJ_DESTRUCTOR_CALLED is the flag the engine sets
 * on everything alive when a fatal goes past, set on one object, and the
 * release then frees it instead of re-entering user code. The ceiling is far
 * above any chain that means something, and passing it is logged, because an
 * application that gets there is throwing out of destructors in a loop. */
void oxphp_discard_pending_exception(void) {
    for (unsigned turn = 0; EG(exception); turn++) {
        if (UNEXPECTED(turn >= OXPHP_EXCEPTION_DRAIN_LIMIT)) {
            zend_object *stuck = EG(exception);
            EG(exception) = NULL;
            GC_ADD_FLAGS(stuck, IS_OBJ_DESTRUCTOR_CALLED);
            OBJ_RELEASE(stuck);
            oxphp_log_server("oxphp: an exception destructor threw again on every "
                             "attempt to discard it — the last one was dropped "
                             "without running its destructor");
            return;
        }
        zend_clear_exception();
    }
}

#if PHP_VERSION_ID >= 80500
/* ─── Last fatal error's backtrace ─────────────────────── */

/* From PHP 8.5 a fatal error raised with no exception in flight takes a
 * backtrace of where it was raised, while fatal_error_backtraces is on (the
 * default) — with the arguments of every frame, unless
 * zend.exception_ignore_args is on — and error_get_last() reports it under
 * 'trace' beside the last error. The engine keeps it on the thread and lets go
 * of it when the next error is raised there or an uncaught exception is
 * reported, when error_clear_last() is called, or as the executor is shut down
 * at the end of a request. A worker shuts its executor down once, when it
 * stops, and so does the thread that runs async tasks, so every place that
 * ends or parks a request, or ends a task, has to do that part itself: left
 * standing, the backtrace keeps alive everything the fatal's frames were
 * given, and a request on the thread that reads error_get_last() is handed
 * another request's call stack and arguments beside its own error.
 *
 * Taken out of the slot before it is destroyed. Destroying it can drop the last
 * reference to what those frames were given, which runs destructors — user code
 * that can raise an error, read error_get_last() or park — and every one of
 * those has to find the slot already empty, not holding an array that is
 * half way through being freed.
 *
 * SYNC: php-src/Zend/zend.c zend_error_zstr_at();
 *       php-src/Zend/zend_execute_API.c zend_shutdown_executor_values() */
void oxphp_fatal_backtrace_release(void) {
    zval held;
    ZVAL_COPY_VALUE(&held, &EG(last_fatal_error_backtrace));
    ZVAL_UNDEF(&EG(last_fatal_error_backtrace));
    zval_ptr_dtor(&held);
}
#endif

/* ─── Cycle collection from the serve loop ─────────────── */

/* A line in the server log for an exception about to be dropped that no request
 * or task is left to be handed. A destructor's throw reaches here on a worker in
 * Worker mode: the frame under the code that drops it is oxphp_worker()'s, an
 * internal call, so the engine leaves the throw standing, where with no frame at
 * all it would handle it as uncaught. At most once a second per thread. Not for
 * the unwinds of exit() and of a destructor that ran out of memory, which leave
 * the same standing throw but are no exception of the application's, and would
 * take the second's line from one that is.
 * SYNC: php-src 8.4.28 / 8.5.13 Zend/zend_execute_API.c zend_call_function()
 *       (its tail), Zend/zend_exceptions.c zend_throw_exception_internal(),
 *       zend_throw_unwind_exit(); Zend/zend_alloc.c zend_handle_delayed_oom() */
static void oxphp_log_dropped_exception(void) {
    static __thread int64_t last_ns = 0;
    zend_object *ex = EG(exception);
    if (ex == NULL || sapi_module.log_message == NULL
        || zend_is_unwind_exit(ex) || zend_is_graceful_exit(ex)) {
        return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now_ns = (int64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
    if (last_ns != 0 && now_ns - last_ns < 1000000000) {
        return;
    }
    last_ns = now_ns;

    /* The line is built outside request memory, which a window can be out of: a
     * bailout from here would leave the window past its recovery. Hence the
     * known names rather than zend_read_property(), which allocates the name,
     * and the SAPI's logger rather than php_log_err(), which builds the line
     * with emalloc when error_log names a file — and then writes it only there,
     * where this one belongs in the server log. The message is cut short, so
     * that a long one leaves room for where it was thrown.
     * SYNC: php-src 8.4.28 / 8.5.13 Zend/zend_API.c zend_read_property();
     *       main/main.c php_log_err_with_severity() */
    zval rv_m, rv_f, rv_l;
    zval *mz = zend_read_property_ex(ex->ce, ex, ZSTR_KNOWN(ZEND_STR_MESSAGE), 1, &rv_m);
    zval *fz = zend_read_property_ex(ex->ce, ex, ZSTR_KNOWN(ZEND_STR_FILE), 1, &rv_f);
    zval *lz = zend_read_property_ex(ex->ce, ex, ZSTR_KNOWN(ZEND_STR_LINE), 1, &rv_l);
    const bool has_msg = mz && Z_TYPE_P(mz) == IS_STRING;
    char line[2048];
    snprintf(line, sizeof(line),
             "oxphp: %s: %.*s in %s:" ZEND_LONG_FMT " was thrown where no request or task "
             "was running to catch it, by code the worker ran between them (a "
             "destructor, say), and was dropped (logged at most once a second on "
             "this thread)",
             ZSTR_VAL(ex->ce->name),
             has_msg ? (int) MIN(Z_STRLEN_P(mz), 512) : 0,
             has_msg ? Z_STRVAL_P(mz) : "",
             (fz && Z_TYPE_P(fz) == IS_STRING) ? Z_STRVAL_P(fz) : "(unknown)",
             (lz && Z_TYPE_P(lz) == IS_LONG) ? Z_LVAL_P(lz) : (zend_long) 0);
    sapi_module.log_message(line, OXPHP_LOG_SERVER);
}

static bool oxphp_serve_loop_drop_exception(oxphp_vm_stack_mark *mark);

/* Runs the cycle collector on the serve loop's own frame and answers whether it
 * ran to its end.
 *
 * What the collector runs is userland: the __destruct of a cycle some request
 * left behind. The frame beneath it is oxphp_worker() itself, an internal one,
 * so an exception such a destructor throws is not handed to anything — it stays
 * in EG(exception) until the loop returns, and oxphp_worker() returns with it,
 * which skips the code after the call although the stub promises that code runs
 * on every exit. A fatal in one is a bailout, and with nothing on the serve loop
 * to catch it the engine takes the whole worker out through the entry script,
 * past the cleanup that follows the loop and with the exit reason of a shutdown.
 * Running out of memory in one is a bailout before PHP 8.4.27 / 8.5.12; from
 * those on the engine swallows that bailout itself, unwinds the destructor with
 * the exception exit() raises, and leaves a note behind under which the thread
 * calls no callback and runs no destructor until the request is shut down — in
 * the entry script's code after the loop as well.
 *
 * All three are met here. The exception is dropped through the discard above,
 * which keeps going while a destructor of the exception throws in its turn — a
 * single zend_clear_exception() leaves that one standing. A fatal gets the
 * recovery a request's fiber gets, and for the same reasons: what the engine
 * and the destructor left behind is not something the entry script's shutdown
 * can be run over. The observer end handlers its calls opened are still on the
 * engine's chain, naming frames that are about to be given back, and the
 * shutdown's first step walks that chain; a destructor that recursed past a page
 * of the VM stack leaves the cursors on different pages, so the next call
 * writes past the end of the first; and the two flags a bailout raises are
 * still up. The note is looked for last, and recovered from as a fatal is;
 * one the window finds standing as it opens is not its own, and is recovered
 * from first without counting against it.
 *
 * False means a fatal got in the way — either in the collection, which nothing
 * can restart (the recovery says so in the log and schedules the exit itself),
 * or in a destructor the discard ran — or memory ran out in either. The callers
 * retire the worker either way: the engine flags every live object as
 * destructed on its way into a fatal, so what the worker holds is not what its
 * code expects. With no request in flight that costs nothing; the periodic
 * collection can run with requests parked, and the retire answers each of them
 * on its way out. */
bool oxphp_serve_loop_collect_cycles(void) {
    oxphp_vm_stack_mark mark;
    oxphp_window_mark(&mark);
    bool completed = true;

    zend_try {
        gc_collect_cycles();
    } zend_catch {
        completed = false;
        oxphp_recover_from_bailout(&mark);
    } zend_end_try();

    if (!oxphp_serve_loop_drop_exception(&mark)) {
        completed = false;
    }
    if (oxphp_recover_from_reported_oom()) {
        completed = false;
    }
    return completed;
}

/* The two steps of oxphp_serve_loop_window below that run userland only
 * through the destructors of what they release, each with the recovery that
 * function gives a fatal. False: a fatal got in the way. The recovery drops
 * what the bailout left in the slot too: the caller asked for it to be empty. */
static bool oxphp_serve_loop_drop_exception(oxphp_vm_stack_mark *mark) {
    bool completed = true;
    if (EG(exception)) {
        oxphp_log_dropped_exception();
        zend_try {
            oxphp_discard_pending_exception();
        } zend_catch {
            completed = false;
            oxphp_recover(mark, true);
        } zend_end_try();
    }
    return completed;
}

/* Give up the output handlers standing on the thread, the way
 * php_output_deactivate() releases them. A destructor run by one may start
 * another buffer, which makes it the active one, so no handler is left active
 * while it is freed, and the loop frees what was started. That buffer's handler
 * goes into the slot just taken off the stack, so each handler is read out of
 * its slot before its destructor runs. */
static void oxphp_output_handlers_release(void) {
    php_output_handler **slot;

    OG(running) = NULL;
    while ((slot = zend_stack_top(&OG(handlers))) != NULL) {
        php_output_handler *handler = *slot;

        zend_stack_del_top(&OG(handlers));
        OG(active) = NULL;
        if (handler != NULL) {
            php_output_handler_dtor(handler);
            efree(handler);
        }
    }
}

/* What php_free_shutdown_functions() does, with the list taken off the thread
 * before it is destroyed. That function destroys it in place, which is safe
 * where it is called — at the end of a request, after every destructor has
 * run — and not here, where the objects the list holds are alive: a destructor
 * that registers a shutdown function adds it to the list being destroyed, past
 * the end the destroy walks to, or, if the list has to grow for it, moves the
 * entries from under the walk. Taken off first, the list is replaced by a new
 * one for such a registration, which the next step frees. */
static bool oxphp_serve_loop_free_shutdown_functions(oxphp_vm_stack_mark *mark) {
    HashTable *list = BG(user_shutdown_function_names);
    bool completed = true;

    if (list == NULL) {
        return true;
    }
    BG(user_shutdown_function_names) = NULL;
    zend_try {
        zend_hash_destroy(list);
    } zend_catch {
        completed = false;
        oxphp_recover_from_bailout(mark);
    } zend_end_try();
    FREE_HASHTABLE(list);
    return completed;
}

/* Runs a step of the serve loop that calls into PHP through Rust, on the serve
 * loop's own frame with no request current, and answers whether it ran to its
 * end.
 *
 * What is said above of the destructors the cycle collector runs holds for that
 * userland as well — same frame, same lack of a request to end — but for two
 * things. Whether a false retires the worker is each caller's to decide. And a
 * fatal arrives another way: the step runs as Rust, so a bailout in
 * the PHP it called is caught on this side of its frames and held back
 * (OXPHP_SHARED_RUN_GUARDED), and comes back here as a flag rather than a long
 * jump; it is raised again inside the zend_try below and gets the same
 * recovery. Running out of memory comes back as neither, when the engine
 * swallows the bailout itself, and is looked for at the end, as the
 * collector's window looks for it. False then.
 *
 * What that userland opens for a request is opened for none. Ahead of the
 * worker's first request the output buffers on the thread are the boot script's,
 * which that request takes over, and one the step left among them would go with
 * them into its response. So the step gets an output stack and a shutdown list
 * of its own, and whatever it leaves on either is given up without being run.
 * What the worker had on them before is put back as it was. */
static bool oxphp_serve_loop_window(void (*step)(void)) {
    oxphp_vm_stack_mark mark;
    bool completed = true;

    zend_stack ob_handlers = OG(handlers);
    php_output_handler *ob_active = OG(active);
    php_output_handler *ob_running = OG(running);
    HashTable *shutdown_functions = BG(user_shutdown_function_names);
    zend_stack_init(&OG(handlers), sizeof(php_output_handler *));
    OG(active) = NULL;
    OG(running) = NULL;
    BG(user_shutdown_function_names) = NULL;

    /* Running out of memory the step finds standing is not its own, and is
     * recovered from here, as the next request's fiber would recover from it,
     * without counting against the step. Left standing, it would refuse every
     * callback the step calls, and the look at the end would answer false for
     * it. Past the swap above, so what that recovery's own user code opens is
     * the step's to give up. */
    oxphp_window_mark(&mark);

    zend_try {
        step();
        if (oxphp_bridge_take_deferred_bailout()) {
            zend_bailout();
        }
    } zend_catch {
        completed = false;
        oxphp_recover_from_bailout(&mark);
    } zend_end_try();

    if (!oxphp_serve_loop_drop_exception(&mark)) {
        completed = false;
    }

    /* Giving them up releases callables and their arguments, and a destructor
     * that runs is userland as well, which can throw, start a buffer or
     * register a shutdown function in its turn. The shutdown list goes first.
     * Then the handlers, see oxphp_output_handlers_release(). Then the list
     * again, for what a destructor run by either step registered. The
     * exception goes last: left standing, it would make the
     * next call into PHP on this thread — the $destroy of the next eviction —
     * return without running, and the serve loop's caller return with it once
     * the loop ends. A buffer or a shutdown function a destructor run by that
     * drop leaves is given up with the stack and the list below without being
     * run, and what it holds stays until the worker exits. What any of these
     * destructors writes outside a buffer goes straight out, like anything else
     * written here unbuffered: into a response the next request clears before
     * it runs. */
    if (!oxphp_serve_loop_free_shutdown_functions(&mark)) {
        completed = false;
    }
    zend_try {
        oxphp_output_handlers_release();
    } zend_catch {
        completed = false;
        oxphp_recover_from_bailout(&mark);
    } zend_end_try();
    if (!oxphp_serve_loop_free_shutdown_functions(&mark)) {
        completed = false;
    }
    if (!oxphp_serve_loop_drop_exception(&mark)) {
        completed = false;
    }
    if (oxphp_recover_from_reported_oom()) {
        completed = false;
    }

    zend_stack_destroy(&OG(handlers));
    OG(handlers) = ob_handlers;
    OG(active) = ob_active;
    OG(running) = ob_running;
    BG(user_shutdown_function_names) = shutdown_functions;
    return completed;
}

/* Raises the plugins' thread_idle event, for a worker a plugin woke while it had
 * no request in flight: a Shared\Pool's $destroy, from the idle-timeout
 * eviction, is PHP it can call. False, and the caller retires the worker for
 * the reason the collector's caller does. */
bool oxphp_serve_loop_thread_idle(void) {
    return oxphp_serve_loop_window(oxphp_bridge_thread_idle);
}

/* Releases the captures of the async tasks ended requests left running, once
 * each task has stopped or its drain budget has run out: the closure a task was
 * dispatched with, and what it
 * captured, whose destructors run here. Between two slices of the requests the
 * worker is serving, none of which they belong to. False: a fatal or running
 * out of memory got in the way, and has been recovered from. Its caller does
 * not retire the worker for that: the flag a fatal puts on every live object is
 * the one a fatal in any request on the worker puts there, and the worker
 * survives that one. Asked on every tick, so a tick with nothing deferred does
 * not open the window. */
static bool oxphp_serve_loop_poll_deferred_drains(void) {
    if (!oxphp_bridge_has_deferred_drains()) {
        return true;
    }
    return oxphp_serve_loop_window(oxphp_bridge_poll_deferred_drains);
}

/* ─── Stack Limit Helper ──────────────────────────────── */

/* Install a fiber's C-stack bounds before switching into it, from the copy its
 * coroutine recorded at entry (NULL = a fresh fiber, which records its own on
 * the way in). Called on every path into a fiber so they all read alike.
 *
 * The engine carries these two across a switch itself, but only under
 * ZEND_CHECK_STACK_LIMIT — a configure-time guard, on fields that
 * zend_globals.h declares unconditionally. Keeping the install makes the
 * invariant local instead of upstream's to withdraw. */
static inline void oxphp_fiber_install_stack_limits(const oxphp_request_fiber *fiber) {
    if (fiber->saved_stack_base) {
        EG(stack_base) = fiber->saved_stack_base;
        EG(stack_limit) = fiber->saved_stack_limit;
    }
}

/* ─── Context switch primitives ────────────────────────── */

/* The only two places the engine's context switch is called. Every path into a
 * fiber goes through the first and every park goes through the second, so the
 * pair is the single seam where the switching mechanism can be changed. */

/* Refuse a suspension the scheduler did not ask for.
 *
 * Running a request or a task as a real \Fiber makes \Fiber::suspend() reachable
 * from inside it. The engine honours it — the fiber suspends and control lands
 * back here — but it records no reason for the suspension, so nothing in this
 * scheduler will ever resume it: a request would park until its timeout. An
 * event loop handed the fiber by \Fiber::getCurrent() suspends it the same way.
 *
 * `!completed` with no reason recorded is exactly that case: all four of our own
 * suspend points set a reason before parking, and the loop marks itself
 * completed before its own park. Resume the fiber once with a FiberError so the
 * attempt unwinds where it was made, and the request carries on. Repeated,
 * because a program that catches the error is free to try again — but only up
 * to a limit, because a program that catches it and retries in a loop would
 * otherwise never give this function back. It runs inside a scheduler tick, so
 * an unbounded refusal is not one stuck request: the tick never returns, no
 * cancel or timeout from the server side is observed, and every other in-flight
 * request on the worker, or task on the async worker, stops with it. Past the
 * limit the fiber is ended instead of argued with, the same way teardown ends
 * one — a graceful exit, which no catch block matches. */
#define OXPHP_MAX_SUSPEND_REFUSALS 32

/* The class a failed task's outcome names when the copy of the real one could
 * not be allocated. A failed task has to record some class: the driver reads a
 * NULL one as success (src/executor/async_pool.rs), and its awaiter would get a
 * null the task never returned. Static, so recording it cannot fail, and never
 * freed. */
static char oxphp_task_exc_class_fallback[] = "Error";

static inline char *oxphp_task_exc_class_or_fallback(char *copy) {
    return copy != NULL ? copy : oxphp_task_exc_class_fallback;
}

static void oxphp_task_exc_free(oxphp_request_fiber *fiber) {
    if (fiber->task_exc_class != oxphp_task_exc_class_fallback) {
        free(fiber->task_exc_class);
    }
    fiber->task_exc_class = NULL;
    free(fiber->task_exc_message);
    fiber->task_exc_message = NULL;
}

/* Lets go of what a fiber's switch back to the scheduler handed over: null, or
 * the value of a foreign Fiber::suspend(), which that call's frame still holds
 * while the fiber is suspended in it, so nothing is freed here.
 *
 * Registered as a possible root: the frame drops its own copy without
 * registering one, leaving that to whoever received the value (8.4.28 / 8.5.13
 * / 8.6.0 zend_vm_stack_free_args()), and a cycle the value closes that no
 * collection holds in its buffer would not be collected before the executor
 * ends. With the collector off, which still buffers the root
 * (gc_possible_root_when_full()): a collection started here would run the
 * destructors it finds outside any fiber — on the async worker's driver, over
 * no frame for what they throw. */
static void oxphp_fiber_drop_switch_value(zval *value) {
    bool gc_was_enabled = gc_enable(false);
    zval_ptr_dtor(value);
    gc_enable(gc_was_enabled);
}

/* A request that came apart with no fatal to set its status: 500, unless it had
 * set one other than 200. */
static void oxphp_fiber_answer_failure(void) {
    oxphp_bridge_mark_request_failed();
    if (SG(sapi_headers).http_response_code == 200) {
        SG(sapi_headers).http_response_code = 500;
    }
}

/* End a request or task that will not stop suspending itself. A graceful exit is
 * what the engine uses to unwind a fiber nobody will resume again: no catch block
 * matches it, so this terminates however many nested try/catch frames the retry
 * loop is buried in, and the fiber still unwinds properly — finally blocks and
 * destructors run, and a request's shutdown functions too. */
static void oxphp_fiber_end_after_refusals(oxphp_request_fiber *fiber) {
    /* The task arm of the loop leaves a graceful exit to teardown instead of
     * taking it as the task's outcome, so without this the awaiter would get a
     * null the task never returned. Recorded ahead of the unwind, so that a
     * value the closure still returns after being ended — its unwind stopped,
     * as below — does not reach the awaiter, while an exception or a
     * fatal the unwind ends the task with is captured over it. Only while the
     * task has no outcome yet: a value the closure returned, or an exception of
     * its already captured, stays when what it left behind — a destructor, a
     * generator's finally block run as its locals or its registrations are
     * freed — is the code that keeps retrying. An exception still leaving the
     * closure while its locals are freed is not captured yet, and the graceful
     * exit discards it: an exit takes no previous. */
    if (fiber->task_mode && !fiber->task_exc_class && Z_ISUNDEF(fiber->task_retval)) {
        fiber->task_exc_class = oxphp_task_exc_class_or_fallback(strdup("FiberError"));
        fiber->task_exc_message = strdup(
            "Cannot suspend an OxPHP task fiber: the task kept retrying and was ended");
    }

    /* Again for as long as it comes back suspended with nothing to wait for.
     * The unwind can be stopped — a finally block that throws or returns, a
     * destructor that throws — and the code that carries on is free to suspend
     * again (8.4.27 / 8.5.12: zend_exception_set_previous() drops an exit it is
     * handed as a previous, ZEND_DISCARD_EXCEPTION drops any). Staying here
     * takes the program doing that on every round: a loop of its own, like any
     * other that never ends. */
    do {
        zval exit_obj;
        ZVAL_OBJ(&exit_obj, zend_create_graceful_exit());
        /* Handed over whole, as the refusal is in
         * oxphp_fiber_refuse_foreign_suspend(): a finally block that parks
         * still holds it, and letting go of a shared object here can set off a
         * cycle collection, with whatever destructors that runs, on the
         * driver. */
        GC_DELREF(Z_OBJ(exit_obj));

        zval retval;
        ZVAL_UNDEF(&retval);
        oxphp_fiber_resume_token = fiber;
        zend_fiber_resume_exception(fiber->zf, &exit_obj, &retval);
        oxphp_fiber_resume_token = NULL;
        oxphp_fiber_drop_switch_value(&retval);

        if (UNEXPECTED(EG(exception))) {
            zend_clear_exception();
        }
    } while (!fiber->completed
             && fiber->suspend_reason == OXPHP_SUSPEND_NONE
             && fiber->zf->context.status == ZEND_FIBER_STATUS_SUSPENDED);

    /* One still suspended has either reached the loop's own park or is parked on
     * one of our suspend points short of it — a finally block waiting on a timer
     * or a socket, or the code a stopped unwind carried on into — where the
     * scheduler resumes it like any other. Marked completed there, it would be
     * handed the next request or task with this one still on its stack. One no
     * longer suspended at all never reached the loop's end, and is marked so the
     * scheduler does not wait for a resume that will never come. */
    if (fiber->zf->context.status != ZEND_FIBER_STATUS_SUSPENDED) {
        fiber->completed = true;
    }
    if (fiber->task_mode) {
        return;
    }
    oxphp_fiber_answer_failure();
    /* An application outcome, neutral for the breaker as an uncaught exception
     * is: the graceful exit unwound the request as PHP unwinds a Fiber it
     * destroys and left the engine where it was, and a fresh worker would run
     * the same code into the same refusals. Logged here, as nothing else says
     * why the request got its 500. Straight to the SAPI's logger for the reason
     * the breaker's line is: php_log_err() allocates when error_log names a
     * file. */
    fiber->handler_threw = true;
    char msg[160];
    snprintf(msg, sizeof(msg),
             "oxphp: worker %d ended a request that kept calling Fiber::suspend() "
             "on the server's fiber after %d refusals",
             oxphp_bridge_get_worker_id(), OXPHP_MAX_SUSPEND_REFUSALS);
    if (sapi_module.log_message != NULL) {
        sapi_module.log_message(msg, OXPHP_LOG_SERVER);
    }
}

/* The refusal is built here and thrown only inside the fiber it is delivered to.
 * The task scheduler refuses from the async worker's driver, which has no PHP
 * frame: zend_throw_error() there is a fatal instead of a throw, and with no
 * zend_try above the driver either, its bailout exits the process. */
static void oxphp_fiber_suspend_refusal(zval *err, const oxphp_request_fiber *fiber) {
    zend_class_entry *ce = oxphp_fiber_error_ce();
    if (!ce) {
        ce = zend_ce_error;
    }
    /* Created over the frame the fiber suspended from, because the engine takes
     * an exception's file, line and trace from the current frame when it
     * creates it, not when it throws it: over the scheduler's own they would
     * name the worker loop, or nothing on the driver. Suspending cut the
     * fiber's bottom frame loose from whoever resumed it, so the trace ends with
     * the function the fiber was started with (8.4.27 / 8.5.12
     * Zend/zend_fibers.c:753, :952). */
    zend_execute_data *scheduler_frame = EG(current_execute_data);
    EG(current_execute_data) = fiber->zf->execute_data;
    object_init_ex(err, ce);
    EG(current_execute_data) = scheduler_frame;

    zval message;
    ZVAL_STRING(&message, fiber->task_mode
        ? "Cannot suspend an OxPHP task fiber: the server drives it, not the caller"
        : "Cannot suspend an OxPHP request fiber: the server drives it, not the caller");
    zend_update_property_ex(ce, Z_OBJ_P(err), ZSTR_KNOWN(ZEND_STR_MESSAGE), &message);
    zval_ptr_dtor(&message);
}

static void oxphp_fiber_refuse_foreign_suspend(oxphp_request_fiber *fiber) {
    unsigned refusals = 0;
    while (!fiber->completed
           && fiber->suspend_reason == OXPHP_SUSPEND_NONE
           && fiber->zf->context.status == ZEND_FIBER_STATUS_SUSPENDED) {
        if (++refusals > OXPHP_MAX_SUSPEND_REFUSALS) {
            oxphp_fiber_end_after_refusals(fiber);
            return;
        }
        zval err;
        oxphp_fiber_suspend_refusal(&err, fiber);
        /* The fiber gets the only reference: the switch copies the object into
         * the transfer, and the engine throws that copy. One kept here could be
         * the last once the fiber is done with it — after the FiberError took an
         * exception it unwound through as its previous — and dropping it would
         * run what that frees, a destructor or a generator's finally block, on
         * this side: on the async worker's driver, with no frame to throw into. */
        GC_DELREF(Z_OBJ(err));

        zval retval;
        ZVAL_UNDEF(&retval);
        oxphp_fiber_resume_token = fiber;
        zend_fiber_resume_exception(fiber->zf, &err, &retval);
        oxphp_fiber_resume_token = NULL;
        oxphp_fiber_drop_switch_value(&retval);

        if (UNEXPECTED(EG(exception))) {
            zend_clear_exception();
        }
    }
}

/* Defined with the rest of the task scheduler. */
static void task_capture_exception(oxphp_request_fiber *fiber);
static void task_capture_fatal(oxphp_request_fiber *fiber);

/* The frame a fiber is started over where the scheduler has none of its own:
 * the async worker's driver. Internal, as the engine's own bottom frame of a
 * fiber is (zend_fiber_function, Zend/zend_fibers.c). */
static zend_function oxphp_fiber_start_function = { ZEND_INTERNAL_FUNCTION };

/* Ends the request or task whose fiber was started and never ran its loop. The
 * engine threw why: it could not allocate the fiber a stack, or the call the
 * fiber is started with was refused — on PHP 8.6 for a stack no larger than
 * zend.reserved_stack_size, and on every version where starting the fiber took
 * the thread past memory_limit, in which case the exception is the one exit()
 * raises and the error is already reported. A task takes it as its outcome. A
 * request has no code of its own running yet to hand it to, and its response
 * says nothing of the cause, so it is logged. Either way it is then dropped
 * whole: left pending, it would reach the next request or task the scheduler
 * runs, or the code after the worker loop.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute_API.c
 *       zend_call_function(), Zend/zend_fibers.c zend_fiber_execute() */
static void oxphp_fiber_start_refused(oxphp_request_fiber *fiber) {
    fiber->completed = true;
    fiber->handler_failed = true;
    fiber->failure_source = "fiber would not start";

    zend_object *ex = EG(exception);
    const bool threw = ex != NULL && !zend_is_unwind_exit(ex);
    if (fiber->task_mode) {
        if (threw) {
            task_capture_exception(fiber);
        } else {
            task_capture_fatal(fiber);
        }
    } else {
        oxphp_fiber_answer_failure();
        const char *why = oxphp_engine_reported_oom() ? "out of memory" : "(no message)";
        if (threw) {
            zval rv;
            zval *msg_zv = zend_read_property(ex->ce, ex, "message", sizeof("message") - 1, 1, &rv);
            if (msg_zv && Z_TYPE_P(msg_zv) == IS_STRING) {
                why = Z_STRVAL_P(msg_zv);
            }
        }
        char msg[256];
        snprintf(msg, sizeof(msg), "oxphp: worker %d request fiber would not start: %s",
                 oxphp_bridge_get_worker_id(), why);
        /* As the breaker's line in oxphp_scheduler_finalize_fiber(), and for
         * the same reasons: warn level, and in the server log. */
        oxphp_log_server(msg);
    }
    oxphp_discard_pending_exception();
}

/* The Fiber object a request or task runs as. Its C stack and VM stack are
 * allocated by zend_fiber_start on first entry, from oxphp_fiber_enter — not
 * here. create_object has no failure to handle: past memory_limit the allocator
 * hands out the memory all the same, and the engine reports the error later
 * (8.4.29, 8.5.14, 8.6.1). */
static void oxphp_fiber_make_object(oxphp_request_fiber *fiber) {
    fiber->zf = (zend_fiber *)zend_ce_fiber->create_object(zend_ce_fiber);
    oxphp_fiber_loop_fci(&fiber->zf->fci, &fiber->zf->fci_cache);
    fiber->saved_stack_base = NULL;
    fiber->saved_stack_limit = NULL;
}

static void oxphp_fiber_release(oxphp_request_fiber *fiber);

/* Takes a fiber off the free list, NULL for none. One the engine switched into
 * and whose loop never ran, or was left, is dead and cannot be entered again: it
 * gets a new object. One it had no stack for was never switched into, and is
 * started again as it is. */
static oxphp_request_fiber *oxphp_fiber_take_free(oxphp_fiber_scheduler *sched) {
    oxphp_request_fiber *fiber = sched->free_list;
    if (fiber == NULL) {
        return NULL;
    }
    sched->free_list = fiber->next;
    if (UNEXPECTED(fiber->zf->context.status == ZEND_FIBER_STATUS_DEAD)) {
        oxphp_fiber_release(fiber);
        oxphp_fiber_make_object(fiber);
    }
    return fiber;
}

void oxphp_fiber_enter(oxphp_request_fiber *fiber, zval *value) {
    zval retval;
    ZVAL_UNDEF(&retval);

    if (fiber->zf->context.status == ZEND_FIBER_STATUS_INIT) {
        /* First entry allocates the C stack and the VM stack and runs the loop
         * up to its first park. The handoff is read on the handler's first
         * line. */
        oxphp_fiber_starting = fiber;
        oxphp_fiber_resume_token = fiber;
        oxphp_fiber_stack_size_live = EG(fiber_stack_size);
        EG(fiber_stack_size) = fiber->owner_sched->fiber_stack_size;

        /* A stack the engine cannot allocate is thrown. Over no frame at all
         * the throw is a fatal error, and the driver has no zend_try to catch
         * its bailout: the process exits. Over an internal frame it is only
         * left pending. The engine's backtrace stops at a zeroed internal
         * frame with nothing below it, so a trace taken in the fiber's first
         * slice reads the same with it as without. */
        zend_execute_data *caller_frame = EG(current_execute_data);
        zend_execute_data start_frame;
        if (caller_frame == NULL) {
            memset(&start_frame, 0, sizeof(start_frame));
            start_frame.func = &oxphp_fiber_start_function;
            EG(current_execute_data) = &start_frame;
        }
        zend_fiber_start(fiber->zf, &retval);
        oxphp_fiber_resume_token = NULL;
        /* The loop takes the handoff on its first line. Asked of that, not of
         * what zend_fiber_start answers: it answers SUCCESS once the switch was
         * made, and the engine may have refused the call on the other side. */
        const bool refused = oxphp_fiber_starting != NULL;
        if (UNEXPECTED(refused)) {
            oxphp_fiber_starting = NULL;
            EG(fiber_stack_size) = oxphp_fiber_stack_size_live;
            /* Still over the start frame: dropping the exception can run a
             * destructor, and one that throws over no frame exits as above. */
            oxphp_fiber_start_refused(fiber);
        }
        EG(current_execute_data) = caller_frame;
        if (UNEXPECTED(refused)) {
            /* Where it ran out of memory the engine's note of that still stands:
             * every window and every switch into a fiber lifts it first. */
            return;
        }
    } else {
        oxphp_fiber_resume_token = fiber;
        zend_fiber_resume(fiber->zf, value, &retval);
        oxphp_fiber_resume_token = NULL;
    }

    oxphp_fiber_drop_switch_value(&retval);

    /* The loop catches everything a handler can throw, so an exception arriving
     * here is the fiber itself unwinding (destruction, bailout forwarding). The
     * scheduler has no PHP frame to unwind into, so report and clear rather than
     * leaving it pending for whatever runs next. */
    if (UNEXPECTED(EG(exception))) {
        zend_clear_exception();
    }

    oxphp_fiber_refuse_foreign_suspend(fiber);
}

int oxphp_fiber_park(oxphp_request_fiber *fiber) {
    for (;;) {
        /* A destroyed fiber must not park again — zend_fiber_suspend asserts on
         * it, and the caller's contract is to unwind instead. */
        if (UNEXPECTED(fiber->zf->flags & ZEND_FIBER_FLAG_DESTROYED)) {
            return -1;
        }

        zval retval;
        ZVAL_UNDEF(&retval);
        zend_fiber_suspend(fiber->zf, NULL, &retval);
        zval_ptr_dtor(&retval);

        /* Destruction is the one wake that does not come from the scheduler and
         * still has to be obeyed: it flags the fiber, then resumes it with a
         * graceful exit pending. Report it to the caller, which returns to PHP
         * at once and lets the VM unwind. */
        if (UNEXPECTED(fiber->zf->flags & ZEND_FIBER_FLAG_DESTROYED)) {
            return -1;
        }

        if (EXPECTED(oxphp_fiber_resume_token == fiber)) {
            oxphp_fiber_resume_token = NULL;

            /* A resume that carries an exception leaves it pending here. */
            if (UNEXPECTED(EG(exception))) {
                return -1;
            }

            return 0;
        }

        /* Woken by userland: something got hold of this request's own \Fiber
         * object and resumed or threw into it. The request's state was never
         * re-installed for that wake and nothing in the scheduler is waiting on
         * it, so obeying it would run the rest of this request on whatever state
         * the resumer happened to have — and would leave the scheduler resuming
         * a fiber that has already moved on. Refuse: drop whatever was
         * delivered, hand the resumer the error, and park again for the
         * scheduler that is actually driving this request. */
        if (EG(exception)) {
            zend_clear_exception();
        }
        zend_throw_error(oxphp_fiber_error_ce(),
                         "Cannot resume an OxPHP request fiber from userland");
    }
}

/* ─── Scheduler Init / Destroy ─────────────────────────── */

/* Fiber ids, per thread rather than per scheduler: a worker can run one
 * scheduler after another, and an id has to keep telling a request or task apart
 * after its scheduler is gone — a pooled PDO handle kept in a static remembers
 * which one last used it. */
static __thread uint64_t oxphp_next_fiber_id = 1;

__thread uint32_t oxphp_schedulers_on_thread = 0;

/* The calls of the error handler made where no request or task is running: by a
 * destructor the scheduler's own frame runs. */
static __thread oxphp_error_handler_calls oxphp_error_handler_calls_of_nobody;

void oxphp_scheduler_init(oxphp_fiber_scheduler *sched) {
    memset(sched, 0, sizeof(*sched));
    sched->epfd = -1;
    sched->timer_fd = -1;
    sched->fiber_stack_size = EG(fiber_stack_size);
    sched->on_thread = true;
    if (oxphp_schedulers_on_thread++ == 0) {
        /* What a script a fatal ended leaves here went with its heap. */
        memset(&oxphp_error_handler_calls_of_nobody, 0, sizeof(oxphp_error_handler_calls_of_nobody));
        oxphp_failed_load_count = 0;
        memset(oxphp_linked_from, 0, sizeof(oxphp_linked_from));
        memset(&oxphp_tick_functions_unowned, 0, sizeof(oxphp_tick_functions_unowned));
        oxphp_vm_stack_save(&oxphp_scheduler_mark);
        oxphp_tick_functions_outside_note();
    }
    pthread_sigmask(SIG_SETMASK, NULL, &oxphp_thread_signals);
    oxphp_fiber_error_handler_changed();
}

void oxphp_scheduler_release_thread(oxphp_fiber_scheduler *sched) {
    if (sched->on_thread) {
        sched->on_thread = false;
        if (--oxphp_schedulers_on_thread == 0) {
            oxphp_tick_functions_outside_forget();
        }
    }
}

/* Give up an output handler stack outright — the handlers, the buffers holding
 * what was written into them, and the stack itself — without running one of
 * them. What php_output_deactivate does at the end of a request, minus the
 * header flush, for a stack whose request is gone: a fiber torn down while
 * parked. Ending them instead would mean writing a dead request's content into
 * whatever response is current.
 *
 * A zeroed stack — a fiber that never parked one — passes through untouched. */
static void oxphp_output_stack_free(zend_stack *handlers) {
    php_output_handler **handler;

    while ((handler = zend_stack_top(handlers)) != NULL) {
        zend_stack_del_top(handlers);
        php_output_handler_free(handler);
    }
    zend_stack_destroy(handlers);
    zend_stack_init(handlers, sizeof(php_output_handler *));
}

/* ─── The engine's cells for a call in progress ────────────
 *
 * The header callback (SG(callback_func), SG(send_header_fcc) from PHP 8.6)
 * belongs to a request: the engine runs it in the headers of
 * whichever request is sending them. A request takes it with it when it parks
 * and gets it back as it resumes; see header_callback in oxphp_fiber_php_state.
 *
 * So does the engine's table of the class names whose autoloaders are running
 * (EG(in_autoload), EG(autoload_current_classnames) from PHP 8.6). A lookup
 * that finds the name there answers "not found" without calling them, which is
 * what keeps an autoloader from loading its own class again; for that it has to
 * reach every stack the request or task runs on, a Fiber the application
 * starts and the one the engine runs the garbage collector's destructors in
 * whenever a fiber is running, as a request's or task's always is. Left on the
 * thread, the names of one suspended inside an autoloader would fail the lookup
 * of that class by every other request or task on the thread until it resumed;
 * see autoloading in oxphp_fiber_php_state.
 *
 * BG(serialize_lock) with BG(serialize) and BG(unserialize),
 * BG(user_compare_fci) with its cache, and FG(user_stream_current_filename) with
 * PG(in_user_include) belong to a stack. In them the engine counts the
 * serialize() and unserialize() calls open on the running stack, with the table
 * those calls share, keeps the comparator of the sort in progress, which it reads
 * for every comparison, and names the stream a userland wrapper is opening, with
 * whether it is for an include. There is one set per thread, and every fiber — a
 * request's, a task's, or one the application started — is a stack of its own, so
 * each fiber keeps its set while it is switched out.
 * Left to what runs in the meantime, the set of a fiber suspended inside such a
 * call would be read as that code's own: a call that finds a count open and no
 * lock held shares the suspended call's table and resolves back-references
 * against its values, a sort resumed while another is suspended in the middle
 * of its own compares with that one's comparator, and the suspended call,
 * ending on a count that is not its own, can take it below zero, after which
 * the next call gets no table at all. An open of the stream already being opened
 * is refused as a recursion, and under an include through a wrapper registered as
 * a local one so is every remote stream, as allow_url_include would refuse it.
 *
 * The state of the compile or scan a stack is in the middle of goes with the set, and
 * the errors PHP has recorded there and not displayed yet.
 *
 * A fatal ends the calls without their returning, and leaves them counted open,
 * their names in the table, the mark of an include, and the stream named by memory
 * that has been freed, which only 8.4 takes back, and only for stream_open() itself.
 * Every recovery puts the cells back to what its mark found
 * (oxphp_call_cells_return_to()), and so does the release of a request's session,
 * which still runs the save handler and destructors after a bailout of its own. A
 * bailout swallowed anywhere else leaves them as it found them, for the next
 * recovery.
 * SYNC: php-src/ext/standard/var.c php_var_serialize_init(),
 *       ext/standard/var_unserializer.re php_var_unserialize_init(),
 *       ext/standard/array.c PHP_ARRAY_CMP_FUNC_BACKUP(),
 *       main/streams/userspace.c user_wrapper_opener(), user_wrapper_opendir(),
 *       main/streams/streams.c php_stream_locate_url_wrapper(),
 *       Zend/zend_execute_API.c zend_lookup_class_ex(),
 *       Zend/zend_gc.c zend_gc_collect_cycles() */

/* The output buffers a request or a task waits with, the note of the handler it waits
 * inside included. On the thread, the next one's would be opened on them and ended from
 * them: PHP frees the buffer it ended and takes the topmost off, whichever that is.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 main/output.c php_output_stack_pop() */
static void oxphp_output_stack_park(oxphp_request_fiber *fiber) {
    fiber->php_state.ob_handlers = OG(handlers);
    fiber->php_state.ob_active = OG(active);
    fiber->php_state.ob_running = OG(running);
    zend_stack_init(&OG(handlers), sizeof(php_output_handler *));
    OG(active) = NULL;
    OG(running) = NULL;
}

/* Over a stack with no buffer on it. One that a destructor run as a task ended has
 * opened there is lost. */
static void oxphp_output_stack_unpark(oxphp_request_fiber *fiber) {
    zend_stack_destroy(&OG(handlers));
    OG(handlers) = fiber->php_state.ob_handlers;
    OG(active) = fiber->php_state.ob_active;
    OG(running) = fiber->php_state.ob_running;
    zend_stack_init(&fiber->php_state.ob_handlers, sizeof(php_output_handler *));
    fiber->php_state.ob_active = NULL;
    fiber->php_state.ob_running = NULL;
}

/* Move the thread's header callback into `dst`, leaving none registered. */
static void oxphp_header_callback_take(oxphp_header_callback *dst) {
#if PHP_VERSION_ID >= 80600
    *dst = SG(send_header_fcc);
    SG(send_header_fcc) = empty_fcall_info_cache;
#else
    ZVAL_COPY_VALUE(dst, &SG(callback_func));
    ZVAL_UNDEF(&SG(callback_func));
#endif
}

/* Install `src` over what stands, which is overwritten unreleased (see
 * oxphp_fiber_release_what_stands()), leaving `src` empty. */
static void oxphp_header_callback_put(oxphp_header_callback *src) {
#if PHP_VERSION_ID >= 80600
    SG(send_header_fcc) = *src;
    *src = empty_fcall_info_cache;
#else
    ZVAL_COPY_VALUE(&SG(callback_func), src);
    ZVAL_UNDEF(src);
#endif
}

/* Let go of `cb` and leave it empty. Can run a destructor. */
static void oxphp_header_callback_drop(oxphp_header_callback *cb) {
#if PHP_VERSION_ID >= 80600
    if (ZEND_FCC_INITIALIZED(*cb)) {
        zend_fcc_dtor(cb);
    }
#else
    zval_ptr_dtor(cb);
    ZVAL_UNDEF(cb);
#endif
}

/* Let go of a header callback still registered. Taken off the thread first: a
 * destructor that letting go of it runs may register another. */
static void oxphp_fiber_release_header_callback(void) {
    oxphp_header_callback held;

    oxphp_header_callback_take(&held);
    oxphp_header_callback_drop(&held);
}

/* zlib's globals, private to it. compression_coding is the coding the client of
 * the request accepts, read from its Accept-Encoding the first time a zlib
 * handler asks and kept until zlib's request startup clears it; ob_gzhandler is
 * the stream ob_gzhandler() called as a function compresses into, freed by
 * zlib's request shutdown.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/zlib/php_zlib.h, zlib.c */
typedef struct {
    zend_long output_compression;
    zend_long output_compression_level;
    char *output_handler;
    void *ob_gzhandler;
    zend_long output_compression_default;
    bool handler_registered;
    int compression_coding;
} oxphp_zlib_globals;

/* NULL without the extension, or with globals of another size. Looked up once
 * per thread: a park and a resume ask too. */
static const zend_module_entry *oxphp_zlib_module(void) {
    static __thread const zend_module_entry *zlib;
    static __thread bool looked_up;

    if (!looked_up) {
        looked_up = true;
        zlib = zend_hash_str_find_ptr(&module_registry, ZEND_STRL("zlib"));
        if (zlib != NULL && (zlib->globals_size != sizeof(oxphp_zlib_globals)
                || zlib->request_startup_func == NULL || zlib->request_shutdown_func == NULL)) {
            zlib = NULL;
        }
    }
    return zlib;
}

static oxphp_zlib_globals *oxphp_zlib_globals_of(const zend_module_entry *zlib) {
    return TSRMG_BULK(*zlib->globals_id_ptr, oxphp_zlib_globals *);
}

/* Free a stream of ob_gzhandler()'s that is not the thread's, through zlib's
 * request shutdown, the only code that knows how. That shutdown also forgets
 * whether a zlib handler was started, which is put back. */
static void oxphp_zlib_free_stream(const zend_module_entry *zlib, void *stream) {
    oxphp_zlib_globals *globals = oxphp_zlib_globals_of(zlib);
    void *standing = globals->ob_gzhandler;
    bool registered = globals->handler_registered;

    globals->ob_gzhandler = stream;
    zlib->request_shutdown_func(zlib->type, zlib->module_number);
    globals->ob_gzhandler = standing;
    globals->handler_registered = registered;
}

/* Run zlib's request startup for the request starting on this thread, which the
 * engine runs once per request and a worker once, at boot: it forgets the coding
 * the last client accepted, and starts the compression zlib.output_compression
 * asks for when this client accepts it. After the request's $_SERVER is in
 * place, which it reads Accept-Encoding from. */
static void oxphp_fiber_start_request_zlib(void) {
    const zend_module_entry *zlib = oxphp_zlib_module();
    if (zlib != NULL) {
        zlib->request_startup_func(zlib->type, zlib->module_number);
    }
}

static void oxphp_fiber_park_zlib(oxphp_request_fiber *fiber) {
    const zend_module_entry *zlib = oxphp_zlib_module();
    if (zlib == NULL) {
        return;
    }
    oxphp_zlib_globals *globals = oxphp_zlib_globals_of(zlib);
    fiber->php_state.zlib_coding = globals->compression_coding;
    fiber->php_state.zlib_output_compression = globals->output_compression;
    fiber->php_state.zlib_ob_gzhandler = globals->ob_gzhandler;
    globals->compression_coding = 0;
    globals->ob_gzhandler = NULL;
}

/* A stream standing on the thread is a finished request's: one parked or
 * running would have taken its own along. */
static void oxphp_fiber_unpark_zlib(oxphp_request_fiber *fiber) {
    const zend_module_entry *zlib = oxphp_zlib_module();
    if (zlib == NULL) {
        return;
    }
    oxphp_zlib_globals *globals = oxphp_zlib_globals_of(zlib);
    void *finished = globals->ob_gzhandler;
    globals->ob_gzhandler = NULL;
    if (finished != NULL) {
        oxphp_zlib_free_stream(zlib, finished);
    }
    globals->compression_coding = fiber->php_state.zlib_coding;
    globals->output_compression = fiber->php_state.zlib_output_compression;
    globals->ob_gzhandler = fiber->php_state.zlib_ob_gzhandler;
    fiber->php_state.zlib_ob_gzhandler = NULL;
}

static void oxphp_fiber_drop_zlib(oxphp_request_fiber *fiber) {
    void *parked = fiber->php_state.zlib_ob_gzhandler;
    const zend_module_entry *zlib;

    fiber->php_state.zlib_ob_gzhandler = NULL;
    if (parked != NULL && (zlib = oxphp_zlib_module()) != NULL) {
        oxphp_zlib_free_stream(zlib, parked);
    }
}

/* The bits of OG(flags) that belong to a request rather than the thread, which
 * upstream's php_output_activate() clears for every request: ob_implicit_flush(),
 * and whether output has been written and sent. zlib reads the last and refuses
 * a change to zlib.output_compression once it is set — the change a
 * Content-Length header makes too (PHP 8.4, 8.5). */
#define OXPHP_OUTPUT_REQUEST_FLAGS \
    (PHP_OUTPUT_IMPLICITFLUSH | PHP_OUTPUT_WRITTEN | PHP_OUTPUT_SENT)

void oxphp_reset_request_cells(void) {
    /* _nogc: a collection started here would run destructors of garbage in the
     * middle of putting a request in place, and an array of strings cannot be
     * part of a cycle. */
    zval_ptr_dtor_nogc(&BG(last_http_headers));
    ZVAL_UNDEF(&BG(last_http_headers));
    if (BG(strtok_string)) {
        zend_string_release(BG(strtok_string));
        BG(strtok_string) = NULL;
    }
    BG(strtok_last) = NULL;
    BG(strtok_len) = 0;
    if (OG(output_start_filename)) {
        zend_string_release(OG(output_start_filename));
        OG(output_start_filename) = NULL;
    }
    OG(output_start_lineno) = 0;
    /* All off, as the fast path's php_output_activate() leaves them. The
     * implicit_flush directive turns implicit flush back on as the request
     * starts, in oxphp_fiber_start_request_output(). */
    OG(flags) &= ~OXPHP_OUTPUT_REQUEST_FLAGS;
    /* What stat() and lstat() last looked up, which the engine's request
     * shutdown empties (RSHUTDOWN(filestat)), so that a request reads a file as
     * it is rather than as an earlier request on the thread found it. Left
     * standing across a park: it holds what the file system said, not what the
     * request did. The realpath cache stays, as the engine keeps it from one
     * request to the next. */
    php_clear_stat_cache(0, NULL, 0);
    /* And what zlib keeps for the request before, through zlib's request
     * shutdown, which the engine runs as a request ends: the stream
     * ob_gzhandler() as a function compressed into, and whether a zlib handler
     * was started, which its request startup reads. A parked request has taken
     * its stream along. The coding too: zlib's request startup clears it only
     * once $_SERVER is in place, and a bailout before then sends the error page
     * through the output_handler buffer already open, which would compress it
     * for the client before. */
    const zend_module_entry *zlib = oxphp_zlib_module();
    if (zlib != NULL) {
        zlib->request_shutdown_func(zlib->type, zlib->module_number);
        oxphp_zlib_globals_of(zlib)->compression_coding = 0;
    }
}

/* Open a request's output as php_request_startup() does, which a worker runs
 * once, at boot: a buffer with the handler output_handler names, or else a
 * default buffer of output_buffering bytes, or else unbuffered output that
 * implicit_flush flushes on every write. Called inside the request's fiber,
 * above the level its end ends down to, so the end flushes the buffer into the
 * response.
 *
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 main/main.c php_request_startup() */
static void oxphp_fiber_start_request_output(void) {
#if PHP_VERSION_ID >= 80600
    if (PG(output_handler)) {
        zval oh;

        ZVAL_STR(&oh, zend_string_dup(PG(output_handler), false));
#else
    if (PG(output_handler) && PG(output_handler)[0]) {
        zval oh;

        ZVAL_STRING(&oh, PG(output_handler));
#endif
        php_output_start_user(&oh, 0, PHP_OUTPUT_HANDLER_STDFLAGS);
        zval_ptr_dtor(&oh);
    } else if (PG(output_buffering)) {
        php_output_start_user(NULL, PG(output_buffering) > 1 ? PG(output_buffering) : 0,
                              PHP_OUTPUT_HANDLER_STDFLAGS);
    } else if (PG(implicit_flush)) {
        php_output_set_implicit_flush(1);
    }
}

/* Take the class names a request or task is autoloading off the thread as it
 * parks, each held by a reference of its own, outside the request heap, in the
 * order the engine added them: oxphp_call_cells_return_to() reads that order
 * once they are back. Emptying the thread's table frees nothing, since every
 * name is still referenced from here, and the table keeps its storage for
 * whatever runs in the window. */
static void oxphp_fiber_park_autoloading(oxphp_request_fiber *fiber) {
    ZEND_ASSERT(fiber->php_state.autoloading == NULL);
    uint32_t count = oxphp_in_autoload_count();

    if (count == 0) {
        return;
    }
    HashTable *names = oxphp_in_autoload();
    zend_string **kept = pemalloc(sizeof(*kept) * count, 1);
    zend_string *name;
    uint32_t i = 0;

    ZEND_HASH_MAP_FOREACH_STR_KEY(names, name) {
        kept[i++] = zend_string_copy(name);
    } ZEND_HASH_FOREACH_END();
    zend_hash_clean(names);
    fiber->php_state.autoloading = kept;
    fiber->php_state.autoloading_count = count;
}

/* And install them over what stands as it resumes. What stands there is no
 * running request's or task's: one that parked took its names with it, and one
 * that ended deleted its own or had them taken back by its recovery. What is
 * left — by a bailout swallowed in between, or by a Fiber that one left
 * suspended inside an autoloader — is nobody's to keep. */
static void oxphp_fiber_unpark_autoloading(oxphp_request_fiber *fiber) {
    HashTable *names = oxphp_in_autoload();

    if (names != NULL) {
        zend_hash_clean(names);
    }
    if (fiber->php_state.autoloading == NULL) {
        return;
    }
    /* Allocated by the lookups that added these names, and freed only as the
     * executor shuts down. */
    ZEND_ASSERT(names != NULL);
    for (uint32_t i = 0; i < fiber->php_state.autoloading_count; i++) {
        zend_hash_add_empty_element(names, fiber->php_state.autoloading[i]);
        zend_string_release(fiber->php_state.autoloading[i]);
    }
    pefree(fiber->php_state.autoloading, 1);
    fiber->php_state.autoloading = NULL;
    fiber->php_state.autoloading_count = 0;
}

/* And let go of them for a request torn down while parked. */
static void oxphp_fiber_drop_autoloading(oxphp_request_fiber *fiber) {
    if (fiber->php_state.autoloading == NULL) {
        return;
    }
    for (uint32_t i = 0; i < fiber->php_state.autoloading_count; i++) {
        zend_string_release(fiber->php_state.autoloading[i]);
    }
    pefree(fiber->php_state.autoloading, 1);
    fiber->php_state.autoloading = NULL;
    fiber->php_state.autoloading_count = 0;
}

/* Leave the running stack counting no serialize() or unserialize() call open,
 * running no sort and opening no stream: a stack switched in with no set kept, or
 * one starting a request or task whose predecessor's calls have all ended. Their
 * tables are not destroyed, because destroying the unserialize() one runs the
 * __unserialize() and __wakeup() calls it deferred; they are given up, and stay
 * until the thread exits. Without an index every fiber shares the thread's
 * cells, so what stands can be a suspended fiber's call, still open: left as
 * PHP leaves it. */
static void oxphp_call_cells_reset(void) {
    if (oxphp_call_cells_slot < 0) {
        return;
    }
    BG(serialize_lock) = 0;
    BG(serialize).data = NULL;
    BG(serialize).level = 0;
    BG(unserialize).data = NULL;
    BG(unserialize).level = 0;
    BG(user_compare_fci) = empty_fcall_info;
    BG(user_compare_fci_cache) = empty_fcall_info_cache;
    FG(user_stream_current_filename) = NULL;
    PG(in_user_include) = false;
}

static bool oxphp_call_cells_open(bool in_include) {
    return in_include
        || oxphp_compiler_outermost != NULL
        || oxphp_ini_scan_outermost != NULL
        || BG(serialize_lock) != 0
        || BG(serialize).data != NULL || BG(serialize).level != 0
        || BG(unserialize).data != NULL || BG(unserialize).level != 0
        || BG(user_compare_fci).size != 0
        || BG(user_compare_fci_cache).function_handler != NULL
        || FG(user_stream_current_filename) != NULL;
}

/* The engine does not promise to zero the memory a context is made in. */
static void oxphp_call_cells_init(zend_fiber_context *context) {
    context->reserved[oxphp_call_cells_slot] = NULL;
}

/* The set of the stack switched out goes with it, and the set of the one
 * switched in comes back: none, for a fiber never switched out with a call
 * open. Kept outside the request heap: an allocation there that crossed
 * memory_limit would queue the engine's delayed out-of-memory error, which the
 * fiber switched in raises at its next function call or VM interrupt.
 * SYNC: php-src/Zend/zend_alloc.c zend_mm_delayed_verror(), zend_handle_delayed_oom() */
static void oxphp_call_cells_switch(zend_fiber_context *from, zend_fiber_context *to) {
    oxphp_stack_cells *kept = to->reserved[oxphp_call_cells_slot];
    bool in_include = PG(in_user_include);
    /* A Fiber resumed inside an include's open runs as part of it, with the mark lent to
     * it for as long as its resumer waits. Not the name: the Fiber can keep it in a C
     * local past the string that is in. */
    const bool lent = in_include && to->kind == zend_ce_fiber && zend_fiber_from_context(to)->caller == from;
    if (in_include && !lent && kept != NULL && kept->calls.in_user_include) {
        in_include = PG(in_user_include) = false;
    }
    const bool open = oxphp_call_cells_open(in_include) || oxphp_errors_are_recorded()
                      || oxphp_errors_set_aside != NULL;

    ZEND_ASSERT(from->reserved[oxphp_call_cells_slot] == NULL);
    if (open) {
        oxphp_stack_cells *cells = pemalloc(sizeof(*cells), 1);
        oxphp_call_cells_copy_out(&cells->calls);
        memset(&cells->recorded, 0, sizeof(cells->recorded));
        oxphp_recorded_errors_swap(&cells->recorded);
        oxphp_compiler_cells_out(&cells->compiler);
        cells->ini_scan = oxphp_ini_scan_outermost;
        if (oxphp_ini_scan_outermost != NULL) {
            oxphp_ini_scan_swap(oxphp_ini_scan_outermost);
            oxphp_ini_scan_outermost = NULL;
        }
        from->reserved[oxphp_call_cells_slot] = cells;
    }

    if (kept != NULL) {
        to->reserved[oxphp_call_cells_slot] = NULL;
        oxphp_call_cells_copy_in(&kept->calls);
        oxphp_recorded_errors_swap(&kept->recorded);
        oxphp_compiler_cells_in(&kept->compiler);
        oxphp_ini_scan_outermost = kept->ini_scan;
        if (oxphp_ini_scan_outermost != NULL) {
            oxphp_ini_scan_swap(oxphp_ini_scan_outermost);
        }
        pefree(kept, 1);
    } else if (open) {
        /* Not when they are empty as it is: each of them is a call to reach the
         * thread's globals, on every switch. */
        oxphp_call_cells_reset();
    }
    if (lent) {
        PG(in_user_include) = true;
    }
}

/* A set still kept here is that of a fiber that died inside a call — a fatal
 * in it — and was switched out one last time with the call open. Given up as
 * oxphp_call_cells_reset() gives one up. A fiber freed without being destroyed,
 * its unwind skipped as after a fatal, never reaches here, and its set stays
 * allocated. */
static void oxphp_call_cells_destroy(zend_fiber_context *context) {
    oxphp_stack_cells *kept = context->reserved[oxphp_call_cells_slot];

    if (kept != NULL) {
        context->reserved[oxphp_call_cells_slot] = NULL;
        oxphp_recorded_errors_swap(&kept->recorded);
        oxphp_recorded_errors_drop();
        while (oxphp_errors_set_aside != NULL) {
            oxphp_recorded_errors_swap(oxphp_errors_set_aside);
            oxphp_recorded_errors_drop();
        }
        oxphp_recorded_errors_swap(&kept->recorded);
        pefree(kept, 1);
    }
}

/* Without an index the cells stay the thread's, shared by every fiber on it, as
 * PHP itself keeps them. */
static void oxphp_call_cells_minit(void) {
    oxphp_call_cells_slot = zend_get_resource_handle("oxphp");
    oxphp_code_slot = oxphp_call_cells_slot;
    if (oxphp_call_cells_slot >= 0) {
        zend_observer_fiber_init_register(oxphp_call_cells_init);
        zend_observer_fiber_switch_register(oxphp_call_cells_switch);
        zend_observer_fiber_destroy_register(oxphp_call_cells_destroy);
    }
}

/* ─── Ownership of the request body ────────────────────────────
 *
 * Worker mode closes the buffered body by hand where the request ends, because
 * the resource list that closes it in every other SAPI belongs to the worker
 * rather than to the request. What it may NOT do is close it by address.
 *
 * The body is a registered stream like any other, so `get_resources('stream')`
 * hands the script a full handle to it — a counted reference of its own
 * (Z_ADDREF_P on every element it returns, php-src
 * Zend/zend_builtin_functions.c), which the script may close like any other.
 * That frees the php_stream while SG(request_info).request_body goes on
 * naming the block, and the end of the request then closes whatever now lives
 * there. One fclose() on its own shows nothing: the second free lands in
 * _php_stream_free()'s in_free guard, which reads freed-but-unreused memory and
 * returns. It becomes a corrupted heap as soon as the block is reused, and what
 * is destroyed then is a stream the script opened and is still holding.
 *
 * Checking the address against EG(regular_list) does not answer this — measured,
 * not assumed: after the free and one allocation the address belongs to a NEW
 * stream, so the check finds it and reports the body as live. Identity by
 * address is not identity.
 *
 * So ownership is held by the resource instead, with a reference of our own.
 * A resource closed from userland keeps its slot in the list (fclose() passes
 * PHP_STREAM_FREE_KEEP_RSRC) and is marked closed rather than reused —
 * zend_resource_dtor() sets type -1 and ptr NULL — so the pair below is a
 * truthful liveness test whatever userland did to the stream, fclose() and
 * pclose() alike. The reference is what keeps the zend_resource itself from
 * being freed and its handle from being recycled underneath the test. */

/* The resource of the body SG(request_info).request_body names, or NULL when
 * this thread owns no body. Thread-local like SG() itself, and parked with the
 * fiber (php_state.request_body_res) for the same reason the body pointer is. */
static __thread zend_resource *oxphp_owned_body_res = NULL;

/* The request whose body state — SG(), the claim, its superseded parses —
 * stands on the thread with no request current: from the install at its
 * resume, and from the end of each of its slices, until a park takes the state
 * back off the thread or oxphp_scheduler_finalize_fiber() releases its parses.
 * What runs in those windows is that request's to answer for: a destructor an
 * ini handler drops as the state is put back, a session handler let go of as a
 * slice ends, a filter's onClose() as its php://input streams close. */
static __thread oxphp_request_fiber *oxphp_installed_fiber = NULL;

/* The request the body state on the thread belongs to: the one running, or the
 * one whose state stands with none running. NULL when it belongs to no
 * request. */
static oxphp_request_fiber *oxphp_body_owner(void) {
    oxphp_request_fiber *self = oxphp_current_fiber;
    if (self != NULL) {
        return self->task_mode ? NULL : self;
    }
    return oxphp_installed_fiber;
}

/* The stream `res` names, or NULL if it no longer names one. */
static php_stream *oxphp_live_body_of(zend_resource *res) {
    if (res == NULL || res->type != php_file_le_stream() || res->ptr == NULL) {
        return NULL;
    }
    return (php_stream *) res->ptr;
}

/* Give back the reference in `slot`. Never closes anything, whatever the state of
 * the resource, and leaves the reference the body was registered with standing
 * (see oxphp_release_body()). */
static void oxphp_drop_body_res(zend_resource **slot) {
    if (*slot != NULL) {
        zend_list_delete(*slot);
        *slot = NULL;
    }
}

/* A claim found standing where a request is being installed — PHP run between
 * requests made it after the last release of what belongs to no request — and
 * which cannot be released there, since that runs the body's filters. Set aside
 * for the next such release instead of dropped: dropped, its stream would stay
 * open until the worker exits. One at a time; a second is dropped. */
static __thread zend_resource *oxphp_stray_body_res = NULL;

static void oxphp_set_aside_body_res(zend_resource **slot) {
    if (oxphp_stray_body_res == NULL) {
        oxphp_stray_body_res = *slot;
        *slot = NULL;
    } else {
        oxphp_drop_body_res(slot);
    }
}

/* Take ownership of whatever SG(request_info).request_body names now.
 *
 * Called from the points at which a body has just been created and userland has
 * not run since: the per-request input rebuild, and the hooks below — the SAPI's
 * read_post callback, its default post reader and the php:// wrapper's opener.
 * Idempotent, and the common case is that the body is already the one we hold.
 *
 * A body that replaces one we own is adopted in its place, and the one it
 * replaced is kept for the end of the request rather than closed. php-src
 * reassigns SG(request_info).request_body without freeing what stands there
 * (main/SAPI.c, sapi_read_standard_form_data), which a second parse in one
 * request — userland request_parse_body() — makes reachable, and a php://input
 * handle opened before it goes on reading the replaced body.
 *
 * In the classic mode the engine's request shutdown closes the bodies with the
 * resource list and then frees every zend_resource in it whatever references
 * it holds (Zend/zend_list.c list_entry_destructor, 8.4.28 / 8.5.13 / 8.6.0).
 * There the claim only tells a closed body from one that is not
 * (oxphp_forget_closed_body()): the one standing as the request ends is
 * forgotten rather than given back, and a body it moves off is left to that
 * shutdown.
 *
 * The order of the tests below is the whole of the care this needs. Reading
 * body->res is a dereference, and SG(request_info).request_body is exactly the
 * pointer that goes stale when userland closes the body: php-src leaves it
 * standing, and fclose() and pclose() take it down only for the running
 * request, not in a paused request's saved state. So
 * nothing is read through it until the claim already held says it is still the
 * body's — and when the claim is dead, this returns rather than asking anything
 * of a pointer that may be dangling. */
struct oxphp_superseded_parse;
static bool oxphp_keep_superseded_parse(struct oxphp_superseded_parse **kept_list,
                                        zend_resource *res, HashTable *files);

static void oxphp_adopt_request_body(void) {
    php_stream *body = SG(request_info).request_body;
    if (body == NULL) {
        return;
    }

    if (oxphp_owned_body_res != NULL) {
        php_stream *owned = oxphp_live_body_of(oxphp_owned_body_res);
        if (owned == body) {
            return; /* already ours, and the pointer is sound */
        }
        if (owned == NULL) {
            /* Our claim is dead, so `body` is either a pointer to the closed
             * body or a body created since — an error handler that closed ours
             * inside a request_parse_body() call before its parse ran. The two
             * cannot be told apart without a dereference, and zend_mm can hand
             * the new stream the closed one's address, so nothing is read here.
             * In the second case the new body is not claimed and stays
             * allocated: a known trade-off. */
            return;
        }
        /* Our body is alive and something else is standing in SG(). Only a
         * second parse in one request does that (userland request_parse_body),
         * and the stream it put there was made by the call this runs inside.
         * Ours is kept here rather than only when that call starts: it can
         * have been made since, by the call or by code its error handler ran. */
        if (oxphp_bridge_is_worker_mode()) {
            oxphp_request_fiber *self = oxphp_body_owner();
            if (self != NULL) {
                oxphp_keep_superseded_parse(&self->superseded_parses, oxphp_owned_body_res, NULL);
            } else {
                oxphp_set_aside_body_res(&oxphp_owned_body_res);
            }
        }
    }

    if (body->res == NULL) {
        return;
    }
    oxphp_drop_body_res(&oxphp_owned_body_res);
    oxphp_owned_body_res = body->res;
    GC_ADDREF(oxphp_owned_body_res);
}

/* Close `stream` with php_stream_free(), containing a bailout. Freeing a stream
 * is not a leaf operation: it flushes the stream and tears down its filter
 * chains, and a filter a script appended is a PHP object whose filter() runs in
 * the flush and whose onClose() runs in the teardown. A fatal raised there must
 * not longjmp out of the end of a request: that leaves the worker loop without
 * ending the requests still multiplexed on this worker, and they answer nobody.
 * Recovered with the worker's own routine rather than by lowering
 * CG(unclean_shutdown) the way the teardown-time release does — that one runs
 * on a worker that is going away, this one on a worker that keeps serving, and
 * the difference is the collector: zend_bailout raises gc_protect() beside the
 * other flag, and only zend_activate lowers it, which worker mode runs once per
 * worker. */
static void oxphp_stream_free_guarded(php_stream *stream, int options) {
    oxphp_vm_stack_mark mark;
    oxphp_vm_stack_save(&mark);

    zend_try {
        php_stream_free(stream, options);
    } zend_catch {
        /* The exception left standing goes with the rest: not every bailout
         * caught here has been through php_error_cb — a write to a cancelled
         * request makes a bare one, with nothing flagged — so it can still have
         * a destructor to run, and the recovery is what runs one safely. */
        oxphp_recover(&mark, true);
    } zend_end_try();
}

/* Release a body worker mode owns: close it, and give back both references
 * that keep its zend_resource — ours, and the one it was registered with.
 * `slot` is cleared before anything runs, and the caller has cleared
 * SG(request_info).request_body: a filter on the body runs PHP as it closes,
 * and a php://input it opens then makes a body of its own instead of rewinding
 * this one.
 *
 * No zval holds the registration reference: SG(request_info).request_body is a
 * raw pointer. Closing a live body with php_stream_free() gives it back. A body
 * userland has closed has not given it back — fclose() closes with
 * PHP_STREAM_FREE_KEEP_RSRC, pclose() through zend_list_close(), and neither
 * deletes the resource (ext/standard/file.c, main/streams/streams.c, 8.4.28 /
 * 8.5.13 / 8.6.0) — so it is deleted here, or the closed resource stays in
 * EG(regular_list) for the life of the worker. That takes each body being
 * released by one call only: a superseded-parse record naming the current
 * claim only drops its own reference. The count check keeps a path that did
 * consume it from freeing the zend_resource under our own delete below.
 *
 * A live body's php://input readers are retired before it closes, wherever
 * they are tracked: one opened with no request's state on the thread, or while
 * its request's parses were being released, is closed only after the body. */
static void oxphp_release_body(zend_resource **slot) {
    zend_resource *res = *slot;
    if (res == NULL) {
        return;
    }
    *slot = NULL;

    php_stream *body = oxphp_live_body_of(res);
    if (body != NULL) {
        oxphp_body_closing(body);
        oxphp_stream_free_guarded(body, PHP_STREAM_FREE_CLOSE);
    } else if (GC_REFCOUNT(res) > 1) {
        zend_list_delete(res);
    }
    zend_list_delete(res);
}

/* ─── php://input streams ─────────────────────────────────
 *
 * The stream php://input opens holds the body it reads through as a bare
 * pointer that counts no references (php_stream_input_t.body, php-src
 * ext/standard/php_fopen_wrapper.c, 8.4.28 / 8.5.13 / 8.6.0). Everywhere else
 * that costs nothing, because the two are released together by the destruction
 * of the request's resource list. A worker's request has no resource list of
 * its own, so the body is closed by hand where the request ends — and a handle
 * the request left standing in worker-scope state (a static, a global, a PSR-7
 * ServerRequest a per-worker container keeps) would go on reading freed memory.
 * So every php://input stream a request opens is closed where the request
 * ends, and the next read of it fails at the point of misuse the way a read of
 * any closed stream does.
 *
 * Which streams those are is recorded as they are opened, by resource handle,
 * on the fiber of the request whose state stands on the thread — on the thread
 * itself, for one opened with none. A request parked with its body carries its handles
 * with it untouched, and a request's end closes its own and no other's.
 *
 * Closed the way fclose() closes one — PHP_STREAM_FREE_KEEP_RSRC — and not with
 * php_stream_close(). The one reference such a stream is registered with is the
 * one handed to the script (php_stream_to_zval does not add another), so the
 * delete php_stream_close() performs would free the zend_resource while the
 * variable still names it. KEEP_RSRC leaves it standing, marked closed — type
 * -1, ptr NULL — and the script's last reference going away is what frees it. */

/* php://input streams opened with no request's state on the thread, for the
 * next point that lets go of what belongs to no request
 * (oxphp_release_foreign_input()). */
static __thread oxphp_stream_handles oxphp_foreign_input_handles = {0};

/* The stream `handle` names, or NULL once it is closed or gone. */
static php_stream *oxphp_stream_of_handle(zend_long handle) {
    zend_resource *res = zend_hash_index_find_ptr(&EG(regular_list), handle);
    if (res == NULL || res->type != php_file_le_stream() || res->ptr == NULL) {
        return NULL;
    }
    return (php_stream *) res->ptr;
}

static void oxphp_stream_handles_compact(oxphp_stream_handles *list) {
    uint32_t kept = 0;
    for (uint32_t i = 0; i < list->count; i++) {
        if (oxphp_stream_of_handle(list->items[i]) != NULL) {
            list->items[kept++] = list->items[i];
        }
    }
    list->count = kept;
}

/* Append `handle` to `list`, growing it unless compacting away the handles of
 * streams that are gone freed at least half — which keeps an append amortized
 * O(1) however many of them stay open. False when it could not be grown. */
static bool oxphp_stream_handles_append(oxphp_stream_handles *list, zend_long handle) {
    if (list->count == list->cap) {
        oxphp_stream_handles_compact(list);
        if (list->count == list->cap || list->count > list->cap / 2) {
            uint32_t cap = list->cap != 0 ? list->cap * 2 : 4;
            /* realloc rather than erealloc: the list is the server's, and must
             * not count against the script's memory_limit. */
            zend_long *items = realloc(list->items, cap * sizeof(*items));
            if (items == NULL) {
                return false;
            }
            list->items = items;
            list->cap = cap;
        }
    }
    list->items[list->count++] = handle;
    return true;
}

static void oxphp_track_input(php_stream *stream) {
    oxphp_request_fiber *self = oxphp_body_owner();
    oxphp_stream_handles *list = self != NULL ? &self->input_handles
                                              : &oxphp_foreign_input_handles;

    /* One that cannot be recorded is closed with the worker instead. */
    oxphp_stream_handles_append(list, stream->res->handle);
}

/* The bodies php://input streams have been opened on, in every mode: what
 * tells fclose() and pclose() that the stream they are closing has readers to
 * retire. Per thread, the bodies of parked requests included; forgotten when
 * the engine's request shutdown destroys the resource list. */
static __thread oxphp_stream_handles oxphp_read_bodies = {0};

static void oxphp_note_read_body(php_stream *body) {
    zend_long handle = body->res->handle;
    for (uint32_t i = 0; i < oxphp_read_bodies.count; i++) {
        if (oxphp_read_bodies.items[i] == handle) {
            return;
        }
    }
    /* One that cannot be recorded keeps PHP's own behaviour: its readers
     * dangle once the script closes it. */
    oxphp_stream_handles_append(&oxphp_read_bodies, handle);
}

/* What a php://input stream reads once it has been retired: nothing, and it
 * holds no state. Labelled as the stream it replaces, which is what
 * stream_get_meta_data() reports. */
static ssize_t oxphp_retired_input_write(php_stream *stream, const char *buf, size_t count) {
    return -1;
}

static ssize_t oxphp_retired_input_read(php_stream *stream, char *buf, size_t count) {
    stream->eof = 1;
    return 0;
}

static int oxphp_retired_input_close(php_stream *stream, int close_handle) {
    return 0;
}

static int oxphp_retired_input_flush(php_stream *stream) {
    return -1;
}

static int oxphp_retired_input_seek(php_stream *stream, zend_off_t offset, int whence,
                                    zend_off_t *newoffset) {
    return -1;
}

static const php_stream_ops oxphp_retired_input_ops = {
    .write = oxphp_retired_input_write,
    .read = oxphp_retired_input_read,
    .close = oxphp_retired_input_close,
    .flush = oxphp_retired_input_flush,
    .label = "Input",
    .seek = oxphp_retired_input_seek,
};

/* Leave a php://input stream open but cut from its body: its state freed
 * through its own close op, which only frees it (php_stream_input_close,
 * 8.4.28 / 8.5.13 / 8.6.0), and its ops replaced with ones that hold none. Runs
 * no PHP. For a stream that must not be freed — PHP_STREAM_FLAG_NO_FCLOSE marks
 * one SplFileObject holds by raw pointer, which an fclose() from outside would
 * leave dangling — for one opened by a close the release had no budget left
 * for, and for one whose body is being closed under it. Freed later the usual
 * way, by whoever holds it. */
static void oxphp_retire_input(php_stream *stream) {
    stream->ops->close(stream, 1);
    stream->abstract = NULL;
    stream->ops = &oxphp_retired_input_ops;
    stream->readpos = 0;
    stream->writepos = 0;
    stream->eof = 1;
}

/* php_stream_input_t (ext/standard/php_fopen_wrapper.c), which php-src keeps
 * private: the same two fields in 8.4.28, 8.5.13 and 8.6.0. */
typedef struct {
    php_stream *body;
    zend_off_t position;
} oxphp_php_input_state;

/* Retire every php://input stream that reads through `body`, wherever its
 * resource is held. Runs no PHP, so the resource list cannot change under the
 * walk. */
static void oxphp_retire_readers_of(php_stream *body) {
    zend_resource *res;
    ZEND_HASH_FOREACH_PTR(&EG(regular_list), res) {
        if (res->type != php_file_le_stream() || res->ptr == NULL) {
            continue;
        }
        php_stream *stream = (php_stream *) res->ptr;
        if (stream->ops != &oxphp_retired_input_ops && stream->abstract != NULL
            && stream->ops->label != NULL && strcmp(stream->ops->label, "Input") == 0
            && ((oxphp_php_input_state *) stream->abstract)->body == body) {
            oxphp_retire_input(stream);
        }
    } ZEND_HASH_FOREACH_END();
}

void oxphp_body_closing(php_stream *stream) {
    /* Compared, never read through: SG() can be naming a stream freed by a close
     * that came some other way, and `stream` was allocated at its address. */
    if (stream == SG(request_info).request_body) {
        SG(request_info).request_body = NULL;
    }
    if (oxphp_read_bodies.count == 0 || stream->res == NULL) {
        return;
    }
    for (uint32_t i = 0; i < oxphp_read_bodies.count; i++) {
        if (oxphp_read_bodies.items[i] == stream->res->handle) {
            oxphp_retire_readers_of(stream);
            return;
        }
    }
}

/* Closes a release makes beyond the handles it starts with: each close runs
 * the stream's filters, and one can open php://input again. */
#define OXPHP_INPUT_CLOSE_SLACK 8

/* Close every stream `list` names and empty it. Taken from the end, so that
 * what the list holds below the cursor is always still to do: a close can append
 * to the list (a filter's onClose() opening php://input with no request
 * running) and the append can compact it. */
static void oxphp_close_input_handles(oxphp_stream_handles *list) {
    uint32_t closes_left = list->count + OXPHP_INPUT_CLOSE_SLACK;

    while (list->count > 0) {
        php_stream *stream = oxphp_stream_of_handle(list->items[--list->count]);
        if (stream == NULL) {
            continue;
        }
        if ((stream->flags & PHP_STREAM_FLAG_NO_FCLOSE) || closes_left == 0) {
            oxphp_retire_input(stream);
            continue;
        }
        closes_left--;
        oxphp_stream_free_guarded(stream, PHP_STREAM_FREE_KEEP_RSRC | PHP_STREAM_FREE_CLOSE);
    }
}

/* Rounds a release of what belongs to no request goes: closing a body or a
 * php://input stream runs its filters, and one can open php://input — and with
 * it a body — again. What is left after the last round waits for the next
 * release. */
#define OXPHP_FOREIGN_INPUT_ROUNDS 4

static void oxphp_release_foreign_input(void) {
    for (int round = 0; round < OXPHP_FOREIGN_INPUT_ROUNDS; round++) {
        if (oxphp_foreign_input_handles.count == 0 && oxphp_owned_body_res == NULL
            && oxphp_stray_body_res == NULL && SG(request_info).request_body == NULL
            && SG(rfc1867_uploaded_files) == NULL) {
            return;
        }
        oxphp_close_input_handles(&oxphp_foreign_input_handles);
        SG(request_info).request_body = NULL;
        oxphp_release_body(&oxphp_owned_body_res);
        oxphp_release_body(&oxphp_stray_body_res);
        /* An upload hash standing here is one a request_parse_body() call made
         * with no request's state on the thread parsed into, and nothing else
         * would unlink its files: the next request's reset only drops it. */
        if (SG(rfc1867_uploaded_files) != NULL) {
            destroy_uploaded_files_hash();
        }
    }
}

/* The SAPI's own read_post, wrapped so that ownership is taken wherever a body
 * is created — including the path the extension cannot otherwise see.
 *
 * php-src assigns SG(request_info).request_body in exactly two places:
 * sapi_read_standard_form_data() (main/SAPI.c), which the per-request rebuild
 * calls itself, and the php://input opener (ext/standard/php_fopen_wrapper.c),
 * which creates a body behind our back when a request without a parsed one is
 * asked for its raw input — every PUT, PATCH and DELETE with a body, and every
 * POST whose Content-Type has no registered reader. Both fill the body through
 * this callback, and both create it before the first call, so a body that has
 * ever held a byte has been through here.
 *
 * What this callback does not see is a body the opener creates and nothing ever
 * reads through the SAPI — a multipart POST first of all, where rfc1867 has
 * already consumed the body and SG(post_read) is set, so php://input answers out
 * of the empty stream it just made without asking for a byte. The php:// opener
 * below is what covers that one. */
static size_t (*oxphp_orig_read_post)(char *buffer, size_t count_bytes) = NULL;

static size_t oxphp_read_post_owning(char *buffer, size_t count_bytes) {
    /* Installed over a non-NULL read_post and restored before the module goes
     * away, so the original is always there to call. The claim is taken per block
     * rather than once after the read, because a callback is all there is to hook
     * — and once held it costs a pointer compare. */
    size_t read_bytes = oxphp_orig_read_post(buffer, count_bytes);
    oxphp_adopt_request_body();
    return read_bytes;
}

/* The SAPI's default post reader, which sapi_read_post_data() calls after the
 * reader of every Content-Type (main/SAPI.c, 8.4.28 / 8.5.13 / 8.6.0) — the
 * request's own parse, request_parse_body(), and the classic mode's startup
 * alike.
 *
 * A urlencoded body over post_max_size is refused by its reader,
 * sapi_read_standard_form_data(), before it creates the body stream, and the
 * handler that runs next has to cope with there being none. php-src's own does
 * (php_std_post_handler); mbstring's, which mbstring.encoding_translation puts
 * in its place, rewinds SG(request_info).request_body unconditionally
 * (ext/mbstring/mb_gpc.c php_mb_post_handler) and faults the process. The empty
 * stream put here is the one the php://input opener would make for a request
 * with no body: the parse finds nothing, and php://input still reads the body
 * through the SAPI, since nothing has read it. */
static void (*oxphp_orig_default_post_reader)(void) = NULL;

static __thread oxphp_body_parse *oxphp_body_parse_top = NULL;

void oxphp_body_parse_enter(oxphp_body_parse *parse) {
    parse->body = NULL;
    parse->outer = oxphp_body_parse_top;
    oxphp_body_parse_top = parse;
}

void oxphp_body_parse_leave(oxphp_body_parse *parse) {
    ZEND_ASSERT(oxphp_body_parse_top == parse);
    oxphp_body_parse_top = parse->outer;
}

void oxphp_body_parse_abandon(void) {
    oxphp_body_parse_top = NULL;
}

bool oxphp_body_parse_holds(const php_stream *stream) {
    const oxphp_body_parse *parse = oxphp_body_parse_top;
    if (parse == NULL) {
        return false;
    }
    if (stream == SG(request_info).request_body) {
        return true;
    }
    for (; parse != NULL; parse = parse->outer) {
        if (parse->body == stream) {
            return true;
        }
    }
    return false;
}

/* Also the point between a parse's reader and its handler: no PHP code runs
 * between this return and the handler taking SG(request_info).request_body
 * (main/SAPI.c sapi_handle_post(), ext/standard/http.c request_parse_body()), so
 * what stands there now is the body a handler reading SG() reads. The multipart
 * one reads sapi_module.read_post instead (main/rfc1867.c). */
static void oxphp_default_post_reader_bodied(void) {
    oxphp_orig_default_post_reader();

    const sapi_post_entry *entry = SG(request_info).post_entry;
    if (entry != NULL && entry->post_reader == sapi_read_standard_form_data
        && SG(request_info).request_body == NULL) {
        SG(request_info).request_body =
            php_stream_temp_create_ex(TEMP_STREAM_DEFAULT, SAPI_POST_BLOCK_SIZE, PG(upload_tmp_dir));
        oxphp_adopt_request_body();
    }
    if (oxphp_body_parse_top != NULL) {
        oxphp_body_parse_top->body = SG(request_info).request_body;
    }
}

/* And the other creation site: the php:// wrapper's own opener, which is where
 * php://input makes a body for a request that has none
 * (ext/standard/php_fopen_wrapper.c). Taken here rather than left to the read
 * above because the two are not the same moment: the opener creates the stream,
 * and a request may never read a byte through it — every multipart POST that
 * touches php://input is exactly that, and without this the body it makes would
 * be owned by nobody and released by nothing, one leaked stream pair per request
 * for the life of the worker. It is also where the php://input streams
 * themselves are recorded for the end of the request.
 *
 * Wrapped by standing in for it rather than by patching it: the wrapper php-src
 * exports is const, but the registry holds a pointer to it, so a copy with one
 * entry replaced can take its place. Swapped inside the table's own slot rather
 * than unregistered and registered again — the latter appends, which would move
 * php:// to the end of the table and with it the order stream_get_wrappers()
 * reports, in every mode including the ones this has nothing to do with. Every
 * other php:// path — temp, memory, output, filter, stdin — passes straight
 * through and pays a few compares; a dead claim standing is dealt with below
 * whichever path is opened. */
static const php_stream_wrapper_ops *oxphp_orig_php_wops = NULL;
static php_stream_wrapper_ops oxphp_php_wops;
static php_stream_wrapper oxphp_php_wrapper;

/* A claim on a body that has been closed, and SG(request_info).request_body
 * still naming the freed stream wherever the close did not take it down.
 * fclose() and pclose() do (oxphp_body_closing()), but only for the running
 * request: a paused request whose body another request closed gets it back on
 * resume, which clears it here. And the classic mode's request shutdown closes
 * the body with the resource list, newest first, while a filter on an older
 * stream can still run PHP. The php:// opener rewinds what SG() names and a
 * parse's handler reads it, so both clear it first, here, and php://input or
 * the parse makes a body of its own.
 *
 * The dead claim goes where its request keeps what it has parsed in place of
 * — also when that request's state stands with none running — since a record
 * can name it already, and a body released by two calls would lose a
 * reference that is not ours. With no request it is released here; releasing
 * a dead one runs no PHP. In the classic mode it is only dropped: the
 * request's resource list frees it. */
void oxphp_forget_closed_body(void) {
    zend_resource *owned = oxphp_owned_body_res;
    if (owned == NULL || oxphp_live_body_of(owned) != NULL) {
        return;
    }
    SG(request_info).request_body = NULL;
    if (!oxphp_bridge_is_worker_mode()) {
        oxphp_drop_body_res(&oxphp_owned_body_res);
        return;
    }
    oxphp_request_fiber *self = oxphp_body_owner();
    if (self != NULL && oxphp_keep_superseded_parse(&self->superseded_parses, owned, NULL)) {
        oxphp_drop_body_res(&oxphp_owned_body_res);
    } else {
        oxphp_release_body(&oxphp_owned_body_res);
    }
}

static php_stream *oxphp_php_wrapper_opener(
        php_stream_wrapper *wrapper, const char *path, const char *mode,
        int options, zend_string **opened_path,
        php_stream_context *context STREAMS_DC) {
    oxphp_forget_closed_body();

    /* Only the transition is interesting, and asking for it costs a compare:
     * the opener creates a body exactly when the request has none. */
    bool had_body = SG(request_info).request_body != NULL;

    php_stream *stream = oxphp_orig_php_wops->stream_opener(
        wrapper, path, mode, options, opened_path, context STREAMS_REL_CC);

    if (!had_body && SG(request_info).request_body != NULL) {
        oxphp_adopt_request_body();
    }
    /* "Input" is php_stream_input_ops' label and unique in php-src. The body
     * it reads through is taken from its state, not from SG(): the opener
     * rewinds SG()'s, which flushes the body's write filters, and one of them
     * can put another body there with request_parse_body(). */
    if (stream != NULL && stream->ops->label != NULL && strcmp(stream->ops->label, "Input") == 0) {
        php_stream *read_body = ((oxphp_php_input_state *) stream->abstract)->body;
        if (read_body != NULL && read_body->res != NULL) {
            oxphp_note_read_body(read_body);
        }
        if (oxphp_bridge_is_worker_mode()) {
            oxphp_track_input(stream);
        }
    }
    return stream;
}

/* The table's entry for php://, or NULL where there is none. The global table
 * rather than the per-request one: this runs at MINIT, before any request has had
 * the chance to clone it, and a clone is taken from here. */
static zval *oxphp_php_wrapper_slot(void) {
    HashTable *wrappers = php_stream_get_url_stream_wrappers_hash_global();

    return wrappers != NULL ? zend_hash_str_find(wrappers, "php", sizeof("php") - 1) : NULL;
}

/* ─── Multipart parse in progress ─────────────────────────
 *
 * rfc1867 keeps the names it has registered as uploads in
 * PG(rfc1867_protected_variables), one per thread, which it initializes right
 * before the MULTIPART_EVENT_START callback and destroys right after
 * MULTIPART_EVENT_END, with no user code between either pair (main/rfc1867.c,
 * 8.4.28 / 8.5.13 / 8.6.0). Between the two it raises warnings — "Maximum number
 * of allowable file uploads has been exceeded" among them — that reach the
 * application's error handler. So the window is known exactly by a callback of
 * our own, chained like ext/session's, and two things follow from it:
 *
 * - a request_parse_body() called from that handler would initialize the table
 *   over the live one and destroy it under the parse it interrupted, so it is
 *   refused instead;
 * - a bailout from that handler leaves the table allocated, and in worker mode
 *   nothing frees the request heap it lives on, so the catch arms destroy it.
 *
 * The flag is per thread, like the table: switching is blocked across every
 * parse a worker runs (the input build and the request_parse_body() guard), so
 * no other request can enter a window while one is open. */
static __thread bool oxphp_multipart_parse_open = false;
static zend_result (*oxphp_orig_rfc1867_callback)(unsigned int event, void *event_data,
                                                  void **extra) = NULL;

/* Raised before the chained callback runs and lowered after it, so that the
 * window covers whatever that callback does on either event. */
static zend_result oxphp_rfc1867_window(unsigned int event, void *event_data, void **extra) {
    if (event == MULTIPART_EVENT_START) {
        oxphp_multipart_parse_open = true;
    }
    zend_result result = oxphp_orig_rfc1867_callback != NULL
                         ? oxphp_orig_rfc1867_callback(event, event_data, extra) : SUCCESS;
    if (event == MULTIPART_EVENT_END) {
        oxphp_multipart_parse_open = false;
    }
    return result;
}

bool oxphp_multipart_parse_running(void) {
    return oxphp_multipart_parse_open;
}

void oxphp_multipart_parse_abandon(void) {
    if (oxphp_multipart_parse_open) {
        zend_hash_destroy(&PG(rfc1867_protected_variables));
        oxphp_multipart_parse_open = false;
    }
}

void oxphp_request_body_hook_install(void) {
    /* What a SAPI with no read_post has no body to own — the CLI persona among
     * them — so only a SAPI with one says when a hook could not be put in. */
    bool serves_bodies = sapi_module.read_post != NULL;

    if (serves_bodies && sapi_module.read_post != oxphp_read_post_owning) {
        oxphp_orig_read_post = sapi_module.read_post;
        sapi_module.read_post = oxphp_read_post_owning;
    }

    if (sapi_module.default_post_reader != NULL
        && sapi_module.default_post_reader != oxphp_default_post_reader_bodied) {
        oxphp_orig_default_post_reader = sapi_module.default_post_reader;
        sapi_module.default_post_reader = oxphp_default_post_reader_bodied;
    } else if (serves_bodies && sapi_module.default_post_reader == NULL) {
        oxphp_log_server("oxphp: the SAPI has no default post reader; a urlencoded body over "
                         "post_max_size is parsed with no body stream, which crashes the "
                         "process when mbstring.encoding_translation is on");
    }

    if (oxphp_orig_php_wops == NULL) {
        zval *slot = oxphp_php_wrapper_slot();

        /* Only ever stands in for the wrapper php-src itself registered. A build
         * where php:// is missing, or already answered by someone else, is left
         * exactly as it is and keeps the other hooks. */
        if (slot != NULL && Z_PTR_P(slot) == (const void *) &php_stream_php_wrapper) {
            oxphp_php_wrapper = php_stream_php_wrapper;
            oxphp_php_wops = *php_stream_php_wrapper.wops;
            oxphp_php_wops.stream_opener = oxphp_php_wrapper_opener;
            oxphp_php_wrapper.wops = &oxphp_php_wops;

            oxphp_orig_php_wops = php_stream_php_wrapper.wops;
            Z_PTR_P(slot) = &oxphp_php_wrapper;
        } else if (serves_bodies) {
            oxphp_log_server("oxphp: php:// is not PHP's own stream wrapper; in worker mode a "
                             "body php://input creates is not released with its request, and "
                             "php://input streams left open outlive the body they read");
        }
    }

    if (php_rfc1867_callback != oxphp_rfc1867_window) {
        oxphp_orig_rfc1867_callback = php_rfc1867_callback;
        php_rfc1867_callback = oxphp_rfc1867_window;
    }
}

void oxphp_request_body_hook_restore(void) {
    if (php_rfc1867_callback == oxphp_rfc1867_window) {
        php_rfc1867_callback = oxphp_orig_rfc1867_callback;
    }
    oxphp_orig_rfc1867_callback = NULL;

    /* MSHUTDOWN runs from zend_shutdown(), which php_module_shutdown() calls
     * before php_shutdown_stream_wrappers() — the registry is still there. */
    if (oxphp_orig_php_wops != NULL) {
        zval *slot = oxphp_php_wrapper_slot();

        if (slot != NULL && Z_PTR_P(slot) == (void *) &oxphp_php_wrapper) {
            Z_PTR_P(slot) = (void *) &php_stream_php_wrapper;
        }
        oxphp_orig_php_wops = NULL;
    }
    if (sapi_module.default_post_reader == oxphp_default_post_reader_bodied) {
        sapi_module.default_post_reader = oxphp_orig_default_post_reader;
    }
    oxphp_orig_default_post_reader = NULL;
    if (sapi_module.read_post == oxphp_read_post_owning) {
        sapi_module.read_post = oxphp_orig_read_post;
    }
    oxphp_orig_read_post = NULL;
}

/* Unlink the temp files of the uploads `*slot` registers and free it.
 * destroy_uploaded_files_hash() is the engine's own routine for that and reads
 * only SG(rfc1867_uploaded_files), so the hash is put there for the call and
 * whatever stood there is put back. */
static void oxphp_destroy_uploaded_files(HashTable **slot) {
    if (*slot == NULL) {
        return;
    }
    HashTable *standing = SG(rfc1867_uploaded_files);
    SG(rfc1867_uploaded_files) = *slot;
    destroy_uploaded_files_hash();
    *slot = NULL;
    SG(rfc1867_uploaded_files) = standing;
}

/* A body and an uploaded-file hash a request_parse_body() call may parse in
 * place of, kept for the end of the request: the body and hash standing when a
 * call is made, the hash standing when it returns, and a body replaced while it
 * runs or closed from userland. `body_res` holds a reference of its own. A call
 * can exit before replacing either, so either can still be current when the
 * request ends, and what is current is its owner's to release. Either can be
 * NULL. */
struct oxphp_superseded_parse {
    struct oxphp_superseded_parse *next;
    zend_resource *body_res;
    HashTable *files;
};

/* Keep `res` and `files` on `kept_list` for the end of the request, each unless
 * it is kept already. Either can be NULL. False when they could not be kept. */
static bool oxphp_keep_superseded_parse(struct oxphp_superseded_parse **kept_list,
                                        zend_resource *res, HashTable *files) {
    for (struct oxphp_superseded_parse *kept = *kept_list; kept; kept = kept->next) {
        if (kept->body_res == res) {
            res = NULL;
        }
        if (kept->files == files) {
            files = NULL;
        }
    }
    if (res == NULL && files == NULL) {
        return true;
    }
    /* calloc rather than ecalloc: the record is the server's, and must not count
     * against the script's memory_limit. */
    struct oxphp_superseded_parse *kept = calloc(1, sizeof(*kept));
    if (kept == NULL) {
        return false;
    }
    if (res != NULL) {
        kept->body_res = res;
        GC_ADDREF(res);
    }
    kept->files = files;
    kept->next = *kept_list;
    *kept_list = kept;
    return true;
}

void oxphp_supersede_request_body_parse(void) {
    oxphp_request_fiber *self = oxphp_current_fiber;
    ZEND_ASSERT(self != NULL && !self->task_mode);

    /* Kept to the end of the request rather than released now — php-fpm does
     * not release them before then either: a php://input handle opened before
     * this call goes on reading the current body, and $_FILES, which the call
     * leaves as it was, goes on naming the files the current hash registers. A
     * call that exits before replacing either leaves the same body and hash
     * standing for the next one, which must not keep them twice. */
    oxphp_keep_superseded_parse(&self->superseded_parses, oxphp_owned_body_res,
                                SG(rfc1867_uploaded_files));
}

void oxphp_keep_request_body_parse_files(void) {
    oxphp_request_fiber *self = oxphp_current_fiber;
    ZEND_ASSERT(self != NULL && !self->task_mode);

    oxphp_keep_superseded_parse(&self->superseded_parses, NULL, SG(rfc1867_uploaded_files));
}

/* Release what oxphp_keep_superseded_parse() kept on `kept_list`, except what is
 * still current — the body `current_res` claims and the hash `current_files` —
 * which its owner releases. The owner clears the pointer a body is known by
 * before closing it; closed from here, the current body would still be SG()'s
 * while its filters ran, and a php://input one of them opened would be handed
 * the stream being freed. */
static void oxphp_release_superseded_parses(struct oxphp_superseded_parse **kept_list,
                                            zend_resource *current_res,
                                            HashTable *current_files) {
    struct oxphp_superseded_parse *kept = *kept_list;
    *kept_list = NULL;
    while (kept != NULL) {
        struct oxphp_superseded_parse *next = kept->next;
        if (kept->files != current_files) {
            oxphp_destroy_uploaded_files(&kept->files);
        }
        if (kept->body_res == current_res) {
            oxphp_drop_body_res(&kept->body_res);
        } else {
            oxphp_release_body(&kept->body_res);
        }
        free(kept);
        kept = next;
    }
}

/* The classic mode's request_parse_body(): the upload hashes a call parses in
 * place of. The engine's request shutdown unlinks the files of the hash
 * standing at its end and nothing else (main/SAPI.c sapi_deactivate_destroy),
 * and up to 8.4.28 / 8.5.13 / 8.6.0 the call puts its own in place without
 * freeing the earlier one, so the earlier parse's temp files would stay in
 * upload_tmp_dir. Later releases add to the hash standing, which is then the
 * one kept and the one standing at the end, and is unlinked once. Kept, like a
 * worker's, until the request ends; the bodies need nothing, since the
 * request's resource list closes them. */
static __thread struct oxphp_superseded_parse *oxphp_classic_superseded = NULL;

void oxphp_keep_classic_parse_files(void) {
    HashTable *files = SG(rfc1867_uploaded_files);
    if (files == NULL) {
        return;
    }
    if (!oxphp_bridge_is_worker_mode()) {
        oxphp_keep_superseded_parse(&oxphp_classic_superseded, NULL, files);
        return;
    }
    /* A worker's post-deactivate comes once, long after the request whose hash
     * this is has freed it; that request's own records are released with it.
     * With no request's state standing the hash is no request's, and is left
     * alone. */
    oxphp_request_fiber *owner = oxphp_body_owner();
    if (owner != NULL) {
        oxphp_keep_superseded_parse(&owner->superseded_parses, NULL, files);
    }
}

void oxphp_release_classic_parse_files(void) {
    if (oxphp_classic_superseded != NULL) {
        oxphp_release_superseded_parses(&oxphp_classic_superseded, NULL,
                                        SG(rfc1867_uploaded_files));
    }
}

void oxphp_request_body_forget(void) {
    oxphp_owned_body_res = NULL;
    oxphp_installed_fiber = NULL;
    oxphp_stray_body_res = NULL;
    /* The buffers are kept for the next request outside worker mode, which
     * ends a request here each time; a worker ends here once. */
    if (oxphp_bridge_is_worker_mode()) {
        free(oxphp_foreign_input_handles.items);
        oxphp_foreign_input_handles = (oxphp_stream_handles) {0};
        free(oxphp_read_bodies.items);
        oxphp_read_bodies = (oxphp_stream_handles) {0};
    } else {
        oxphp_foreign_input_handles.count = 0;
        oxphp_read_bodies.count = 0;
    }
    oxphp_multipart_parse_open = false;

    struct oxphp_superseded_parse *kept = oxphp_classic_superseded;
    oxphp_classic_superseded = NULL;
    while (kept != NULL) {
        struct oxphp_superseded_parse *next = kept->next;
        free(kept);
        kept = next;
    }
}

void oxphp_reset_request_parse_body_context(void) {
    SG(request_parse_body_context).throw_exceptions = false;
    memset(&SG(request_parse_body_context).options_cache, 0,
           sizeof(SG(request_parse_body_context).options_cache));
}

#if PHP_VERSION_ID >= 80600
/* PHP 8.6 keeps one stream error state per thread: a stack of open operations
 * and what stream_last_errors() reports. An error joins whichever operation is
 * on top and is raised when that operation ends, so one left standing by a
 * parked request takes the errors of the request served in the window and raises
 * them in the parked request, through its handler. The whole state leaves with
 * the request.
 *
 * current_operation points into the pool inside FG's struct. It is right again
 * once the struct is copied back, since a fiber resumes on the thread it parked
 * on, and nothing reads it in between. Read from php-8.6.0RC5. */
static void oxphp_stream_errors_park(oxphp_request_fiber *fiber) {
    fiber->php_state.stream_errors = FG(stream_error_state);
    memset(&FG(stream_error_state), 0, sizeof(FG(stream_error_state)));
}

/* What stands on the thread here was raised outside every slice and is nobody's. */
static void oxphp_stream_errors_unpark(oxphp_request_fiber *fiber) {
    php_stream_error_state_cleanup();
    FG(stream_error_state) = fiber->php_state.stream_errors;
    memset(&fiber->php_state.stream_errors, 0, sizeof(fiber->php_state.stream_errors));
}

/* The engine's cleanup only works on FG, so the parked state goes through there. */
static void oxphp_stream_errors_drop(oxphp_request_fiber *fiber) {
    php_stream_error_state standing = FG(stream_error_state);
    FG(stream_error_state) = fiber->php_state.stream_errors;
    php_stream_error_state_cleanup();
    FG(stream_error_state) = standing;
    memset(&fiber->php_state.stream_errors, 0, sizeof(fiber->php_state.stream_errors));
}
#else
#define oxphp_stream_errors_park(fiber) ((void)(fiber))
#define oxphp_stream_errors_unpark(fiber) ((void)(fiber))
#define oxphp_stream_errors_drop(fiber) ((void)(fiber))
#endif

/* ─── The application's error handler, while a fiber parks inside it ───
 *
 * In worker mode the error handler is the worker's: set once, it serves every
 * request after. For the length of each call of it the engine takes it off the
 * thread, so an error the handler raises is not handed back to it, and keeps it
 * in a C local of zend_error_zstr_at() that nothing else can reach. A request or
 * task that parks inside the call would leave the worker without it. The engine's
 * error observer, which it calls right before that, keeps a copy here, and a park
 * inside the call lends the copy to the worker. Nothing marks the end of the
 * call: a later call finds it returned, or the request or task ends.
 * SYNC: php-src Zend/zend.c zend_error_zstr_at() — 8.4.28 :1495-1580,
 *       8.5.13 :1544-1629, 8.6.0 :1547-1630. */

/* The same handler: what take_back and the observer compare a copy with. */
static bool oxphp_error_handler_is(const zval *a, const zval *b) {
    return Z_TYPE_P(a) == Z_TYPE_P(b) && Z_COUNTED_P(a) == Z_COUNTED_P(b);
}

/* The engine's choice of whether to call the handler, made the same way. */
static bool oxphp_error_handler_will_be_called(int type) {
    if (Z_TYPE(EG(user_error_handler)) == IS_UNDEF
            || !(EG(user_error_handler_error_reporting) & type)
            || EG(error_handling) != EH_NORMAL) {
        return false;
    }
    switch (type) {
        case E_ERROR:
        case E_PARSE:
        case E_CORE_ERROR:
        case E_CORE_WARNING:
        case E_COMPILE_ERROR:
        case E_COMPILE_WARNING:
            return false;
        default:
            return true;
    }
}

/* Whether `ex` stands where the call's frame was to go: the top of the VM stack
 * as the observer saw it, or, where the frame did not fit the page that top was
 * on, the start of the page linked after it, which is where the engine puts it.
 * A generator's frame is flagged as allocated on its own as well, but is not on
 * a stack page, so it has no page header to read.
 * SYNC: php-src Zend/zend_execute.h zend_vm_stack_push_call_frame_ex() and
 *       zend_vm_stack_new_page() — 8.4.28 :269-278 / :251-256, 8.5.13 :344-353 /
 *       :326-331, 8.6.0 :376-385 / :354-363; zend_vm_def.h ZEND_GENERATOR_CREATE
 *       — 8.4.28 :4640, 8.5.13 :4706, 8.6.0 :4746. */
static bool oxphp_error_handler_call_frame(const zend_execute_data *ex,
                                           const oxphp_error_handler_call *rec) {
    if (ex == rec->call) {
        return true;
    }
    if ((ZEND_CALL_INFO(ex) & (ZEND_CALL_ALLOCATED | ZEND_CALL_GENERATOR)) != ZEND_CALL_ALLOCATED) {
        return false;
    }
    const struct _zend_vm_stack *page =
        (const struct _zend_vm_stack *) ((const zval *) ex - ZEND_VM_STACK_HEADER_SLOTS);
    return page->prev == rec->page;
}

/* Whether a frame running `func` can be a call of the handler: for a Closure,
 * one running that very closure; else one running a function of the name the
 * callable gives, read off it rather than resolved, which could autoload. A
 * trait's method copied in under an alias carries the alias. A function of the
 * same name — another object's __invoke() among them — is not told from it.
 * SYNC: php-src Zend/zend_API.c zend_is_callable_check_func() — 8.4.28
 *       :3924/:3945, 8.5.13 :3882/:3903 — and 8.6.0 zend_is_method_callable()
 *       :3879 with Zend/zend_execute.c zend_fetch_function() :4528 (the name
 *       after the last "::", a leading "\" skipped); Zend/zend_inheritance.c
 *       zend_add_trait_method() — 8.4.28 :2392, 8.5.13 :2421, 8.6.0 :2422. */
static bool oxphp_error_handler_runs_as(const zval *handler, const zend_function *func) {
    if (Z_TYPE_P(handler) == IS_OBJECT) {
        if (Z_OBJCE_P(handler) == zend_ce_closure) {
            return func == zend_get_closure_method_def(Z_OBJ_P(handler));
        }
        return func->common.function_name != NULL
            && zend_string_equals_literal_ci(func->common.function_name, "__invoke");
    }
    const zval *name = handler;
    if (Z_TYPE_P(handler) == IS_ARRAY) {
        name = zend_hash_index_find(Z_ARRVAL_P(handler), 1);
        if (name == NULL) {
            return false;
        }
        ZVAL_DEREF(name);
    }
    if (Z_TYPE_P(name) != IS_STRING || func->common.function_name == NULL) {
        return false;
    }
    const char *str = Z_STRVAL_P(name);
    size_t len = Z_STRLEN_P(name);
    const char *colon = zend_memrchr(str, ':', len);
    if (colon != NULL) {
        len -= (size_t) (colon + 1 - str);
        str = colon + 1;
    } else if (len > 0 && str[0] == '\\') {
        str++;
        len--;
    }
    return zend_binary_strcasecmp(ZSTR_VAL(func->common.function_name),
                                  ZSTR_LEN(func->common.function_name), str, len) == 0;
}

/* Whether `arg` is the message of the error the call was made for: the string
 * itself. C that calls the handler as a callback of its own passes another. */
static bool oxphp_error_handler_message_is(const oxphp_error_handler_call *rec, const zval *arg) {
    return Z_TYPE_P(arg) == IS_STRING && Z_STR_P(arg) == rec->message;
}

/* Whether frame `ex`, entered with four arguments, has that message as its
 * second. Those a function does not declare are past its own variables. A handler
 * can have made its $message another.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute.c zend_copy_extra_args() */
static bool oxphp_error_handler_frame_has_message(const oxphp_error_handler_call *rec,
                                                  const zend_execute_data *ex) {
    const zend_function *func = ex->func;
    if (ZEND_USER_CODE(func->type) && func->op_array.num_args < 2) {
        return oxphp_error_handler_message_is(
            rec, ZEND_CALL_VAR_NUM(ex, func->op_array.last_var + func->op_array.T)
                     + (1 - func->op_array.num_args));
    }
    return oxphp_error_handler_message_is(rec, ZEND_CALL_ARG(ex, 2));
}

/* Whether frame `ex` runs __call() or __callStatic() for a call of the handler,
 * which the engine runs in the frame the call was entered in with two arguments:
 * the method's name and an array of the call's four. The message among them tells
 * it, not the class: the callable can name that by an alias, "self" or "parent",
 * and PHP calls a class's method on the $this of the code that raised the error
 * when that is one of the class. A method that has changed that array by then is
 * not taken for one.
 * SYNC: php-src Zend/zend_vm_def.h ZEND_CALL_TRAMPOLINE — 8.4.29 :8919-8923,
 *       8.5.14 :9013-9017, 8.6.1 :9133-9137; Zend/zend.c zend_error_zstr_at(),
 *       the message — 8.4.29 :1497/:1516, 8.5.14 :1546/:1565, 8.6.1 :1549/:1568;
 *       Zend/zend_API.c, the $this a class is called on — 8.4.29 :3868-3875,
 *       8.5.14 :3826-3833, 8.6.1 :3829-3836. */
static bool oxphp_error_handler_runs_through_call_magic(const oxphp_error_handler_call *rec,
                                                        const zend_execute_data *ex) {
    const zend_function *func = ex->func;
    const zend_class_entry *scope = func->common.scope;
    if (ZEND_CALL_NUM_ARGS(ex) != 2 || scope == NULL || (func != scope->__call && func != scope->__callstatic)) {
        return false;
    }
    const zval *args = ZEND_CALL_ARG(ex, 2);
    const zval *message = Z_TYPE_P(args) == IS_ARRAY ? zend_hash_index_find(Z_ARRVAL_P(args), 1) : NULL;
    return message != NULL && oxphp_error_handler_message_is(rec, message);
}

typedef enum {
    OXPHP_ERROR_HANDLER_CALL_RETURNED,
    OXPHP_ERROR_HANDLER_CALL_RUNNING,
    /* Code PHP called from C runs where the call would, and is not told from it. */
    OXPHP_ERROR_HANDLER_CALL_UNSURE,
} oxphp_error_handler_call_state;

/* Whether the call is still running on the chain from `from` down to the
 * fiber's bottom: the frame entered from the one the error was raised in — a
 * chain holds at most one — standing where the call's frame was to go, entered
 * from C, and running the handler: its function with the engine's four
 * arguments, or __call() or __callStatic() for it. Found by the frame it was
 * entered from rather than by where it stands: a frame the handler itself calls
 * can start the next page as well. A call that has returned leaves an address a
 * later frame can reuse. A callback C makes from a frame where the error's was —
 * a stream wrapper's stream_open() under fopen(), a comparator under usort() —
 * lands there too, but runs a function, method or object of its own, or with
 * arguments of its own. One that runs the handler's own with four arguments, in
 * the place of a call that set another handler, is told by the message, asked for
 * only while a handler stands: none does while the call runs, unless it set one.
 * One in the place of a call that set none: see
 * oxphp_error_handler_call_state_from().
 *
 * Unsure where a frame entered from C stands there in another shape. The call
 * can run in one: in a __call() or __callStatic() that is not taken for the
 * handler's, or in the destructors of its frame's own variables, which the
 * engine runs once the frame is off the chain, entered from the frame it was. A
 * destructor or magic method run later from that frame, the call long returned,
 * looks the same.
 * SYNC: php-src Zend/zend_vm_def.h zend_leave_helper — 8.4.29 :3005-3006,
 *       8.5.14 :3058-3059, 8.6.1 :3081-3082. */
static oxphp_error_handler_call_state oxphp_error_handler_call_state_of(
        const oxphp_error_handler_call *rec, const zend_execute_data *from,
        const zend_execute_data *bottom) {
    for (const zend_execute_data *ex = from; ex != NULL && ex != bottom; ex = ex->prev_execute_data) {
        if (ex->prev_execute_data != rec->caller) {
            continue;
        }
        if (!(ZEND_CALL_INFO(ex) & ZEND_CALL_TOP)) {
            return OXPHP_ERROR_HANDLER_CALL_RETURNED;
        }
        return oxphp_error_handler_call_frame(ex, rec)
                && (ZEND_CALL_NUM_ARGS(ex) == 4 ? oxphp_error_handler_runs_as(&rec->handler, ex->func)
                                                      && (Z_ISUNDEF(EG(user_error_handler))
                                                          || oxphp_error_handler_frame_has_message(rec, ex))
                                                : oxphp_error_handler_runs_through_call_magic(rec, ex))
            ? OXPHP_ERROR_HANDLER_CALL_RUNNING
            : OXPHP_ERROR_HANDLER_CALL_UNSURE;
    }
    return OXPHP_ERROR_HANDLER_CALL_RETURNED;
}

static oxphp_error_handler_calls *oxphp_error_handler_calls_here(void) {
    return oxphp_current_fiber != NULL ? &oxphp_current_fiber->error_handler_calls
                                       : &oxphp_error_handler_calls_of_nobody;
}

/* The same question from code on any stack. Of a call made on another one — a
 * Fiber of the application's, the request's own — the frames are not at hand.
 *
 * A frame that looks like the call is not it once the handler stands again at the
 * depth the call began at: the engine puts it there as the call returns, and C
 * has then called the handler itself as a callback, from the same place. A
 * handler that takes the one below it off and sets itself inside its call reads
 * as returned too, which at worst leaves a reference on it. So does a doubt: once
 * no handler stands, as in a call of the next one, the frame of a callback would
 * read as the call again. */
static oxphp_error_handler_call_state oxphp_error_handler_call_state_from(
        const oxphp_error_handler_call *rec, const zend_fiber_context *context,
        const zend_execute_data *from, const zend_execute_data *bottom) {
    if (rec->returned) {
        return OXPHP_ERROR_HANDLER_CALL_RETURNED;
    }
    if (rec->context != context) {
        return OXPHP_ERROR_HANDLER_CALL_UNSURE;
    }
    if (rec->depth == zend_stack_count(&EG(user_error_handlers))
            && oxphp_error_handler_is(&rec->handler, &EG(user_error_handler))) {
        return OXPHP_ERROR_HANDLER_CALL_RETURNED;
    }
    return rec->doubted ? OXPHP_ERROR_HANDLER_CALL_UNSURE
                        : oxphp_error_handler_call_state_of(rec, from, bottom);
}

/* Off the list, with the reference the caller takes over. */
static void oxphp_error_handler_call_take(oxphp_error_handler_calls *calls, int i, zval *handler) {
    oxphp_error_handler_call *rec = &calls->items[i];
    ZVAL_COPY_VALUE(handler, &rec->handler);
    zend_string_release(rec->message);
    calls->count--;
    memmove(rec, rec + 1, (calls->count - i) * sizeof(*rec));
}

/* Note the calls on `context` that a bailout cut short, and give back for each
 * the reference on its handler that the engine holds until the call returns: it
 * went with the C frame. The list still holds one, so nothing is freed.
 *
 * Told by the frames from `from` to `bottom`: a call running on them, if they are
 * `abandoned`. And, with no handler on the thread, the last call not noted as
 * over, where its frame is gone: the engine puts the handler back as a call
 * returns, unless PHP bailed out first — in an E_USER_ERROR that the handler left
 * to it, or in the call, when PHP caught the bailout itself.
 *
 * Whether that last call is one cut short.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend.c zend_error_zstr_at();
 *       8.4.29 ext/opcache/ZendAccelerator.c opcache_compile_file() takes the
 *       handler off for a compile, and puts it back after a bailout out of one
 *       as well */
static bool oxphp_error_handler_calls_cut_short(oxphp_error_handler_calls *calls,
                                                const zend_fiber_context *context,
                                                const zend_execute_data *from,
                                                const zend_execute_data *bottom,
                                                bool abandoned) {
    bool last = true;
    bool last_cut_short = false;
    for (int i = calls->count - 1; i >= 0; i--) {
        oxphp_error_handler_call *rec = &calls->items[i];
        if (rec->returned) {
            continue;
        }
        if (!rec->cut_short) {
            oxphp_error_handler_call_state state =
                oxphp_error_handler_call_state_from(rec, context, from, bottom);
            if (state == OXPHP_ERROR_HANDLER_CALL_RUNNING
                    ? abandoned
                    : state == OXPHP_ERROR_HANDLER_CALL_RETURNED
                        && last && Z_ISUNDEF(EG(user_error_handler))) {
                ZEND_ASSERT(!Z_REFCOUNTED(rec->handler) || Z_REFCOUNT(rec->handler) > 1);
                Z_TRY_DELREF(rec->handler);
                rec->cut_short = true;
            }
        }
        if (last) {
            last_cut_short = rec->cut_short;
            last = false;
        }
    }
    return last_cut_short;
}

/* The handler of the innermost call that has not returned back on the thread, as
 * the engine puts it as the call returns: not over one set inside the call, but
 * over none, as after a set_error_handler(null) in there. With no handler on the
 * thread the last call not noted as over is that one, since what takes a handler
 * off once its call has returned takes the call off the list first. It may be
 * suspended in a Fiber of the application's and still return, with a reference of
 * its own. Every other call cut short is over with that. */
static void oxphp_error_handler_put_back_of(oxphp_error_handler_calls *calls) {
    for (int i = calls->count - 1; i >= 0 && Z_ISUNDEF(EG(user_error_handler)); i--) {
        if (!calls->items[i].returned) {
            oxphp_error_handler_call_take(calls, i, &EG(user_error_handler));
        }
    }
    for (int i = 0; i < calls->count; i++) {
        calls->items[i].returned |= calls->items[i].cut_short;
    }
}

/* After a bailout. */
static void oxphp_error_handler_put_back(const oxphp_vm_stack_mark *mark) {
    bool frames = oxphp_bailout_frame.frame != NULL && oxphp_bailout_frame.context == mark->context;
    oxphp_error_handler_calls *calls = oxphp_error_handler_calls_here();
    oxphp_error_handler_calls_cut_short(calls, mark->context,
                                        frames ? oxphp_bailout_frame.frame : NULL,
                                        mark->execute_data, true);
    oxphp_error_handler_put_back_of(calls);
}

/* After one that PHP caught itself, whose frames are gone. */
static void oxphp_error_handler_put_back_swallowed(void) {
    oxphp_error_handler_calls *calls = oxphp_error_handler_calls_here();
    oxphp_error_handler_calls_cut_short(calls, EG(current_fiber_context),
                                        EG(current_execute_data), NULL, false);
    oxphp_error_handler_put_back_of(calls);
}

/* Whether a call is over, asked while a handler stands to tell it by: a call puts
 * its handler back over none, so one begun at this depth of handlers or a deeper
 * one is over once one stands here. */
static bool oxphp_error_handler_call_is_over(oxphp_error_handler_call *rec,
                                             const zend_fiber_context *context,
                                             const zend_execute_data *from,
                                             const zend_execute_data *bottom) {
    switch (oxphp_error_handler_call_state_from(rec, context, from, bottom)) {
        case OXPHP_ERROR_HANDLER_CALL_RETURNED:
            return true;
        case OXPHP_ERROR_HANDLER_CALL_RUNNING:
            return false;
        default:
            rec->doubted |= rec->context == context;
            return rec->depth >= zend_stack_count(&EG(user_error_handlers));
    }
}

/* Let go of the calls that are over: with no handler standing, those noted as
 * over while one did. What is let go of can run a destructor, which can change
 * the list, so it is looked through anew. */
static void oxphp_error_handler_calls_settle(oxphp_error_handler_calls *calls) {
    for (int i = calls->count - 1; i >= 0; i--) {
        oxphp_error_handler_call *rec = &calls->items[i];
        if (Z_ISUNDEF(EG(user_error_handler))
                ? !rec->returned
                : !oxphp_error_handler_call_is_over(rec, EG(current_fiber_context),
                                                    EG(current_execute_data), NULL)) {
            continue;
        }
        zval dead;
        oxphp_error_handler_call_take(calls, i, &dead);
        zval_ptr_dtor(&dead);
        i = calls->count;
    }
}

/* How many ini quiet windows are open on this thread (oxphp_ini_quiet_begin()).
 * Inside one the handler slot and stack are the window's, not the
 * application's: a set or restore there says nothing about the calls below, and
 * a call made there is not one of them. */
static __thread int oxphp_ini_quiet_depth = 0;

/* Past a set or a restore, an empty slot no longer says that a call has not
 * returned, so what it says is settled ahead of one. With no handler standing,
 * every call not noted as over is still out — it runs, or waits in a Fiber — and
 * the handler the application takes off is one it set inside the call; unless PHP
 * caught a fatal that ended the call, and the handler goes back first. */
void oxphp_fiber_error_handler_changing(void) {
    if (oxphp_schedulers_on_thread == 0 || oxphp_ini_quiet_depth > 0) {
        return;
    }
#if PHP_VERSION_ID >= 80500
    /* After a fatal that PHP caught itself, "none" is what it left rather than what
     * the engine has in force. */
    if (UNEXPECTED(CG(unclean_shutdown))) {
        oxphp_error_handler_mask_put_back();
    } else {
        oxphp_error_handler_deaf_lift();
    }
#endif
    oxphp_error_handler_calls *calls = oxphp_error_handler_calls_here();
    if (UNEXPECTED(CG(unclean_shutdown))
            && oxphp_error_handler_calls_cut_short(calls, EG(current_fiber_context),
                                                   EG(current_execute_data), NULL, false)) {
        oxphp_error_handler_put_back_of(calls);
    }
    oxphp_error_handler_calls_settle(calls);
    if (calls != &oxphp_error_handler_calls_of_nobody) {
        oxphp_error_handler_calls_settle(&oxphp_error_handler_calls_of_nobody);
    }
}

void oxphp_fiber_error_handler_changed(void) {
#if PHP_VERSION_ID >= 80500
    if (oxphp_ini_quiet_depth > 0) {
        return;
    }
    oxphp_error_handler_mask = EG(user_error_handler_error_reporting);
    oxphp_error_handler_deaf_again();
#endif
}

/* zend_call_function() pushes the handler's frame at the top of the VM stack
 * right after resolving the callable, so the top is where it goes, or the start
 * of the next page.
 *
 * Nothing here may run PHP code: the engine is reporting the error, and only
 * around the handler's own call does it put a compilation in progress aside and
 * stop recording errors for the inheritance cache; an exception thrown here
 * would stand in for the error, which the engine then reports nowhere. So of
 * the calls that have returned, only those whose copy is of the handler that
 * stands now are let go of here: the slot holds a reference as well, so that is
 * a decrement and no more. Not even a buffering as a possible cycle root, since
 * a full root buffer runs the collector, destructors and all, on the spot; the
 * slot's own release buffers the handler later. Any other copy can be the last
 * reference to a handler set and dropped since, and to all that it holds, and
 * stays until the next set_error_handler() or restore_error_handler(), or until
 * the request or task ends. It is noted as over: a handler that sets the next one
 * inside its call leaves one such copy a call, from one place on the stack, where
 * a later call stands in for an earlier one.
 * SYNC: php-src Zend/zend.c zend_error_zstr_at() — 8.4.28 :1533-1551, 8.5.13
 *       :1582-1600, 8.6.0 :1585-1602; Zend/zend_gc.c gc_possible_root_when_full()
 *       — 8.4.28 :665, 8.5.13 :702, 8.6.0 :701. */
static void oxphp_error_handler_call_observer(int type, zend_string *file, uint32_t line,
                                              zend_string *message) {
    (void) file;
    (void) line;
    /* The report of an uncaught exception, the only one an observer is given with
     * E_DONT_BAIL. Not in oxphp_bailout_frame_cb(): the server's error callback,
     * which reads the class, is installed over that one and runs first.
     * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_exceptions.c zend_error_va(),
     *       zend_exception_error() */
    if (type == (E_ERROR | E_DONT_BAIL) && oxphp_current_fiber != NULL
            && oxphp_current_fiber->late_exception_class != NULL) {
        const zend_string *name = oxphp_current_fiber->late_exception_class->name;
        oxphp_bridge_note_thrown_class(ZSTR_VAL(name), ZSTR_LEN(name));
    }
#if PHP_VERSION_ID >= 80500
    /* The engine reports an error of the fatal class once it has shown those it
     * kept and put the level back itself. An E_USER_ERROR need not end in a
     * bailout, which would say the same. */
    if (type & E_FATAL_ERRORS) {
        oxphp_error_handler_deaf_at = 0;
    }
#endif
    if (oxphp_schedulers_on_thread == 0 || !oxphp_error_handler_will_be_called(type)) {
        return;
    }
    if (oxphp_compile_is_open()) {
        oxphp_errors_heard++;
    }
    /* Not in an ini quiet window, whose handler goes as the window closes: counted
     * with the request's calls, a fatal later in the request can take the call
     * for one it cut short and put the handler back in the request's slot. */
    if (oxphp_ini_quiet_depth > 0) {
        return;
    }
    oxphp_error_handler_calls *calls = oxphp_error_handler_calls_here();
    uint8_t kept = 0;
    for (uint8_t i = 0; i < calls->count; i++) {
        oxphp_error_handler_call *rec = &calls->items[i];
        rec->returned = oxphp_error_handler_call_is_over(rec, EG(current_fiber_context),
                                                         EG(current_execute_data), NULL);
        if (rec->returned && oxphp_error_handler_is(&rec->handler, &EG(user_error_handler))) {
            Z_TRY_DELREF(rec->handler);
            zend_string_release(rec->message);
            continue;
        }
        calls->items[kept++] = *rec;
    }
    calls->count = kept;
    if (kept == OXPHP_ERROR_HANDLER_CALLS) {
        calls->missed = true;
        return;
    }
    oxphp_error_handler_call *rec = &calls->items[calls->count++];
    ZVAL_COPY(&rec->handler, &EG(user_error_handler));
    rec->context = EG(current_fiber_context);
    rec->call = (const zend_execute_data *) EG(vm_stack_top);
    rec->page = EG(vm_stack);
    rec->caller = EG(current_execute_data);
    rec->message = zend_string_copy(message);
    rec->depth = zend_stack_count(&EG(user_error_handlers));
    rec->returned = false;
    rec->doubted = false;
    rec->cut_short = false;
}

/* At a park inside a call: the handler goes back on the thread for what the
 * worker runs meanwhile, while the thread is as the call left it — no handler,
 * at the depth the call began at. One set or restored since is the worker's
 * already. The innermost call that may still be running decides, since the
 * handler it was made with is the one that stands once it returns; so one the
 * walk is unsure of lends nothing, and once a call has gone unrecorded, no park
 * lends. `doubted` is not asked for: a handler that has changed its $message gets
 * it from one it set and took off again, and is still the one running. */
static void oxphp_error_handler_lend(oxphp_request_fiber *fiber) {
    const oxphp_error_handler_calls *calls = &fiber->error_handler_calls;
    fiber->error_handler_lent = 0;
    /* Its frames are walked from where it suspended, which names live frames
     * only while it is suspended. */
    if (calls->count == 0
            || calls->missed
            || Z_TYPE(EG(user_error_handler)) != IS_UNDEF
            || fiber->zf->context.status != ZEND_FIBER_STATUS_SUSPENDED) {
        return;
    }
    for (int i = calls->count - 1; i >= 0; i--) {
        const oxphp_error_handler_call *rec = &calls->items[i];
        oxphp_error_handler_call_state state =
            oxphp_error_handler_call_state_of(rec, fiber->zf->execute_data, fiber->zf->stack_bottom);
        if (state == OXPHP_ERROR_HANDLER_CALL_RETURNED) {
            continue;
        }
        if (state == OXPHP_ERROR_HANDLER_CALL_RUNNING
                && rec->depth == zend_stack_count(&EG(user_error_handlers))) {
            ZVAL_COPY(&EG(user_error_handler), &rec->handler);
            fiber->error_handler_lent = (uint8_t) (i + 1);
        }
        return;
    }
}

/* At the resume: off the thread again if the lent handler still stands there, so
 * the call goes on as the engine left it. One that what the worker ran set in its
 * place is the worker's now and stays, and the engine lets go of its own copy
 * when the call returns — unless what was set is no handler at all, over which
 * the engine puts its copy back, as for a set_error_handler(null) the handler
 * itself makes. */
static void oxphp_error_handler_take_back(oxphp_request_fiber *fiber) {
#if PHP_VERSION_ID >= 80500
    oxphp_error_handler_deaf_at = fiber->error_handler_deaf_at;
    oxphp_error_handler_deaf_again();
#endif
    if (fiber->error_handler_lent == 0) {
        return;
    }
    const oxphp_error_handler_call *rec = &fiber->error_handler_calls.items[fiber->error_handler_lent - 1];
    fiber->error_handler_lent = 0;
    if (oxphp_error_handler_is(&EG(user_error_handler), &rec->handler)) {
        /* A decrement, never the last reference since the record holds one: a
         * release would buffer the handler as a possible cycle root, and a full
         * buffer runs the collector, destructors and all, in the middle of the
         * resume (see oxphp_error_handler_call_observer()). */
        Z_TRY_DELREF(EG(user_error_handler));
        ZVAL_UNDEF(&EG(user_error_handler));
    }
}

/* Mark the calls that have returned as a request or task parks with a handler on
 * the thread. One the worker runs meanwhile can take that handler off, and an
 * empty slot would then say they have not. Nothing is let go of: no PHP may run
 * here. */
static void oxphp_error_handler_calls_mark_returned(oxphp_request_fiber *fiber) {
    if (fiber->zf->context.status != ZEND_FIBER_STATUS_SUSPENDED) {
        return;
    }
    for (int i = 0; i < fiber->error_handler_calls.count; i++) {
        oxphp_error_handler_call *rec = &fiber->error_handler_calls.items[i];
        rec->returned = oxphp_error_handler_call_is_over(rec, &fiber->zf->context,
                                                         fiber->zf->execute_data,
                                                         fiber->zf->stack_bottom);
    }
}

/* The same for the calls made with no request or task running. */
static void oxphp_error_handler_calls_of_nobody_note(void) {
    oxphp_error_handler_calls *calls = &oxphp_error_handler_calls_of_nobody;
    if (EXPECTED(calls->count == 0) || Z_ISUNDEF(EG(user_error_handler))) {
        return;
    }
    for (int i = 0; i < calls->count; i++) {
        oxphp_error_handler_call *rec = &calls->items[i];
        rec->returned = oxphp_error_handler_call_is_over(rec, EG(current_fiber_context),
                                                         EG(current_execute_data), NULL);
    }
}

/* Where a fatal that PHP caught itself ended the call, nothing else will put the
 * handler back for the worker. A call that may still be running puts it back itself,
 * and runs without it until then. */
static void oxphp_error_handler_park(oxphp_request_fiber *fiber) {
#if PHP_VERSION_ID >= 80500
    oxphp_error_handler_deaf_lift();
    fiber->error_handler_deaf_at = oxphp_error_handler_deaf_at;
    oxphp_error_handler_deaf_at = 0;
#endif
    if (EXPECTED(fiber->error_handler_calls.count == 0)) {
        fiber->error_handler_lent = 0;
        return;
    }
    if (!Z_ISUNDEF(EG(user_error_handler))) {
        oxphp_error_handler_calls_mark_returned(fiber);
    }
    oxphp_error_handler_lend(fiber);
    if (UNEXPECTED(fiber->php_state.unclean_shutdown)
            && oxphp_error_handler_calls_cut_short(&fiber->error_handler_calls, &fiber->zf->context,
                                                   fiber->zf->execute_data, fiber->zf->stack_bottom,
                                                   false)) {
        oxphp_error_handler_put_back_of(&fiber->error_handler_calls);
    }
}

/* Letting go of a copy can run a destructor. */
static void oxphp_error_handler_calls_drop(oxphp_error_handler_calls *calls) {
    calls->missed = false;
    while (calls->count > 0) {
        zval dead;
        oxphp_error_handler_call_take(calls, calls->count - 1, &dead);
        zval_ptr_dtor(&dead);
    }
}

/* Once no call can still be running: at the end of the request or task, and at
 * teardown. */
static void oxphp_error_handler_calls_release(oxphp_request_fiber *fiber) {
    fiber->error_handler_lent = 0;
    oxphp_error_handler_calls_drop(&fiber->error_handler_calls);
}

/* Drop the changes `fiber` was noted for. */
static void oxphp_ini_changes_forget(oxphp_request_fiber *fiber) {
    if (fiber->php_state.ini_changed) {
        zend_hash_destroy(fiber->php_state.ini_changed);
        FREE_HASHTABLE(fiber->php_state.ini_changed);
        fiber->php_state.ini_changed = NULL;
    }
}

/* Defined with the locale, mbstring settings and time zone per request below. */
static void oxphp_fiber_free_regional(oxphp_request_fiber *fiber);

/* Free per-fiber owned state at teardown: the task-mode payload (reconstructed
 * closure, captured return value, captured-exception strings) and any parked
 * unhandled-exception capture. The borrowed task_args belong to the Rust driver
 * and are NOT touched here. The task_* fields are a no-op for HTTP request
 * fibers (they stay zeroed/UNDEF); php_state.unhandled_exc is a no-op for
 * task-mode fibers (only HTTP request fibers ever park one) and is normally NULL
 * even for request fibers — non-NULL only when a request fiber is destroyed
 * while suspended in a shutdown function with a capture parked. Single source of
 * truth shared by oxphp_async_sched_release and oxphp_scheduler_destroy so all
 * paths free the same set of fields. */
static void oxphp_fiber_free_task_payload(oxphp_request_fiber *fiber) {
    if (!Z_ISUNDEF(fiber->task_closure)) {
        zval_ptr_dtor(&fiber->task_closure);
        ZVAL_UNDEF(&fiber->task_closure);
    }
    if (!Z_ISUNDEF(fiber->task_retval)) {
        zval_ptr_dtor(&fiber->task_retval);
        ZVAL_UNDEF(&fiber->task_retval);
    }
    if (fiber->task_static_vars) {
        HashTable *statics = fiber->task_static_vars;
        fiber->task_static_vars = NULL;
        zend_array_destroy(statics);
    }
    oxphp_task_exc_free(fiber);
    if (fiber->php_state.unhandled_exc) {
        oxphp_bridge_free_unhandled(fiber->php_state.unhandled_exc);
        fiber->php_state.unhandled_exc = NULL;
    }
    /* Same shape again: a parked request holds the content type its response was
     * going to carry, and resuming hands it back to SG(sapi_headers). Torn down
     * while parked, this is the only place left to give it back. */
    if (fiber->php_state.sapi_mimetype) {
        efree(fiber->php_state.sapi_mimetype);
        fiber->php_state.sapi_mimetype = NULL;
    }
    /* With the header list and the engine's copies of its superglobals, both
     * moved off the thread by the park. A fiber that resumed holds an empty
     * list and IS_UNDEF slots, which these leave as they are. */
    zend_llist_destroy(&fiber->php_state.sapi_headers);
    for (int i = 0; i < 6; i++) {
        zval_ptr_dtor_nogc(&fiber->php_state.http_globals[i]);
        ZVAL_UNDEF(&fiber->php_state.http_globals[i]);
    }
    /* And the output buffers it parked, with everything written into them and
     * any handler a script installed over them. A fiber torn down while parked
     * has no response left for them to be ended into. */
    oxphp_output_stack_free(&fiber->php_state.ob_handlers);
    fiber->php_state.ob_active = NULL;
    fiber->php_state.ob_running = NULL;
    if (fiber->php_state.output_start_filename) {
        zend_string_release(fiber->php_state.output_start_filename);
        fiber->php_state.output_start_filename = NULL;
    }
    oxphp_url_rewriter_drop(fiber);
    /* And the header callback it parked, for headers that will not be sent. */
    oxphp_header_callback_drop(&fiber->php_state.header_callback);
    zval_ptr_dtor_nogc(&fiber->php_state.last_http_headers);
    ZVAL_UNDEF(&fiber->php_state.last_http_headers);
    if (fiber->php_state.strtok_string) {
        zend_string_release(fiber->php_state.strtok_string);
        fiber->php_state.strtok_string = NULL;
        fiber->php_state.strtok_last = NULL;
    }
    oxphp_fiber_drop_zlib(fiber);
    /* And the class names it parked, for lookups that will not finish. */
    oxphp_fiber_drop_autoloading(fiber);
    oxphp_error_handler_calls_release(fiber);

    if (fiber->php_state.last_error_message) {
        zend_string_release(fiber->php_state.last_error_message);
        fiber->php_state.last_error_message = NULL;
    }
    if (fiber->php_state.last_error_file) {
        zend_string_release(fiber->php_state.last_error_file);
        fiber->php_state.last_error_file = NULL;
    }
    oxphp_stream_errors_drop(fiber);
#if PHP_VERSION_ID >= 80500
    /* And the backtrace of its last fatal, with everything that fatal's frames
     * were given. */
    zval_ptr_dtor(&fiber->php_state.last_fatal_error_backtrace);
    ZVAL_UNDEF(&fiber->php_state.last_fatal_error_backtrace);
#endif
    /* And the shutdown functions it registered, with everything they were
     * holding — the closures, and the arguments they were registered with. A
     * fiber torn down while parked has no end of a request left to run them at,
     * so they are destroyed rather than called, which is what a request that
     * never finishes gets from every other SAPI too. */
    if (fiber->php_state.shutdown_functions) {
        zend_hash_destroy(fiber->php_state.shutdown_functions);
        FREE_HASHTABLE(fiber->php_state.shutdown_functions);
        fiber->php_state.shutdown_functions = NULL;
    }
    /* And its tick functions, the same way. */
    oxphp_tick_functions_drop(&fiber->php_state.tick_functions);
    /* And the ini values it parked. Nothing to put back: parking already put
     * every entry back, so only the kept values are left to release. */
    if (fiber->php_state.ini_parked) {
        zend_hash_destroy(fiber->php_state.ini_parked);
        FREE_HASHTABLE(fiber->php_state.ini_parked);
        fiber->php_state.ini_parked = NULL;
    }
    if (fiber->php_state.open_basedir) {
        efree(fiber->php_state.open_basedir);
        fiber->php_state.open_basedir = NULL;
    }
    oxphp_ini_changes_forget(fiber);
    if (fiber->php_state.cwd_parked) {
        efree(fiber->php_state.cwd_parked);
        fiber->php_state.cwd_parked = NULL;
    }
    /* And the locale, mbstring settings and time zone it parked with. */
    oxphp_fiber_free_regional(fiber);
    /* And the body it parked, with the temp files of its uploads. A fiber torn
     * down while parked never reaches the end of a request that would have
     * released them, and the worker's resource list — the only other thing that
     * would close the stream — is about to go away with the worker itself, which
     * is too late to keep upload_tmp_dir clean. The same goes for what its
     * earlier body parses left, and for its php://input streams, in the order
     * the end of a request releases them. */
    oxphp_close_input_handles(&fiber->input_handles);
    free(fiber->input_handles.items);
    fiber->input_handles = (oxphp_stream_handles) {0};
    oxphp_release_superseded_parses(&fiber->superseded_parses, fiber->php_state.request_body_res,
                                    fiber->php_state.rfc1867_uploaded_files);
    oxphp_destroy_uploaded_files(&fiber->php_state.rfc1867_uploaded_files);
    fiber->php_state.request_body = NULL;
    oxphp_release_body(&fiber->php_state.request_body_res);
    /* Request-fiber state, like unhandled_exc above: only a fiber destroyed
     * while parked still holds these, since resuming hands them back to the
     * symbol table. Released here so worker teardown does not leak the arrays. */
    for (size_t i = 0; i < OXPHP_SYMBOL_GLOBAL_COUNT; i++) {
        if (!Z_ISUNDEF(fiber->php_state.symbol_globals[i])) {
            zval_ptr_dtor(&fiber->php_state.symbol_globals[i]);
            ZVAL_UNDEF(&fiber->php_state.symbol_globals[i]);
        }
    }
    for (size_t i = 0; i < OXPHP_FILTER_INPUT_COUNT; i++) {
        zval_ptr_dtor_nogc(&fiber->php_state.filter_input[i]);
        ZVAL_UNDEF(&fiber->php_state.filter_input[i]);
    }
}

/* Release a fiber's execution resources — the Fiber object it runs as, and with
 * it the C and VM stacks the engine allocated for that object. Called for a dead
 * fiber that is to be used again, and at scheduler teardown, where a fiber can
 * still be suspended in the middle of its request or task.
 *
 * The Fiber object's destructor is what resumes such a fiber with a graceful
 * exit, so the work unwinds through the loop's zend_try instead of being
 * abandoned with its C and VM stacks live. It is called explicitly rather than
 * left to the reference drop below, because the drop is not guaranteed to reach
 * it: a request that handed \Fiber::getCurrent() to something outliving the
 * request keeps the object alive past that drop, and an unwind deferred to then
 * would run on a loop frame whose fiber pointer the caller has already freed.
 *
 * Every live fiber has an object, so there is no NULL case to skip: the two
 * lists oxphp_scheduler_destroy walks are disjoint (both recycle paths unlink
 * from the active list before pushing onto the free list), so no fiber reaches
 * here twice. */
static void oxphp_fiber_release(oxphp_request_fiber *fiber) {
    if (oxphp_installed_fiber == fiber) {
        oxphp_installed_fiber = NULL;
    }
    zend_object *obj = &fiber->zf->std;
    if (!(OBJ_FLAGS(obj) & IS_OBJ_DESTRUCTOR_CALLED)) {
        GC_ADD_FLAGS(obj, IS_OBJ_DESTRUCTOR_CALLED);
        obj->handlers->dtor_obj(obj);
    }
    OBJ_RELEASE(obj);
    fiber->zf = NULL;
}

/* Release one fiber, containing a fatal raised by its unwind.
 *
 * Releasing a request fiber now runs PHP — the destructor resumes it with a
 * graceful exit, and the request unwinds through finally blocks, object
 * destructors and shutdown functions, any of which can raise a fatal. The
 * engine forwards a fiber's bailout to whoever resumed it (zend_fiber_switch_to
 * calls zend_bailout() on the resumer's stack), so without this it would
 * longjmp straight out of the loop below, leaving every remaining fiber with a
 * live C stack, a bridge context and a task payload, and the list head
 * dangling. One request's bad shutdown must not cost the worker the rest of its
 * teardown.
 *
 * The object reference is deliberately left alone on that path: after a bailout
 * the only safe thing to do with this fiber is stop touching it. */
static void oxphp_fiber_release_guarded(oxphp_request_fiber *fiber) {
    const uint32_t switch_blocks = oxphp_switch_blocks();
    zend_try {
        oxphp_fiber_release(fiber);
    } zend_catch {
        oxphp_switch_blocks_return_to(switch_blocks);
        CG(unclean_shutdown) = 0;
        /* Under a guard — but not for the reason the two discards in the fiber
         * loop give, because there is no recovery below this one to protect:
         * this function never calls oxphp_recover_from_bailout. What the guard
         * keeps alive is the caller. oxphp_scheduler_destroy walks every
         * remaining fiber through here, and a fatal out of one dying request's
         * destructor, left to leave the way it came, would take the rest of that
         * walk with it — every fiber after it keeps its C stack, its bridge
         * context and its task payload, and the list head dangles. Not every
         * bailout caught here has been through php_error_cb either: a write to a
         * cancelled request makes a bare one, with nothing flagged, so an
         * exception arriving here can still have a destructor to run.
         *
         * Switching blocked around it because the destructor is user code and
         * this is a teardown walk: a fiber that parked here is one the walk has
         * already passed and will not come back to.
         *
         * And CG(unclean_shutdown) lowered on both sides. Before, so a generator
         * the destructor reaches still runs its finally blocks rather than being
         * closed the short way. After, because a bailout this guard swallows
         * raises the flag again on its way out and nothing below would lower it
         * — every remaining fiber in the walk would then be torn down in that
         * state, which is the failure this guard exists to prevent, arriving by
         * another door. With the rest of what a fatal raises over the thread:
         * the objects of the fibers still to come have destructors to run. */
        zend_fiber_switch_block();
        zend_try {
            oxphp_discard_pending_exception();
        } zend_end_try();
        oxphp_switch_blocks_return_to(switch_blocks);
        oxphp_swallowed_fatal_lift();
        oxphp_error_handler_put_back_swallowed();
    } zend_end_try();

    /* Raised by the park callback if this unwind ended a connect in the middle of
     * its wait, and meant to last no longer than the connect. A fatal out of the
     * unwind can leave it up, and nothing else on this thread would lower it. */
    oxphp_bridge_net_set_abort(0);
}

/* Defined with the locale, mbstring settings and time zone per request below. */
static void oxphp_fiber_unpark_settings(oxphp_request_fiber *fiber);
static void oxphp_settings_to_floor(void);

/* Defined with the parking of a request, which takes the rewriter's state along. */
static void oxphp_url_rewriter_unpark(oxphp_request_fiber *fiber);
static void oxphp_url_rewriter_release(void);

/* Defined with the ini directives a request takes along. */
static void oxphp_fiber_unpark_ini(oxphp_request_fiber *fiber);

/* Tear down a fiber that is still in the middle of its request. */
static void oxphp_scheduler_destroy_active(oxphp_request_fiber *fiber) {
    /* The destructor below resumes the fiber without the scheduler, so its
     * suspension is ended here, as every other resume does. Left in place, the
     * descriptor set it points at belongs to a frame the unwind has already
     * returned from, and the socket hooks — which check claims for code
     * outside any fiber, as this unwind is — would read it and refuse the
     * fiber its own connection. */
    oxphp_fiber_clear_suspend(fiber);
    /* Its session back on the thread for the unwind, which writes and closes
     * it on the way out as the end of any request does — an open one
     * through the handler it was opened with. */
    oxphp_session_release_orphan();
    oxphp_session_restore(fiber);
    /* And its output buffers: one that waits in an output handler is unwound
     * through the code that takes that handler off the stack and frees it, and
     * gives what it returned to the one below. The URL rewriter's reads what it
     * appends from the thread, so that comes back too.
     * What the unwind leaves of them goes back for the payload's free below.
     * (A task has been unwound by now, see oxphp_fiber_dtor_obj().) */
    oxphp_output_stack_unpark(fiber);
    oxphp_url_rewriter_unpark(fiber);
    /* And its settings and ini, which its finally blocks and destructors write files and
     * format under, and are restricted by. A task's ini never left the thread. */
    oxphp_fiber_unpark_settings(fiber);
    if (!fiber->task_mode) {
        oxphp_fiber_unpark_ini(fiber);
    }
    /* Before the bridge context below: the unwind runs PHP, which still
     * reads it. */
    oxphp_fiber_release_guarded(fiber);
    oxphp_settings_to_floor();
    oxphp_url_rewriter_release();
    oxphp_output_stack_park(fiber);
    /* And after it, for the same reason: the unwind is PHP, so the request
     * is still using — and can still take — a socket stream on its way out.
     * A fiber suspended mid-request may hold claims whose entries would name
     * freed memory once it is gone; fibers on the free list below released
     * theirs by completing. */
    oxphp_claim_release_fiber(fiber);
    /* What of its session the unwind did not get as far as releasing — a fatal
     * out of it skips the request's end — and the thread's own handler back. */
    oxphp_session_release_orphan();
    oxphp_session_settle(fiber);
    oxphp_session_slot_wait_end(fiber);
    oxphp_bridge_fiber_drop_ctx(fiber->fiber_id);
    oxphp_fiber_free_task_payload(fiber);
    efree(fiber);
}

void oxphp_scheduler_destroy(oxphp_fiber_scheduler *sched) {
    /* The request parked with its session open goes first, so that the store's
     * lock on that session is let go before the unwind of any other request —
     * PHP, which can open the same session and wait for the lock with the
     * thread — gets to the store. */
    oxphp_request_fiber *holder = sched->session_holder;
    sched->session_holder = NULL;
    if (holder != NULL) {
        if (holder->prev) holder->prev->next = holder->next;
        else sched->fibers_head = holder->next;
        if (holder->next) holder->next->prev = holder->prev;
        else sched->fibers_tail = holder->prev;
        oxphp_scheduler_destroy_active(holder);
    }
    /* Free any remaining active fibers. The head moves past each one once it is
     * freed: the list is walked during a later fiber's teardown, and after a
     * fatal out of it, so it must never name freed memory. */
    oxphp_request_fiber * volatile fiber = sched->fibers_head;
    while (fiber) {
        oxphp_request_fiber *next = fiber->next;
        oxphp_scheduler_destroy_active(fiber);
        sched->fibers_head = next;
        if (next) next->prev = NULL;
        else sched->fibers_tail = NULL;
        fiber = next;
    }
    /* Free the free list. Recycled fibers keep a live (suspended) looping
     * coroutine, so their mmap'd C stack must be released too — a bare efree
     * would leak the stack. */
    fiber = sched->free_list;
    while (fiber) {
        oxphp_request_fiber *next = fiber->next;
        oxphp_fiber_release_guarded(fiber);
        oxphp_fiber_free_task_payload(fiber);
        efree(fiber);
        fiber = next;
    }
    sched->fibers_head = NULL;
    sched->fibers_tail = NULL;
    sched->free_list = NULL;
    sched->fiber_count = 0;

    free(sched->reg_slots);
    sched->reg_slots = NULL;
    sched->reg_mask = 0;
    sched->reg_count = 0;

    /* Stream claims are thread-local, not per scheduler, so the table can only
     * go once nothing holds an entry any more — on a thread running both a
     * request scheduler and a task scheduler, the first of them to be destroyed
     * must not take the other's claims with it. With one scheduler per thread,
     * which is the usual case, the loops above emptied it. */
    oxphp_claim_reset_if_empty();

    /* After the fibers, not before: closing the instance drops every
     * registration they still held, so nothing can report readiness for a fiber
     * that has already been freed. */
    if (sched->timer_fd >= 0) {
        close(sched->timer_fd);
        sched->timer_fd = -1;
    }
    if (sched->epfd >= 0) {
        close(sched->epfd);
        sched->epfd = -1;
    }

    /* No fiber is left to change the list. One copy at a time, so a bailout out of
     * one's destructor leaves the rest to the next turn. Recovered from here: the
     * worker's script goes on after this. */
    while (oxphp_error_handler_calls_of_nobody.count > 0) {
        oxphp_vm_stack_mark mark;
        oxphp_vm_stack_save(&mark);
        zend_try {
            oxphp_error_handler_calls_drop(&oxphp_error_handler_calls_of_nobody);
        } zend_catch {
            oxphp_recover_from_bailout(&mark);
        } zend_end_try();
        oxphp_recover_from_reported_oom();
    }

    /* Last: the teardown above runs the destructors of what the fibers held, on
     * this frame, with a request still parked on the thread until its turn. */
    oxphp_scheduler_release_thread(sched);
}

/* The serve loop has been ended by a fatal error raised between two slices,
 * which leaves by a long jump past the teardown above: put the session of the
 * request parked with it open back on the thread. What follows is the worker
 * script's own shutdown, which writes a session it finds active and closes a
 * save handler it finds open, as the end of any script does — and closing the
 * handler is what lets go of the store's lock on the session. Left off the
 * thread, the module finds nothing open and closes nothing, and the files
 * handler's descriptor keeps the lock for as long as the process lives: every
 * later request with that cookie waits for it holding a worker thread.
 *
 * Anything standing on the thread is given back first, as before every resume.
 * What the other parked requests hold of their sessions stays where it is: a
 * closed session holds no lock, only memory, which the end of the script frees
 * with the rest. */
void oxphp_scheduler_return_session_holder(oxphp_fiber_scheduler *sched) {
    oxphp_request_fiber *holder = sched->session_holder;
    if (holder == NULL) {
        return;
    }
    sched->session_holder = NULL;
    oxphp_session_release_orphan();
    oxphp_session_restore(holder);
}

/* ─── Coroutine Entry Point ────────────────────────────── */

/* Looping coroutine: the fiber's C stack is allocated ONCE and reused for all
 * requests assigned to this fiber. After each request completes, the coroutine
 * suspends back to the scheduler (marking completed=true). The scheduler can
 * then resume it for the next request without mmap/munmap overhead.
 *
 * If the handler suspends mid-request (oxphp_sleep/oxphp_async_await), the
 * scheduler creates additional fibers for concurrent requests. */

/* Capture the in-flight exception into bridge TLS for the worker send path, so
 * the root SERVER span can carry it without any PHP-side integration.
 * EG(exception) must be live (called before OBJ_RELEASE). Reads file/line from
 * the Throwable's own properties (throw origin); oxphp_exception_capture handles
 * class (borrowed, length-delimited), message + getTraceAsString (malloc'd). */
static void oxphp_capture_unhandled(zend_object *ex) {
    const char *cls = NULL;
    char *msg = NULL, *trace = NULL;
    size_t cls_len = 0, msg_len = 0, trace_len = 0;
    oxphp_exception_capture(ex, &cls, &cls_len, &msg, &msg_len, &trace, &trace_len);

    /* Where the capture ended in an exit, that stands there and `ex` is gone.
     * Compared and not kept alive by a reference: a bailout out of the capture
     * would leave the reference, and the trace with it, to the worker's end. */
    const bool stands = EG(exception) == ex;
    zval rv_f, rv_l;
    zval *fz = !stands ? NULL : zend_read_property(ex->ce, ex, "file", sizeof("file") - 1, 1, &rv_f);
    zval *lz = !stands ? NULL : zend_read_property(ex->ce, ex, "line", sizeof("line") - 1, 1, &rv_l);
    const char *file = (fz && Z_TYPE_P(fz) == IS_STRING) ? Z_STRVAL_P(fz) : NULL;
    size_t file_len = (fz && Z_TYPE_P(fz) == IS_STRING) ? Z_STRLEN_P(fz) : 0;
    uint32_t line = (lz && Z_TYPE_P(lz) == IS_LONG) ? (uint32_t)Z_LVAL_P(lz) : 0;

    oxphp_bridge_set_unhandled_exc(cls, cls_len, msg, msg_len, trace, trace_len,
                                   file, file_len, line);
    free(msg);
    free(trace);
}

/* ─── Per-request ini ──────────────────────────────────── */

/* The directives that stay the worker's rather than travelling with a request.
 *
 * max_execution_time is a timer, and there is one per thread: its handler stops
 * the timer whenever the value moves and starts it again unless the move is a
 * restore, so putting it back on every park would stop the running deadline and
 * applying it again on every resume would restart it from the whole limit, each
 * time the request suspends. What a request's limit is and when it runs out is
 * kept with the request instead, apart from the directive (see
 * oxphp_exec_timer_enter()), so the directive itself is only the value
 * ini_get() reports. memory_limit is the ceiling
 * of the thread's one heap, and lowering it is refused outright while more than
 * the new value is mapped — as it is whenever a neighbour holds memory.
 * opcache.enable has a rule of its own, see oxphp_ini_keep_opcache_disabled().
 *
 * session.* settings are the configuration of the session module, which is one
 * per thread, so they stay with the thread; a session parked open takes the
 * handler and serializer it is open with along with it instead (see
 * oxphp_session_lift()). They could not travel with a request anyway:
 * session_set_save_handler() sets session.save_handler to "user" under a flag
 * only it raises, and the handler refuses that value from anyone else, so a
 * request that registered its own handler and then parked would resume on the
 * default one; and every session.* setting refuses to move while a session is
 * active, so none of them could be put back as a request parks with its
 * session open.
 *
 * They stay on the thread while their request is parked. Most are put back as
 * the request that changed them ends (see oxphp_ini_follows_its_request()) —
 * after it has given its session back, so nothing is left active to refuse
 * them. The rest wait for the reset a worker runs between requests with nothing
 * else in flight (see oxphp_ini_waits_for_idle()).
 *
 * SYNC: php-src/ext/session/session.c OnUpdateSaveHandler() /
 *       PHP_FUNCTION(session_set_save_handler) */
static bool oxphp_ini_is_worker_scoped(const zend_ini_entry *entry) {
    return zend_string_equals_literal(entry->name, "max_execution_time")
        || zend_string_equals_literal(entry->name, "memory_limit")
        || zend_string_equals_literal(entry->name, "opcache.enable")
        || zend_string_starts_with_literal(entry->name, "session.");
}

/* The handlers of the directives, by name, as they were before
 * oxphp_ini_watch_changes() stood oxphp_ini_watched_handler() in for each.
 * Recorded once, from the first thread to serve: every thread's directives are
 * copies of the ones registered at startup, handlers included. Read-only from
 * then on. */
static HashTable oxphp_ini_watched;
static pthread_once_t oxphp_ini_watched_once = PTHREAD_ONCE_INIT;
static ZEND_INI_MH(oxphp_ini_watched_handler);

/* open_basedir, which has to travel: a script can only tighten the restriction
 * in force, so one request's left on the thread has another's refused, and the
 * refused one runs under none once the first has ended.
 *
 * Its handler resolves the value against the working directory a script sets it
 * from, and checks it against the restriction in force. Neither may happen
 * again on resume, so the path it resolved travels beside the value
 * (php_state.open_basedir), and the value goes back at a stage where the
 * handler only stores it.
 *
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 main/fopen_wrappers.c OnUpdateBaseDir() */
static bool oxphp_ini_is_open_basedir(const zend_ini_entry *entry) {
    return zend_string_equals_literal(entry->name, "open_basedir");
}

/* The path PHP resolved the boot script's open_basedir to; NULL where it set none. Put
 * back as text, a relative value would name a directory of each request's own, by the
 * one that request has changed to. */
static __thread char *oxphp_open_basedir_of_boot = NULL;

void oxphp_open_basedir_own(void) {
    if (!PG(open_basedir_modified)) {
        return;
    }
    char *path = pestrdup(PG(open_basedir), 1);
    efree(PG(open_basedir));
    if (oxphp_open_basedir_of_boot != NULL) {
        pefree(oxphp_open_basedir_of_boot, 1); /* a loop entered before on this thread */
    }
    oxphp_open_basedir_of_boot = path;
    PG(open_basedir) = path;
    PG(open_basedir_modified) = false;
}

/* The restriction every request starts under. Not for a path the engine is to free. */
static void oxphp_open_basedir_put_back(void) {
    ZEND_ASSERT(!PG(open_basedir_modified));
    if (oxphp_open_basedir_of_boot != NULL) {
        PG(open_basedir) = oxphp_open_basedir_of_boot;
        return;
    }
    const zend_ini_entry *entry = zend_hash_str_find_ptr(EG(ini_directives), ZEND_STRL("open_basedir"));
    zend_string *value = entry->modified ? entry->orig_value : entry->value;
    PG(open_basedir) = value != NULL ? ZSTR_VAL(value) : NULL;
}

void oxphp_open_basedir_disown(void) {
    if (oxphp_open_basedir_of_boot == NULL) {
        return;
    }
    char *path = oxphp_open_basedir_of_boot;
    oxphp_open_basedir_of_boot = NULL;
    if (PG(open_basedir) == path) {
        oxphp_open_basedir_put_back();
    }
    pefree(path, 1);
}

/* The directives that travel with a request across its parks: those whose
 * handler does nothing but store the value where the engine or an extension
 * reads it, so that moving one on every park and resume changes the value and
 * nothing else.
 *
 * The test is the handler itself, not what it does: every other handler is
 * treated as one that acts on the thread as it stores, because some do, and
 * upstream runs a handler only when a script sets the value and once when the
 * request ends. That leaves a few that only validate on the thread as well —
 * error_log, date.timezone, default_mimetype, and include_path while OPcache is
 * enabled, since it replaces that handler with its own (with OPcache off it is
 * the standard setter, and travels). Run on every park, the ones that act would
 * undo what the request did since: the charset and
 * encoding handlers reset mbstring's live encodings, which
 * mb_internal_encoding() sets as well; zlib.output_compression starts an output
 * handler the script may have removed; assert.* and a few others raise a
 * deprecation each time. So those stay on the thread while their request is
 * parked — seen by the requests the worker runs in the meantime, as every
 * directive was before any of them travelled — and are put back at the end of a
 * request as oxphp_ini_goes_back_with() decides.
 *
 * The standard setters are compared by address, against the handler the
 * directive had before oxphp_ini_watched_handler() took its place. Of those
 * named, the first four are the core's own handlers that store and validate and
 * nothing else; they are static there, so they are known by name. open_basedir
 * does more, and travels by a path of its own: see oxphp_ini_is_open_basedir().
 *
 * SYNC: php-src/Zend/zend_ini.h OnUpdate*;
 *       php-src/main/main.c OnSetPrecision() / OnSetSerializePrecision() /
 *       OnUpdateDisplayErrors(); php-src/Zend/zend.c OnUpdateErrorReporting() */
static bool oxphp_ini_travels(const zend_ini_entry *entry) {
    if (oxphp_ini_is_worker_scoped(entry)) {
        return false;
    }
    ZEND_INI_MH((*handler)) = entry->on_modify;
    if (handler == oxphp_ini_watched_handler) {
        handler = (ZEND_INI_MH((*))) zend_hash_find_ptr(&oxphp_ini_watched, entry->name);
    }
    if (handler == NULL
        || handler == OnUpdateBool
        || handler == OnUpdateLong
        || handler == OnUpdateLongGEZero
        || handler == OnUpdateReal
        || handler == OnUpdateString
        || handler == OnUpdateStringUnempty
        || handler == OnUpdateStr
        || handler == OnUpdateStrNotEmpty) {
        return true;
    }
    return zend_string_equals_literal(entry->name, "precision")
        || zend_string_equals_literal(entry->name, "serialize_precision")
        || zend_string_equals_literal(entry->name, "display_errors")
        || zend_string_equals_literal(entry->name, "error_reporting")
        || oxphp_ini_is_open_basedir(entry);
}

/* What a bailout raised inside a handler leaves on the thread, taken before the
 * call so it can be put back after one. _zend_bailout raises the unclean-shutdown
 * flag and the collector's guard and clears the frame pointer on its way out.
 * The engine can leave all three when a restore bails, because it is shutting
 * the request down and the rest of that shutdown resets them; a move here is on
 * a worker that goes on serving, where the flag would be read as the next
 * request's own fatal, the guard would stop every later request's cycles from
 * being collected, and the frame pointer is the one the scheduler or the
 * resuming request stands on.
 *
 * SYNC: php-src/Zend/zend.c _zend_bailout() */
typedef struct {
    zend_execute_data *frame;
    bool unclean_shutdown;
    bool gc_protected;
} oxphp_ini_engine_state;

static void oxphp_ini_engine_save(oxphp_ini_engine_state *e) {
    e->frame = EG(current_execute_data);
    e->unclean_shutdown = CG(unclean_shutdown);
    e->gc_protected = gc_protected();
}

static void oxphp_ini_engine_restore(const oxphp_ini_engine_state *e) {
    EG(current_execute_data) = e->frame;
    CG(unclean_shutdown) = e->unclean_shutdown;
    oxphp_gc_unprotect_after_bailout(e->gc_protected);
}

/* What a directive's handler may report while its value is being moved, kept
 * out of every request.
 *
 * A handler is allowed to diagnose — session.sid_length deprecates any value
 * but its own, every quantity directive warns on a malformed one — and moving a
 * value runs the handler. The moves happen on the scheduler's side of a switch,
 * or after a request has finished, where no request is running to be told: an
 * error handler the application installed would be called outside any request,
 * an EH_THROW left standing would turn the report into an exception nobody can
 * catch, and the report itself would become the last error of whichever request
 * reads error_get_last() next. So for the length of a move there is no user
 * handler, no reporting level, no throwing, and the last error is put back the
 * way it was. The application's stack of earlier handlers is off the thread too,
 * so that a set_error_handler() or restore_error_handler() that code run in
 * here makes works on a stack of its own: whatever that leaves is let go of as
 * the window closes, and the application's handler and stack come back as they
 * were. What that leaves is the server's own log: the SAPI's error
 * callback is handed every report before PHP filters it by level, and logs each
 * one at its own severity. PHP's error_log is filtered by the level and gets
 * none of them but an E_CORE_* report, which PHP passes whatever the level —
 * and a handler that refuses a value without saying why reports
 * nothing to anyone, which is why a refusal is logged by the mover itself (see
 * oxphp_ini_log_refusal()).
 *
 * The level needs holding down, not just lowering once: the error_reporting
 * directive's own handler writes EG(error_reporting), so a move of that entry
 * raises the level for every move after it. oxphp_ini_quiet_hold() is called
 * after each one.
 *
 * And no parking, for as long as all that is held. Moving a value can run user
 * code — a handler that drops the value it had can take the last reference to
 * an object with it, and run its destructor — and code that sleeps or reads a
 * socket parks. Parked here, the request would leave the worker to its
 * neighbours with the application's error handler held in this frame, and come
 * back to put back its own over whatever they had installed; and the pass it
 * was in would come back to a set of modified directives that they had changed
 * under it. Blocked, our suspend points take their blocking path.
 *
 * SYNC: php-src/Zend/zend.c OnUpdateErrorReporting();
 *       php-src/ext/standard/assert.c OnChangeCallback() */
typedef struct {
    zval user_error_handler;
    int user_error_handler_error_reporting;
    zend_stack user_error_handlers;
    zend_stack user_error_handlers_error_reporting;
    int error_reporting;
    zend_error_handling_t error_handling;
    int last_error_type;
    int last_error_lineno;
    zend_string *last_error_message;
    zend_string *last_error_file;
#if PHP_VERSION_ID >= 80500
    zval last_fatal_error_backtrace;
#endif
    oxphp_error_handler_calls *handler_calls;
    uint8_t handler_calls_count;
} oxphp_ini_quiet;

static void oxphp_ini_quiet_begin(oxphp_ini_quiet *q) {
    oxphp_park_blocked++;
    oxphp_ini_quiet_depth++;
    ZVAL_COPY_VALUE(&q->user_error_handler, &EG(user_error_handler));
    ZVAL_UNDEF(&EG(user_error_handler));
    /* An empty slot in here is the window's, and says nothing of the calls below:
     * a fatal would count the last of them as one it cut short. None is added in
     * here (see oxphp_error_handler_call_observer()), so the list stays as it is
     * under a count of none. */
    q->handler_calls = oxphp_error_handler_calls_here();
    q->handler_calls_count = q->handler_calls->count;
    q->handler_calls->count = 0;
    q->user_error_handler_error_reporting = EG(user_error_handler_error_reporting);
    q->user_error_handlers = EG(user_error_handlers);
    q->user_error_handlers_error_reporting = EG(user_error_handlers_error_reporting);
    zend_stack_init(&EG(user_error_handlers), sizeof(zval));
    zend_stack_init(&EG(user_error_handlers_error_reporting), sizeof(int));
    q->error_reporting = EG(error_reporting);
    EG(error_reporting) = 0;
    q->error_handling = EG(error_handling);
    EG(error_handling) = EH_NORMAL;

    q->last_error_type = PG(last_error_type);
    q->last_error_lineno = PG(last_error_lineno);
    q->last_error_message = PG(last_error_message);
    q->last_error_file = PG(last_error_file);
    PG(last_error_type) = 0;
    PG(last_error_lineno) = 0;
    PG(last_error_message) = NULL;
    PG(last_error_file) = NULL;
#if PHP_VERSION_ID >= 80500
    /* And the backtrace of the last fatal beside it: any error a handler
     * raises in here lets go of the one standing on the thread, whatever the
     * level held down above, and a request's own would be gone on resume. */
    ZVAL_COPY_VALUE(&q->last_fatal_error_backtrace, &EG(last_fatal_error_backtrace));
    ZVAL_UNDEF(&EG(last_fatal_error_backtrace));
#endif
}

/* Say that a directive would not move, where an operator will look: the
 * documented consequence of a refusal is a value in the wrong place, and the
 * handler that refused may have said nothing. Through the server log rather
 * than as a report, so the level held down above does not swallow it. */
static void oxphp_ini_log_refusal(const zend_string *name, const char *what) {
    char line[512];
    snprintf(line, sizeof(line), "oxphp: ini directive %s %s", ZSTR_VAL(name), what);
    oxphp_log_server(line);
}

static inline void oxphp_ini_quiet_hold(void) {
    EG(error_reporting) = 0;
}

/* Let go of what code run in the window left in it — the error handlers it set,
 * the slot and the window's own stack, and on 8.5 the backtrace a fatal took —
 * while the window still holds, so that a destructor this runs runs on the same
 * terms as the handler that left it, and an error it raises is the window's.
 * Letting go of one can run a destructor, which can leave another, so they are
 * looked at again, a few times at most. True when a destructor bailed out.
 * SYNC: php-src/Zend/zend_execute_API.c zend_shutdown_executor_values() */
static bool oxphp_ini_quiet_drop_handlers(void) {
    volatile bool bailed = false;
    oxphp_ini_engine_state engine;
    oxphp_ini_engine_save(&engine);
    zend_try {
        for (int round = 0; round < 4; round++) {
#if PHP_VERSION_ID >= 80500
            oxphp_fatal_backtrace_release();
#endif
            if (Z_ISUNDEF(EG(user_error_handler))
                    && zend_stack_is_empty(&EG(user_error_handlers))) {
                break;
            }
            zval handler;
            ZVAL_COPY_VALUE(&handler, &EG(user_error_handler));
            ZVAL_UNDEF(&EG(user_error_handler));
            zend_stack handlers = EG(user_error_handlers);
            zend_stack levels = EG(user_error_handlers_error_reporting);
            zend_stack_init(&EG(user_error_handlers), sizeof(zval));
            zend_stack_init(&EG(user_error_handlers_error_reporting), sizeof(int));
            zend_stack_clean(&levels, NULL, true);
            zend_stack_clean(&handlers, (void (*)(void *)) ZVAL_PTR_DTOR, true);
            zval_ptr_dtor(&handler);
        }
    } zend_catch {
        oxphp_ini_engine_restore(&engine);
        bailed = true;
    } zend_end_try();
    return bailed;
}

/* True when letting go of what the window's code left bailed out: see
 * oxphp_ini_retire_after_bailout(). */
static bool oxphp_ini_quiet_end(oxphp_ini_quiet *q) {
    /* Before anything of the request's is put back: on 8.5 an error a
     * destructor raises lets go of the backtrace standing, and any error stands
     * as the last one. */
    bool bailed = oxphp_ini_quiet_drop_handlers();
#if PHP_VERSION_ID >= 80500
    ZVAL_COPY_VALUE(&EG(last_fatal_error_backtrace), &q->last_fatal_error_backtrace);
#endif
    if (PG(last_error_message)) {
        zend_string_release(PG(last_error_message));
    }
    if (PG(last_error_file)) {
        zend_string_release(PG(last_error_file));
    }
    PG(last_error_type) = q->last_error_type;
    PG(last_error_lineno) = q->last_error_lineno;
    PG(last_error_message) = q->last_error_message;
    PG(last_error_file) = q->last_error_file;

    zend_stack_destroy(&EG(user_error_handlers));
    zend_stack_destroy(&EG(user_error_handlers_error_reporting));
    EG(user_error_handlers) = q->user_error_handlers;
    EG(user_error_handlers_error_reporting) = q->user_error_handlers_error_reporting;
    EG(user_error_handler_error_reporting) = q->user_error_handler_error_reporting;
    ZVAL_COPY_VALUE(&EG(user_error_handler), &q->user_error_handler);
    ZEND_ASSERT(q->handler_calls == oxphp_error_handler_calls_here() && q->handler_calls->count == 0);
    q->handler_calls->count = q->handler_calls_count;
    EG(error_reporting) = q->error_reporting;
    EG(error_handling) = q->error_handling;
    oxphp_ini_quiet_depth--;
    oxphp_park_blocked--;
    return bailed;
}

/* Let go of the callback assert.callback holds, ahead of its handler, which would
 * do it with the callback still in place: a fatal in a destructor that runs
 * leaves the closure there half freed, for the next failed assert() to call and
 * for the thread's exit to free again. Taken out first, nothing names it.
 *
 * The callback is the first field of ext/standard's assert globals, which are not
 * exported. assert.active's entry leads to them, and its offset tells whether
 * they are laid out as here; if not, all of it is left to the handler.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/standard/assert.c OnChangeCallback(),
 *       PHP_INI_BEGIN(); Zend/zend_ini.h STD_ZEND_INI_BOOLEAN */
static void oxphp_ini_drop_assert_callback(bool *bailed) {
    typedef struct {
        zval callback;
        char *cb;
        bool active;
    } assert_globals_head;

    zend_ini_entry *active = zend_hash_str_find_ptr(EG(ini_directives), ZEND_STRL("assert.active"));
    if (active == NULL || active->mh_arg2 == NULL
            || (size_t) active->mh_arg1 != offsetof(assert_globals_head, active)) {
        return;
    }
    zval *slot = &TSRMG_BULK(*(ts_rsrc_id *) active->mh_arg2, assert_globals_head *)->callback;
    if (Z_ISUNDEF_P(slot)) {
        return;
    }
    zval callback;
    ZVAL_COPY_VALUE(&callback, slot);
    ZVAL_UNDEF(slot);
    oxphp_ini_engine_state engine;
    oxphp_ini_engine_save(&engine);
    zend_try {
        zval_ptr_dtor(&callback);
    } zend_catch {
        oxphp_ini_engine_restore(&engine);
        *bailed = true;
    } zend_end_try();
}

/* The module SessionHandler's methods call, as the boot left it. */
static __thread const ps_module *oxphp_session_boot_default_mod = NULL;

void oxphp_session_own_default_mod(void) {
    oxphp_session_boot_default_mod = PS(default_mod);
}

/* The changes to a directive on this thread, those that put it back included: how
 * many, and the value the last of them leaves once its caller has finished.
 * Compared around a call of the handler, the number tells whether another change
 * was made while the handler was paused; the value tells that change's from one
 * the handler stored itself. Kept by directive rather than in the frame of the
 * paused call: the C stack of a Fiber freed after a fatal is unmapped without
 * being unwound (oxphp_release_waiting_fiber()). */
typedef struct {
    uint32_t count;
    zend_string *left;
} oxphp_ini_last_change;

static __thread HashTable *oxphp_ini_last_changes = NULL;

static void oxphp_ini_last_change_dtor(zval *last) {
    efree(Z_PTR_P(last));
}

static oxphp_ini_last_change *oxphp_ini_last_change_of(const zend_ini_entry *entry) {
    const zend_ulong key = (zend_ulong) (uintptr_t) entry;
    if (oxphp_ini_last_changes == NULL) {
        ALLOC_HASHTABLE(oxphp_ini_last_changes);
        zend_hash_init(oxphp_ini_last_changes, 8, NULL, oxphp_ini_last_change_dtor, 0);
    }
    oxphp_ini_last_change *last = zend_hash_index_find_ptr(oxphp_ini_last_changes, key);
    if (last == NULL) {
        last = ecalloc(1, sizeof(*last));
        zend_hash_index_add_new_ptr(oxphp_ini_last_changes, key, last);
    }
    return last;
}

/* Tell a change waiting in the entry's handler that the value it read there has
 * been released, and the entry given the one it has now. */
static void oxphp_ini_note_value(const zend_ini_entry *entry) {
    /* Without one, no change is paused: it is made before the handler is called. */
    oxphp_ini_last_change *last = oxphp_ini_last_changes == NULL ? NULL
        : zend_hash_index_find_ptr(oxphp_ini_last_changes, (zend_ulong) (uintptr_t) entry);
    if (last != NULL) {
        last->count++;
        last->left = entry->value;
    }
}

/* Put an entry back to the value it had before the request changed it, at the
 * stage the engine itself uses for that — the deactivate stage its request
 * shutdown restores every changed directive at. Handlers are written to accept a
 * restore there that they refuse from a script: open_basedir can only be
 * tightened at the runtime stage, and zlib.output_compression refuses once
 * headers are out, which by the end of a request they are. Asked at the runtime
 * stage instead, a request that tightened open_basedir would have tightened it
 * for every request after it.
 *
 * One difference from the engine: a handler that still refuses leaves the entry
 * as it is, in the set, holding the request's value. The engine overrides the
 * refusal at this stage, which is safe at the end of a request because the state
 * the handler was protecting ends with it. Here that state goes on — once
 * opcache.jit has been set to disable, for one, the JIT refuses every later
 * value — so overriding it would leave ini_get() naming one value while the
 * extension goes on using another. Unless `force`: with nothing in flight the
 * worker overrides it as the engine does, since otherwise every pass after
 * would try again, and say so, for the life of the worker.
 *
 * SYNC: php-src/Zend/zend_ini.c zend_restore_ini_entry_cb();
 *       php-src/main/fopen_wrappers.c OnUpdateBaseDir();
 *       php-src/ext/zlib/zlib.c OnUpdate_zlib_output_compression() */
static zend_result oxphp_ini_put_back(zend_ini_entry *entry, bool force, bool *bailed) {
    if (zend_string_equals_literal(entry->name, "assert.callback")) {
        oxphp_ini_drop_assert_callback(bailed);
    }
    if (entry->on_modify) {
        /* The baseline can be "user", which session_set_save_handler() in the
         * boot sets. The handler takes "user" from that function only, and
         * answers it from anywhere else with E_ERROR at every stage but
         * runtime: put back the way that function sets it.
         * SYNC: php-src/ext/session/session.c OnUpdateSaveHandler(),
         *       PHP_FUNCTION(session_set_save_handler) */
        bool save_handler = zend_string_equals_literal(entry->name, "session.save_handler");
        volatile zend_result result = FAILURE;
        oxphp_ini_engine_state engine;
        oxphp_ini_engine_save(&engine);
        zend_try {
            if (save_handler) {
                PS(set_handler) = 1;
            }
            result = entry->on_modify(entry, entry->orig_value, entry->mh_arg1,
                                      entry->mh_arg2, entry->mh_arg3,
                                      ZEND_INI_STAGE_DEACTIVATE);
        } zend_catch {
            oxphp_ini_engine_restore(&engine);
            *bailed = true;
        } zend_end_try();
        if (save_handler) {
            PS(set_handler) = 0;
            /* The handler makes the module it replaces the one SessionHandler's
             * methods call. That is "user" once a request has registered a
             * handler, and a handler that extends SessionHandler would then call
             * itself; or another store, where the request switched to one.
             * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/session/session.c
             *       OnUpdateSaveHandler(); ext/session/mod_user_class.c */
            if (result == SUCCESS) {
                PS(default_mod) = oxphp_session_boot_default_mod;
            }
        }
        if (oxphp_ini_is_open_basedir(entry)) {
            oxphp_open_basedir_put_back();
        }
        if (result == FAILURE && (!force || *bailed)) {
            return FAILURE;
        }
        /* The handler can run user code, and user code can ini_restore() this
         * very directive, which puts the entry back itself. Where the handler
         * then accepts, oxphp_ini_watched_handler() has made the entry what it
         * was before the call, and the lines below finish putting it back. A
         * refusal overridden by force it leaves as it is,
         * with what those lines would read cleared: going on would release the
         * baseline value and leave the entry with neither. */
        if (!entry->modified) {
            return SUCCESS;
        }
    }
    if (entry->value != entry->orig_value) {
        zend_string_release(entry->value);
    }
    entry->value = entry->orig_value;
    entry->modifiable = entry->orig_modifiable;
    entry->modified = 0;
    entry->orig_value = NULL;
    entry->orig_modifiable = 0;
    /* oxphp_ini_watched_handler() has noted this only where the handler accepted. */
    oxphp_ini_note_value(entry);
    return SUCCESS;
}

/* Which entries a pass over the modified set moves, and where the values go. */
typedef struct {
    /* Keep each value moved, for the request to take with it. */
    bool keeping;
    /* The request whose end this pass is, which also moves the directives that
     * do not travel (see oxphp_ini_goes_back_with()); NULL for any other pass,
     * which moves only those that do (oxphp_ini_travels()) unless `idle`. */
    const oxphp_request_fiber *ending;
    /* Nothing is in flight: move every directive, those that wait for it
     * included (oxphp_ini_waits_for_idle()), and over a refusal
     * (oxphp_ini_put_back()). */
    bool idle;
    /* From here on, what changes under the pass's zend_try and is read after its
     * catch, which is only defined for a volatile object. */
    HashTable *volatile kept;
    /* A handler bailed out: see oxphp_fiber_end_request_ini(). */
    volatile bool bailed;
} oxphp_ini_pass;

/* Directives that wait for the worker to have nothing in flight. opcache.enable:
 * see oxphp_ini_keep_opcache_disabled(). The save handler and serializer name
 * the handler oxphp_session_settle() hands from one request to the next, and a
 * request can install one over another's without changing either directive —
 * session_set_save_handler() leaves it alone while it already names "user" — so
 * putting one back as the other request ended would take the handler away from
 * the request using it; the save path is that handler's. The trans-sid tags for
 * url_rewriter.tags' reason, given at oxphp_ini_follows_its_request().
 *
 * SYNC: php-src/ext/session/session.c PHP_FUNCTION(session_set_save_handler) */
static bool oxphp_ini_waits_for_idle(const zend_ini_entry *entry) {
    return zend_string_equals_literal(entry->name, "opcache.enable")
        || zend_string_equals_literal(entry->name, "session.save_handler")
        || zend_string_equals_literal(entry->name, "session.save_path")
        || zend_string_equals_literal(entry->name, "session.serialize_handler")
        || zend_string_equals_literal(entry->name, "session.trans_sid_tags");
}

/* Directives that do not travel and go back as the request that changed them
 * ends, while others are still in flight: those whose handler acts on nothing a
 * request in flight can have set some other way. memory_limit's sets the heap's
 * ceiling, which nothing else sets, and max_execution_time's the timer, whose
 * deadline each request keeps apart from it (see oxphp_exec_timer_enter()); the
 * others only check and store.
 *
 * Any other handler waits for the last request in flight, as one that acts can
 * undo what a request still in flight did without the directive:
 * assert.callback drops the callback assert_options() set, and url_rewriter.tags
 * frees the tags a paused request's rewriter is part-way through.
 *
 * SYNC: php-src/main/main.c OnChangeMemoryLimit() / OnUpdateTimeout() /
 *       OnUpdateErrorLog(); php-src/ext/date/php_date.c OnUpdate_date_timezone();
 *       php-src/ext/session/session.c PHP_INI_BEGIN();
 *       php-src/ext/standard/assert.c PHP_FUNCTION(assert_options);
 *       php-src/ext/standard/url_scanner_ex.re php_ini_on_update_tags() /
 *       php_ini_on_update_hosts() */
static bool oxphp_ini_follows_its_request(const zend_ini_entry *entry) {
    if (zend_string_starts_with_literal(entry->name, "session.")) {
        return !oxphp_ini_waits_for_idle(entry);
    }
    return zend_string_equals_literal(entry->name, "memory_limit")
        || zend_string_equals_literal(entry->name, "max_execution_time")
        || zend_string_equals_literal(entry->name, "date.timezone")
        || zend_string_equals_literal(entry->name, "error_log");
}

/* Whether a directive that does not travel goes back as `ending` ends. One that
 * follows its request does unless another request still in flight has changed
 * it and not put it back, whose own end puts it back instead; any other only
 * once no other request is in flight. A fiber flagged completed is one whose
 * request is over and whose finalize has not run yet, so it is not in flight. */
static bool oxphp_ini_goes_back_with(const zend_ini_entry *entry,
                                     const oxphp_request_fiber *ending) {
    if (oxphp_ini_waits_for_idle(entry)) {
        return false;
    }
    const bool follows = oxphp_ini_follows_its_request(entry);
    const zend_ulong key = (zend_ulong) (uintptr_t) entry;
    for (const oxphp_request_fiber *fiber = ending->owner_sched->fibers_head; fiber;
         fiber = fiber->next) {
        if (fiber == ending || fiber->completed) {
            continue;
        }
        if (!follows || (fiber->php_state.ini_changed != NULL
                         && zend_hash_index_exists(fiber->php_state.ini_changed, key))) {
            return false;
        }
    }
    return true;
}

/* Put one entry of the modified set back and, for a pass that is keeping, keep
 * the value the request had given it. True when the entry is to leave the set.
 *
 * An entry whose live value is still the one it started with carries nothing
 * to keep. That is what `@` leaves — it marks the error_reporting entry modified
 * without giving it a new value, and lowers the level through the engine's own
 * per-fiber copy instead, which the switch carries by itself. */
static bool oxphp_ini_take_entry(zend_ini_entry *entry, oxphp_ini_pass *pass) {
    if (!pass->idle && !oxphp_ini_travels(entry)
        && (pass->ending == NULL || !oxphp_ini_goes_back_with(entry, pass->ending))) {
        return false;
    }

    /* Kept before the entry is put back, not after: putting it back releases
     * the request's value. */
    bool held = false;
    if (pass->keeping && entry->value != entry->orig_value) {
        if (pass->kept == NULL) {
            ALLOC_HASHTABLE(pass->kept);
            zend_hash_init(pass->kept, 8, NULL, ZVAL_PTR_DTOR, 0);
        }
        zval value;
        ZVAL_STR_COPY(&value, entry->value);
        zend_hash_update(pass->kept, entry->name, &value);
        held = true;
    }

    bool bailed = false;
    zend_result put_back = oxphp_ini_put_back(entry, pass->idle, &bailed);
    oxphp_ini_quiet_hold();
    if (bailed) {
        pass->bailed = true;
    }
    if (put_back == FAILURE) {
        if (!bailed) {
            oxphp_ini_log_refusal(entry->name,
                                  "refused to be put back; it keeps the value its request gave it");
        }
        if (held) {
            zend_hash_del(pass->kept, entry->name);
        }
        return false;
    }

    return true;
}

/* A pass over the ini that bailed out, for whatever reason, stopped part-way:
 * the directives on the thread are no longer any one request's, and where a
 * handler was what bailed out, its extension was left part-way through the
 * change. Nothing short of a fresh thread puts that right, so the worker
 * retires, as it does when a fatal interrupts the cycle collector: the loop ends
 * on its next turn, and the requests still in flight on the worker are ended as
 * on any other scheduled exit. */
static void oxphp_ini_retire_after_bailout(void) {
    oxphp_log_server("oxphp: a bailout interrupted moving a request's ini directives — "
                     "this worker is retiring and the pool will replace it");
    oxphp_bridge_schedule_exit();
}

/* One pass over the modified set.
 *
 * Through an iterator of the engine's, not a bucket held across the move:
 * putting an entry back runs its handler, a handler can run user code (a
 * destructor), and user code can call ini_set() — which adds to the set, and
 * can grow or compact it under a walk holding a bucket of it. The engine keeps
 * an iterator's position right through both, and an entry the user code added
 * is reached like any other; one it has put back in the meantime has left the
 * set, and the iterator steps over the hole.
 *
 * Under a guard of its own: a handler can run user code, and a bailout from
 * there past the end of the quiet window would leave the application's error
 * handler in this frame, the reporting level at zero and parking blocked on
 * this worker for good. Stops at the first bailout,
 * wherever it came from: user code that runs after one, before the request's
 * abandoned frames are given back, runs on top of them, and a second bailout
 * would take the place of the first as the frame the give-back starts from.
 *
 * SYNC: php-src/Zend/zend_ini.c zend_alter_ini_entry_ex();
 *       php-src/Zend/zend_hash.c zend_hash_iterator_add(), zend_hash_rehash() */
static void oxphp_ini_run_pass(oxphp_request_fiber *keep_for, const oxphp_request_fiber *ending,
                               bool idle, bool *bailed) {
    oxphp_ini_pass pass = { keep_for != NULL, ending, idle, NULL, false };
    /* Whatever the set holds: ini_restore(), or the value set to the text it had, resolves
     * the path anew and leaves the entry as one that was not changed. */
    if (PG(open_basedir_modified)) {
        if (keep_for != NULL) {
            keep_for->php_state.open_basedir = PG(open_basedir);
        } else {
            efree(PG(open_basedir));
        }
        PG(open_basedir_modified) = false;
        oxphp_open_basedir_put_back();
    }
    HashTable *set = EG(modified_ini_directives);
    if (!set || zend_hash_num_elements(set) == 0) {
        return;
    }

    oxphp_ini_quiet q;
    oxphp_ini_engine_state engine;
    volatile uint32_t iter = (uint32_t) -1;
    oxphp_ini_quiet_begin(&q);
    oxphp_ini_engine_save(&engine);
    zend_try {
        iter = zend_hash_iterator_add(set, 0);
        while (!pass.bailed) {
            HashPosition pos = zend_hash_iterator_pos(iter, set);
            zend_ini_entry *entry = zend_hash_get_current_data_ptr_ex(set, &pos);
            if (entry == NULL) {
                break;
            }
            zend_hash_move_forward_ex(set, &pos);
            EG(ht_iterators)[iter].pos = pos;
            /* The set owns neither its keys nor its values and has no
             * destructor, so deleting drops the bucket and nothing else. */
            if (entry->modified && oxphp_ini_take_entry(entry, &pass)) {
                zend_hash_del(set, entry->name);
            }
        }
    } zend_catch {
        oxphp_ini_engine_restore(&engine);
        pass.bailed = true;
    } zend_end_try();
    if (iter != (uint32_t) -1) {
        zend_hash_iterator_del(iter);
    }
    if (oxphp_ini_quiet_end(&q)) {
        pass.bailed = true;
    }

    if (pass.bailed) {
        oxphp_ini_retire_after_bailout();
    }
    if (bailed) {
        *bailed = pass.bailed;
    }
    if (keep_for != NULL) {
        keep_for->php_state.ini_parked = pass.kept;
    }
}

/* Take the ini directives that travel off the thread while their request is
 * parked.
 *
 * The engine keeps every directive's live value on the thread and one set of
 * what has been changed since startup, and a worker runs every request it
 * multiplexes on that one thread. Left standing, a parked request's changes are
 * the settings of whatever the worker runs in the window — its
 * ignore_user_abort decides whether that request is ended when its own client
 * leaves — and whatever that request changes is waiting for this one when it
 * resumes. So the changes travel with the request, the way its output buffers
 * and shutdown functions do: each value is kept here, each entry is put back to
 * what it was before, and oxphp_fiber_unpark_ini() applies them again on resume.
 *
 * Only the directives oxphp_ini_travels() names move; the rest stay on the
 * thread, and so does the worker-scoped set.
 *
 * Runs on the scheduler's side of the switch. The error_reporting entry's
 * handler writes EG(error_reporting), but the level a suspended request runs at
 * is carried by the engine across the switch, not read back from here — which
 * is why a request parked inside `@` resumes still silenced. */
static void oxphp_fiber_park_ini(oxphp_request_fiber *fiber) {
    ZEND_ASSERT(fiber->php_state.ini_parked == NULL);
    oxphp_ini_run_pass(fiber, NULL, false, NULL);
}

/* Put back whatever travelling directive is standing on the thread as a request
 * is entered — a request, not an oxphp_async() task, whose scheduler parks no
 * ini. None of them is that request's: its own are in its parked table,
 * and every other request's are in theirs or were put back when it ended. What
 * is left was set outside any request — by a save handler the scheduler closed
 * a session through, or a destructor it ran — and would otherwise be taken for
 * the next request that parks, and carried by it from then on. */
static void oxphp_ini_sweep(void) {
    oxphp_ini_run_pass(NULL, NULL, false, NULL);
}

/* True when the handler bailed out. */
static bool oxphp_ini_apply_parked(zend_string *name, zval *value) {
    const int stage = zend_string_equals_literal(name, "open_basedir")
        ? ZEND_INI_STAGE_ACTIVATE : ZEND_INI_STAGE_RUNTIME;
    volatile zend_result result = FAILURE;
    volatile bool bailed = false;
    oxphp_ini_engine_state engine;
    oxphp_ini_engine_save(&engine);
    zend_try {
        result = zend_alter_ini_entry_ex(name, Z_STR_P(value), ZEND_INI_USER, stage, 1);
    } zend_catch {
        oxphp_ini_engine_restore(&engine);
        bailed = true;
    } zend_end_try();
    oxphp_ini_quiet_hold();
    if (result == FAILURE && !bailed) {
        oxphp_ini_log_refusal(name,
                              "refused its request's value on resume; the request continues without it");
    }
    return bailed;
}

static void oxphp_fiber_unpark_open_basedir(oxphp_request_fiber *fiber) {
    if (fiber->php_state.open_basedir != NULL) {
        PG(open_basedir) = fiber->php_state.open_basedir;
        PG(open_basedir_modified) = true;
        fiber->php_state.open_basedir = NULL;
    }
}

/* Apply again what oxphp_fiber_park_ini() took off the thread, as ini_set()
 * would: the entry joins the modified set with the value it was put back to as
 * the one to restore, which is the baseline. After a sweep, so the thread holds
 * nothing of anyone else's before this request's values go back on. */
static void oxphp_fiber_unpark_ini(oxphp_request_fiber *fiber) {
    oxphp_ini_sweep();

    HashTable *parked = fiber->php_state.ini_parked;
    if (parked == NULL) {
        oxphp_fiber_unpark_open_basedir(fiber);
        return;
    }
    fiber->php_state.ini_parked = NULL;

    /* Guarded, stopped and retired from as a pass is, for the same reason: a
     * handler can bail out (see oxphp_ini_run_pass()). */
    oxphp_ini_quiet q;
    oxphp_ini_engine_state engine;
    volatile bool bailed = false;
    oxphp_ini_quiet_begin(&q);
    oxphp_ini_engine_save(&engine);
    zend_try {
        zend_string *name;
        zval *value;
        ZEND_HASH_MAP_FOREACH_STR_KEY_VAL(parked, name, value) {
            if (oxphp_ini_apply_parked(name, value)) {
                bailed = true;
                break;
            }
        } ZEND_HASH_FOREACH_END();
    } zend_catch {
        oxphp_ini_engine_restore(&engine);
        bailed = true;
    } zend_end_try();
    /* After the values, whose own leaves the path unresolved, and after a bailout
     * that kept them from going back too: the request stays restricted. */
    oxphp_fiber_unpark_open_basedir(fiber);
    if (oxphp_ini_quiet_end(&q)) {
        bailed = true;
    }
    if (bailed) {
        oxphp_ini_retire_after_bailout();
    }

    zend_hash_destroy(parked);
    FREE_HASHTABLE(parked);
}

/* End the ini changes of a request that has finished, as the engine does at
 * request shutdown, which a worker does not run per request. Without it the
 * next request on this worker would start with them — on the event loop there
 * is nothing else between two requests that would roll them back.
 *
 * The travelling directives are this request's alone and are always put back.
 * The others stay on the thread while their request is parked, shared by every
 * request in flight, and oxphp_ini_goes_back_with() decides which go back now.
 * Under steady load a worker always has one in flight, so a change put back
 * only once none is would be the setting of every request the worker takes from
 * then on. An entry whose handler refuses stays.
 *
 * memory_limit goes back as a value even where the allocator's ceiling cannot
 * be lowered to it, while more than that is mapped: its handler ignores that
 * refusal at this stage. So the ceiling is set again at the end of every
 * request, which finishes the job once what the worker holds leaves room.
 *
 * True when the pass bailed out on the way: the engine state is put back and
 * the worker is retiring (see oxphp_ini_retire_after_bailout()), but the frames
 * user code had on the VM stack are the caller's to give back.
 *
 * SYNC: php-src/Zend/zend_ini.c zend_ini_deactivate();
 *       php-src/main/main.c OnChangeMemoryLimit() */
static bool oxphp_fiber_end_request_ini(oxphp_request_fiber *fiber) {
    bool bailed = false;
    oxphp_ini_run_pass(NULL, fiber, false, &bailed);
    oxphp_ini_changes_forget(fiber);
    zend_set_memory_limit((size_t) PG(memory_limit));
    return bailed;
}

/* Whether a change the handler has just accepted leaves the directive at the
 * value it had before any request changed it. By content, not by address: a
 * request sets a value back as often by setting it again — session_name($old),
 * set_time_limit(), ini_set() with what ini_get() returned — as with
 * ini_restore(). The value compared is the one the engine stores next, which
 * from 8.5 is the handler's own when it has put one in place: memory_limit
 * clamped to max_memory_limit. A baseline can be no value at all — error_log
 * unset — which only putting it back leaves.
 *
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_ini.c zend_alter_ini_entry_ex(),
 *       zend_restore_ini_entry_cb() */
static bool oxphp_ini_left_at_baseline(const zend_ini_entry *entry, zend_string *new_value,
                                       const zend_string *before) {
#if PHP_VERSION_ID >= 80500
    zend_string *left = entry->value == before ? new_value : entry->value;
#else
    (void) before;
    zend_string *left = new_value;
#endif
    return left == entry->orig_value
        || (left != NULL && entry->orig_value != NULL && zend_string_equals(left, entry->orig_value));
}

void oxphp_ini_unwatch_changes(void) {
    if (oxphp_ini_last_changes != NULL) {
        zend_hash_destroy(oxphp_ini_last_changes);
        FREE_HASHTABLE(oxphp_ini_last_changes);
        oxphp_ini_last_changes = NULL;
    }
}

/* Make an entry that was changed or put back while a handler was paused on it
 * what the caller of that handler took it for: changed, to `before`, from
 * `restore_to`. The engine finishes a change by what it read before the call.
 * From 8.5 it releases `before`, which the other change has released already —
 * so the caller of this holds a reference to it for the engine to release — and
 * takes any other value in the entry for one the handler stored itself, dropping
 * the change. On 8.4 it leaves the other change's value allocated where this one
 * is the first of its request. And whether the entry is still in the set of
 * changed directives it never asks: put back meanwhile, it would be completed in
 * no set, where nothing puts it back.
 *
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_ini.c zend_alter_ini_entry_ex(),
 *       zend_restore_ini_entry_cb() */
static void oxphp_ini_resume_change(zend_ini_entry *entry, zend_string *before,
                                    zend_string *restore_to, zend_string *left) {
    if (!entry->modified) {
        entry->orig_value = restore_to;
        entry->orig_modifiable = entry->modifiable;
        entry->modified = 1;
        if (!EG(modified_ini_directives)) {
            ALLOC_HASHTABLE(EG(modified_ini_directives));
            zend_hash_init(EG(modified_ini_directives), 8, NULL, NULL, 0);
        }
        zend_hash_add_ptr(EG(modified_ini_directives), entry->name, entry);
    }
    /* Any other value is the handler's own, clamped to max_memory_limit: it stays. */
    if (entry->value == left) {
        entry->value = before;
    }
    if (left != NULL && left != restore_to) {
        zend_string_release(left);
    }
}

/* Stands in for the handler of every directive that has one. Changes reach it
 * whichever function makes them — ini_set(), ini_restore(), set_time_limit(),
 * session_name(); all but error_reporting(), which writes its entry itself — and
 * a handler can raise an error, where the application's error handler can park
 * the request. Until the handler returns, the entry is modified and in the set
 * of changed directives but still holds the value it had, so whatever puts
 * entries back can put it back under the change:
 * the request's own park for a directive that travels, another request's
 * ini_restore(), the end of another request.
 *
 * An entry changed or put back while the handler ran is made again what it was
 * before the call, for the caller to finish on: see oxphp_ini_resume_change().
 *
 * A change to a directive that follows its request is noted for the request
 * making it, before the handler runs, so that another request's end leaves the
 * entry alone while the change is paused there. A change the handler accepts
 * that leaves the directive at its baseline value is no request's: it takes the
 * note off every request of the scheduler, since whatever any of them set is
 * gone — as when ini_restore() in one puts back what a request still in flight
 * set, after which the engine never calls the handler for that request's own
 * ini_restore(). One that leaves any other value is the request's, even where
 * another request took the note off while it was paused. A refused change takes
 * the note it added off again unless the handler accepted a change of the
 * request's while it ran, which the request's own error handler can make from
 * inside it: a value another request set meanwhile does not keep this request
 * counted. Hence the note's value: null until a change of the request's is
 * accepted, true from then on. Watched here and not read from the value a
 * change leaves, which can be the very string another request set: a literal
 * both share. A change made with no request current, by code the scheduler runs
 * between requests, is nobody's.
 *
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_ini.c zend_alter_ini_entry_ex(),
 *       zend_restore_ini_entry_cb(); 8.5.14 / 8.6.1 main/main.c OnChangeMemoryLimit() */
static ZEND_INI_MH(oxphp_ini_watched_handler) {
    ZEND_INI_MH((*handler)) = (ZEND_INI_MH((*))) zend_hash_find_ptr(&oxphp_ini_watched, entry->name);
    oxphp_request_fiber *fiber = oxphp_ini_follows_its_request(entry) ? oxphp_current_fiber : NULL;
    const zend_ulong key = (zend_ulong) (uintptr_t) entry;
    bool noted = false;
    if (fiber != NULL) {
        if (fiber->php_state.ini_changed == NULL) {
            ALLOC_HASHTABLE(fiber->php_state.ini_changed);
            zend_hash_init(fiber->php_state.ini_changed, 8, NULL, NULL, 0);
        }
        noted = zend_hash_index_add_empty_element(fiber->php_state.ini_changed, key) != NULL;
    }
    oxphp_ini_last_change *const last = oxphp_ini_last_change_of(entry);
    const uint32_t changes = last->count;
    zend_string *const before = entry->value;
    const bool was_modified = entry->modified;
    zend_string *const restore_to = entry->orig_value;
    zend_string *const held = was_modified && before != restore_to ? before : NULL;
    int result;
    if (held != NULL) {
        zend_string_addref(held);
    }
    zend_try {
        result = handler(entry, new_value, mh_arg1, mh_arg2, mh_arg3, stage);
    } zend_catch {
        if (held != NULL) {
            zend_string_release(held);
        }
        zend_bailout();
    } zend_end_try();
    if (result == SUCCESS && was_modified && last->count != changes) {
        oxphp_ini_resume_change(entry, before, restore_to, last->left);
    } else if (held != NULL) {
        zend_string_release(held);
    }
    if (result == SUCCESS) {
        last->count++;
        last->left = entry->value == before ? new_value : entry->value;
    }
    if (fiber == NULL) {
        return result;
    }
    /* Read again: the request can have been torn down while the handler ran. */
    HashTable *changed = fiber->php_state.ini_changed;
    if (changed == NULL) {
        return result;
    }
    if (result != SUCCESS) {
        const zval *note = zend_hash_index_find(changed, key);
        if (noted && note != NULL && Z_TYPE_P(note) == IS_NULL) {
            zend_hash_index_del(changed, key);
        }
    } else if (oxphp_ini_left_at_baseline(entry, new_value, before)) {
        for (oxphp_request_fiber *f = fiber->owner_sched->fibers_head; f; f = f->next) {
            if (f->php_state.ini_changed != NULL) {
                zend_hash_index_del(f->php_state.ini_changed, key);
            }
        }
    } else {
        zval took;
        ZVAL_TRUE(&took);
        zend_hash_index_update(changed, key, &took);
    }
    return result;
}

static void oxphp_ini_watched_record(void) {
    zend_hash_init(&oxphp_ini_watched, 64, NULL, NULL, 1);
    zend_ini_entry *entry;
    ZEND_HASH_MAP_FOREACH_PTR(EG(ini_directives), entry) {
        if (entry->on_modify != NULL) {
            zend_hash_str_add_ptr(&oxphp_ini_watched, ZSTR_VAL(entry->name),
                                  ZSTR_LEN(entry->name), (void *) entry->on_modify);
        }
    } ZEND_HASH_FOREACH_END();
}

void oxphp_ini_watch_changes(void) {
    pthread_once(&oxphp_ini_watched_once, oxphp_ini_watched_record);
    zend_ini_entry *entry;
    ZEND_HASH_MAP_FOREACH_PTR(EG(ini_directives), entry) {
        /* Only where the handler is the one recorded, which is what the
         * stand-in calls; a thread that serves a second time has its own in
         * place already. */
        void *recorded = zend_hash_find_ptr(&oxphp_ini_watched, entry->name);
        if (recorded != NULL && recorded == (void *) entry->on_modify) {
            entry->on_modify = oxphp_ini_watched_handler;
        }
    } ZEND_HASH_FOREACH_END();
}

/* Put back every directive still changed, the worker-scoped ones included, as
 * the engine's request shutdown does — by the pass above, in its quiet window,
 * rather than by zend_ini_deactivate(). Putting a directive back can raise a
 * diagnostic: session.sid_length and session.sid_bits_per_character deprecate
 * every value but their default, and a quantity directive warns on a malformed
 * one. The engine's walk would hand it to the application's error handler,
 * outside every request, and holds a bucket of the set across the handler: a
 * handler that silences an error of its own with `@` adds error_reporting to the
 * set, past where the walk ends, and the set is freed with the entry still
 * marked changed — so no later change to it is put back.
 *
 * SYNC: php-src/Zend/zend_ini.c zend_ini_deactivate();
 *       php-src/Zend/zend_vm_def.h ZEND_BEGIN_SILENCE;
 *       php-src/ext/session/session.c OnUpdateSidLength() / OnUpdateSidBits() */
bool oxphp_fiber_put_back_ini_when_idle(void) {
    oxphp_vm_stack_mark mark;
    oxphp_window_mark(&mark);
    /* By name: EG(error_reporting_ini_entry) is filled in only by the first
     * error_reporting() or `@`. */
    zend_ini_entry *level = zend_hash_find_ptr(EG(ini_directives),
                                               ZSTR_KNOWN(ZEND_STR_ERROR_REPORTING));
    bool level_changed = level != NULL && level->modified;
    bool bailed = false;
    oxphp_ini_run_pass(NULL, NULL, true, &bailed);
    /* No request's end recovers from this one. The worker retires, but runs PHP
     * as it stops: the destructors of what the boot made, which the fatal marked
     * as run, and calls that would start from a stack top left on a page that is
     * not current. The pass lowered the flag the recovery goes by. */
    if (bailed) {
        CG(unclean_shutdown) = 1;
        oxphp_recover_from_bailout(&mark);
    }
    /* The quiet window hands back the level it found, which is the one PHP run
     * between requests set if it changed error_reporting. Put back, the
     * directive sets the level from its own value again; its handler runs no
     * PHP. SYNC: php-src/Zend/zend.c OnUpdateErrorReporting() */
    if (level_changed && !level->modified) {
        level->on_modify(level, level->value, level->mh_arg1, level->mh_arg2,
                         level->mh_arg3, ZEND_INI_STAGE_DEACTIVATE);
    }
    return bailed;
}

void oxphp_ini_take_set_quietly(void (*take)(zend_ini_entry *entry)) {
    HashTable *set = EG(modified_ini_directives);
    if (!set) {
        return;
    }
    EG(modified_ini_directives) = NULL;

    oxphp_ini_quiet q;
    oxphp_ini_quiet_begin(&q);
    zend_ini_entry *entry;
    ZEND_HASH_MAP_FOREACH_PTR(set, entry) {
        if (entry->modified) {
            take(entry);
            oxphp_ini_quiet_hold();
        }
    } ZEND_HASH_FOREACH_END();
    oxphp_ini_quiet_end(&q);

    /* The set owns neither its keys nor its values. */
    zend_hash_destroy(set);
    FREE_HASHTABLE(set);
}

/* ─── putenv() per request ─────────────────────────────── */

#ifdef HAVE_PUTENV
/* The scheduler whose requests or tasks putenv() is tracked for, from
 * oxphp_scheduler_own_putenv() to its release: a worker's serve loop, or the
 * task scheduler of an async thread; NULL elsewhere. What the putenv() hook
 * asks rather than the calling fiber's owner_sched, because a bailout out of
 * the loop leaves that scheduler on a stack frame that is gone, and the worker
 * script's shutdown runs user code after it. The end of a request compares its
 * own scheduler against it before touching anything. */
static __thread oxphp_fiber_scheduler *oxphp_putenv_sched = NULL;

/* putenv() writes the process environment and keeps an entry per name in
 * BG(putenv_ht), whose destructor ends that setting (oxphp_putenv_entry_dtor());
 * the engine destroys the table at request shutdown, which a worker reaches once
 * in its life. So the table is split here: what the boot left in it moves out
 * for as long as the scheduler serves, as what every request's putenv() is put
 * back to, and each name a request puts in from then on is recorded against that
 * request and destroyed as it ends.
 *
 * Moved rather than copied, because its entries hold the strings environ points
 * at; and out of the table rather than left in it, because putenv() starts by
 * deleting the entry standing for the name it sets — and with the boot's entry
 * gone, the end of a request that overwrote a name the boot set could not put
 * the boot's value back.
 *
 * SYNC: php-src/ext/standard/basic_functions.c PHP_RINIT_FUNCTION(basic) */
void oxphp_scheduler_own_putenv(oxphp_fiber_scheduler *sched) {
    sched->putenv_boot = BG(putenv_ht);
    zend_hash_init(&BG(putenv_ht), 1, NULL, sched->putenv_boot.pDestructor, 0);
    zend_hash_init(&sched->putenv_owner, 8, NULL, NULL, 0);
    oxphp_putenv_sched = sched;
}

/* What requests or tasks still have in the table ends here, and the boot's
 * entries go back into it: the engine's request shutdown destroys this table
 * only, and is to end them as it would have without the split.
 *
 * SYNC: php-src/ext/standard/basic_functions.c PHP_RSHUTDOWN_FUNCTION(basic) */
void oxphp_scheduler_release_putenv(oxphp_fiber_scheduler *sched) {
    oxphp_putenv_sched = NULL;
    tsrm_env_lock();
    zend_hash_destroy(&BG(putenv_ht));
    tsrm_env_unlock();
    zend_hash_destroy(&sched->putenv_owner);
    BG(putenv_ht) = sched->putenv_boot;
}

void oxphp_fiber_note_putenv(const char *setting, size_t setting_len, bool set) {
    oxphp_fiber_scheduler *sched = oxphp_putenv_sched;
    if (sched == NULL) {
        return;
    }
    /* The name as putenv() keys its entry: up to the first '=', or all of it
     * for the form that unsets. */
    const char *eq = strchr(setting, '=');
    size_t name_len = eq ? (size_t)(eq - setting) : setting_len;

    /* A name set outside every request — by a destructor or a callback the
     * scheduler runs between them — has no owner, and neither has one whose
     * putenv() failed, which deleted its entry before it failed. */
    if (!set || oxphp_current_fiber == NULL) {
        zend_hash_str_del(&sched->putenv_owner, setting, name_len);
        return;
    }
    zval owner;
    ZVAL_LONG(&owner, (zend_long)oxphp_current_fiber->fiber_id);
    zend_hash_str_update(&sched->putenv_owner, setting, name_len, &owner);
}

/* Is the request fiber `fiber_id` names still in flight on this scheduler? */
static bool oxphp_fiber_id_in_flight(const oxphp_fiber_scheduler *sched, zend_long fiber_id) {
    for (const oxphp_request_fiber *fiber = sched->fibers_head; fiber; fiber = fiber->next) {
        if ((zend_long)fiber->fiber_id == fiber_id) {
            return !fiber->completed;
        }
    }
    return false;
}

/* End the environment variables a request or task set with putenv(), as the
 * engine's request shutdown ends them, which a worker or an async thread does
 * not run per request or task: its entries are destroyed, and the destructor
 * ends each setting (oxphp_putenv_entry_dtor()).
 *
 * The one entry kept is another request's or task's, while it is still in
 * flight on this scheduler — parked, its variables still its own. An entry with
 * no owner goes too, set outside every request, and so does one whose owner
 * finished without getting here: nothing else would ever put either back.
 *
 * Nothing here runs user code: the destructor calls putenv() or unsetenv(),
 * tzset() for TZ, and frees what the entry held. */
static void oxphp_fiber_end_request_putenv(const oxphp_request_fiber *fiber) {
    oxphp_fiber_scheduler *sched = fiber->owner_sched;
    if (sched != oxphp_putenv_sched || zend_hash_num_elements(&BG(putenv_ht)) == 0) {
        return;
    }
    tsrm_env_lock();
    Bucket *bucket;
    ZEND_HASH_MAP_FOREACH_BUCKET(&BG(putenv_ht), bucket) {
        zval *owner = zend_hash_find(&sched->putenv_owner, bucket->key);
        if (owner != NULL) {
            if (Z_LVAL_P(owner) != (zend_long)fiber->fiber_id
                    && oxphp_fiber_id_in_flight(sched, Z_LVAL_P(owner))) {
                continue;
            }
            zend_hash_del(&sched->putenv_owner, bucket->key);
        }
        zend_hash_del_bucket(&BG(putenv_ht), bucket);
    } ZEND_HASH_FOREACH_END();
    tsrm_env_unlock();
}
#else
void oxphp_scheduler_own_putenv(oxphp_fiber_scheduler *sched) { (void)sched; }
void oxphp_scheduler_release_putenv(oxphp_fiber_scheduler *sched) { (void)sched; }
static inline void oxphp_fiber_end_request_putenv(const oxphp_request_fiber *fiber) { (void)fiber; }
#endif /* HAVE_PUTENV */

/* ─── Working directory per request ───────────────────── */

/* The directory each request or task on this thread starts in, from
 * oxphp_cwd_own() to oxphp_cwd_release(); NULL on a thread that runs one
 * request at a time, whose shutdown puts the directory back, and the chdir()
 * hook then records nothing. */
static __thread char *oxphp_cwd_base = NULL;

/* Whether the thread is owed a move back to the base: set by the chdir() hook
 * when a move leaves it anywhere else, cleared by the move back — see
 * oxphp_cwd_to_base(). A request that never calls chdir() costs one test of it
 * at each start, park and resume. */
static __thread bool oxphp_cwd_away = false;

void oxphp_cwd_own(void) {
    char cwd[MAXPATHLEN];
    ZEND_ASSERT(oxphp_cwd_base == NULL);
    if (VCWD_GETCWD(cwd, sizeof(cwd)) != NULL) {
        oxphp_cwd_base = pestrdup(cwd, 1);
    }
    oxphp_cwd_away = false;
}

void oxphp_cwd_release(void) {
    if (oxphp_cwd_base != NULL) {
        pefree(oxphp_cwd_base, 1);
        oxphp_cwd_base = NULL;
    }
    oxphp_cwd_away = false;
}

void oxphp_fiber_note_chdir(void) {
    if (oxphp_cwd_base == NULL) {
        return;
    }
    char cwd[MAXPATHLEN];
    oxphp_cwd_away = VCWD_GETCWD(cwd, sizeof(cwd)) == NULL || strcmp(cwd, oxphp_cwd_base) != 0;
}

typedef enum {
    OXPHP_CWD_MOVED,
    OXPHP_CWD_REFUSED,
    OXPHP_CWD_BAILED,
} oxphp_cwd_outcome;

/* Move the thread to `dir` through chdir()'s handler, the one a script's call
 * reaches: OPcache's wrapper keeps the copy of the directory relative includes
 * are resolved and cached under, and the builtin drops the relative entries of
 * the stat cache. Moved any other way, include would go on finding the files
 * of the directory the thread has left.
 *
 * On a frame of its own, as the VM calls an internal function, and not through
 * zend_call_function(), which past the call acts on an interrupt pending for a
 * request — its deadline, a cancellation — that would land here, outside it;
 * reports a delayed out-of-memory error into whatever runs; and shows
 * observers a call no script made (8.4.28, 8.5.13, 8.6.0; the delayed
 * out-of-memory report is not in their release candidates). In the quiet
 * window the ini moves use: a warning reaches no request's error handler,
 * nothing parks, the last error stays the request's. open_basedir is lifted,
 * since `dir` is one the thread has stood in already. A bailout from inside
 * retires the worker, as one out of an ini move does, and takes what it left
 * on the VM stack above the frame down with the frame.
 *
 * SYNC: php-src/ext/opcache/ZendAccelerator.c accel_chdir();
 *       php-src/ext/standard/dir.c PHP_FUNCTION(chdir);
 *       php-src/Zend/zend_vm_def.h ZEND_DO_ICALL;
 *       php-src/Zend/zend_execute_API.c zend_call_function() */
static oxphp_cwd_outcome oxphp_cwd_call_chdir(const char *dir) {
    zend_function *fn = zend_hash_str_find_ptr(CG(function_table), "chdir", sizeof("chdir") - 1);
    if (fn == NULL || fn->type != ZEND_INTERNAL_FUNCTION) {
        return OXPHP_CWD_REFUSED;
    }

    zval ret;
    ZVAL_NULL(&ret);
    oxphp_vm_stack_mark mark;
    oxphp_vm_stack_save(&mark);
    zend_execute_data *call = zend_vm_stack_push_call_frame(ZEND_CALL_TOP_FUNCTION, fn, 1, NULL);
    ZVAL_STRING(ZEND_CALL_ARG(call, 1), dir);
    call->prev_execute_data = EG(current_execute_data);

    char *open_basedir = PG(open_basedir);
    PG(open_basedir) = NULL;

    oxphp_ini_quiet q;
    oxphp_ini_engine_state engine;
    volatile bool bailed = false;
    oxphp_ini_quiet_begin(&q);
    oxphp_ini_engine_save(&engine);
    zend_try {
        EG(current_execute_data) = call;
        fn->internal_function.handler(call, &ret);
        EG(current_execute_data) = call->prev_execute_data;
    } zend_catch {
        oxphp_ini_engine_restore(&engine);
        bailed = true;
    } zend_end_try();
    if (oxphp_ini_quiet_end(&q)) {
        bailed = true;
    }
    PG(open_basedir) = open_basedir;
    bool moved = Z_TYPE(ret) == IS_TRUE;
    zval_ptr_dtor(&ret);
    zend_vm_stack_free_args(call);

    if (bailed) {
        /* Not zend_vm_stack_free_call_frame(): it puts the top back on the page
         * current now, which need not be the frame's. */
        oxphp_vm_stack_rewind(&mark);
        oxphp_log_server("oxphp: a bailout interrupted moving a request's working directory — "
                         "this worker is retiring and the pool will replace it");
        oxphp_bridge_schedule_exit();
        return OXPHP_CWD_BAILED;
    }
    zend_vm_stack_free_call_frame(call);
    return moved ? OXPHP_CWD_MOVED : OXPHP_CWD_REFUSED;
}

/* Put the thread in `dir`; where that is gone, in the directory the process
 * started in, which is where a thread stands that has never moved. Never left
 * where it was, which is some other request's. */
static void oxphp_cwd_set(const char *dir) {
    oxphp_cwd_outcome outcome = oxphp_cwd_call_chdir(dir);
    if (outcome == OXPHP_CWD_MOVED) {
        return;
    }
    virtual_cwd_deactivate();
    virtual_cwd_activate();
    /* And through chdir() once more, for OPcache's copy and the stat cache —
     * not after a bailout, which retires the worker. */
    if (outcome == OXPHP_CWD_REFUSED) {
        oxphp_cwd_call_chdir(".");
    }
}

/* Where the base is gone, oxphp_cwd_set() leaves the thread where the process
 * started, and that stands for the base until a request moves again: retried at
 * every start, park and resume, the move would fail at each of them for as long
 * as the worker lives. */
static void oxphp_cwd_to_base(void) {
    oxphp_cwd_set(oxphp_cwd_base);
    oxphp_cwd_away = false;
}

/* A request or task starts at the base, wherever what ran before it left the
 * thread. */
static void oxphp_cwd_enter_new(void) {
    if (oxphp_cwd_away) {
        oxphp_cwd_to_base();
    }
}

void oxphp_cwd_leave(void) {
    oxphp_cwd_enter_new();
    oxphp_cwd_release();
}

/* Take the directory a parking request or task stands in with it and put the
 * thread back at the base, for what the worker runs in the window. */
static void oxphp_fiber_park_cwd(oxphp_request_fiber *fiber) {
    ZEND_ASSERT(fiber->php_state.cwd_parked == NULL);
    if (!oxphp_cwd_away) {
        return;
    }
    char cwd[MAXPATHLEN];
    if (VCWD_GETCWD(cwd, sizeof(cwd)) != NULL) {
        fiber->php_state.cwd_parked = estrdup(cwd);
    }
    oxphp_cwd_to_base();
}

/* And give it back on resume: its own directory, or the base where it parked
 * there. */
static void oxphp_fiber_unpark_cwd(oxphp_request_fiber *fiber) {
    char *dir = fiber->php_state.cwd_parked;
    if (dir == NULL) {
        oxphp_cwd_enter_new();
        return;
    }
    fiber->php_state.cwd_parked = NULL;
    oxphp_cwd_set(dir);
    efree(dir);
}

/* ─── umask() per request ─────────────────────────────── */

/* The file mode mask is one per process, and PHP's umask() sets it as it is.
 * Request shutdown puts back the mask the thread's first umask() call found,
 * read or set, kept in BG(umask), which nothing resets: in a worker, which shuts
 * its request down once in its life, one request's umask(0) would stay every
 * thread's for good, and a traditional thread whose first call came while
 * another thread's request held 0 would put 0 back after each of its requests.
 *
 * So umask() is replaced and PHP's never runs: BG(umask) stays unset and
 * shutdown puts nothing back. A mask a request or task sets is held on its
 * thread and gives way to the server's at its end and its park; one PHP sets
 * outside every request or task, before the thread waits. A read answers
 * the calling request's mask, not the process's, which a request on another
 * thread may have changed.
 *
 * BG(umask) is not ours to write: it sits after a field php_basic_globals has
 * only under _REENTRANT, which the engine is built with and phpize does not
 * pass (8.4.28, 8.5.13, 8.6.0), so this file's BG(umask) is another field of
 * the engine's. */

/* Taken at startup, before any worker thread runs, and replaced by a mask a
 * worker's boot set; atomic because every thread reads it. */
static int oxphp_umask_server = 022;

/* The mask set on this thread by what runs there now; -1 for none. */
static __thread int oxphp_umask_cell = -1;

static inline int oxphp_umask_server_get(void) {
    return __atomic_load_n(&oxphp_umask_server, __ATOMIC_RELAXED);
}

void oxphp_umask_minit(void) {
    mode_t mask = umask(0);
    umask(mask);
    __atomic_store_n(&oxphp_umask_server, (int)mask, __ATOMIC_RELAXED);
}

void oxphp_umask_end(void) {
    if (oxphp_umask_cell != -1) {
        umask((mode_t)oxphp_umask_server_get());
        oxphp_umask_cell = -1;
    }
}

void oxphp_umask_own(void) {
    /* The mask the boot set is the server's from now on. */
    if (oxphp_umask_cell != -1) {
        __atomic_store_n(&oxphp_umask_server, oxphp_umask_cell, __ATOMIC_RELAXED);
        umask((mode_t)oxphp_umask_cell);
        oxphp_umask_cell = -1;
    }
}

/* SYNC: php-src/ext/standard/file.c PHP_FUNCTION(umask) — the same parameters,
 * without the umask(077) the read goes through, which would hand every other
 * thread that mask for the length of the call. */
ZEND_NAMED_FUNCTION(oxphp_umask_replacement)
{
    zend_long mask = 0;
    bool mask_is_null = 1;

    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG_OR_NULL(mask, mask_is_null)
    ZEND_PARSE_PARAMETERS_END();

    int before = oxphp_umask_cell != -1 ? oxphp_umask_cell : oxphp_umask_server_get();
    if (!mask_is_null) {
        umask((mode_t)mask);
        oxphp_umask_cell = (int)((mode_t)mask & 0777);
    }
    RETURN_LONG(before);
}

/* A request or task starts with the server's mask, whatever ran before it. */
static inline void oxphp_umask_enter_new(void) {
    oxphp_umask_end();
}

/* Take the mask a parking request or task set with it, giving the process the
 * server's for what the worker runs in the window. */
static void oxphp_fiber_park_umask(oxphp_request_fiber *fiber) {
    if (oxphp_umask_cell == -1) {
        return;
    }
    fiber->php_state.umask_parked = true;
    fiber->php_state.umask_parked_mask = oxphp_umask_cell;
    oxphp_umask_end();
}

static void oxphp_fiber_unpark_umask(oxphp_request_fiber *fiber) {
    if (!fiber->php_state.umask_parked) {
        oxphp_umask_end();
        return;
    }
    fiber->php_state.umask_parked = false;
    oxphp_umask_cell = fiber->php_state.umask_parked_mask;
    umask((mode_t)oxphp_umask_cell);
}

/* ─── Locale, mbstring settings and time zone per request ─── */

/* setlocale(), mb_internal_encoding(), mb_http_output(),
 * mb_substitute_character(), mb_detect_order(), mb_regex_encoding() and
 * date_default_timezone_set() set state PHP keeps per thread, and PHP's request
 * shutdown and startup put it back: the locale by basic's shutdown, mbstring's
 * settings by its startup, which takes each from its directives, the time zone by
 * date's shutdown. A worker runs those once in its life, so each is put back here,
 * as a request or task starts and ends, and taken off the thread while it is
 * parked. Each goes back to what the worker's boot set, as a directive the boot
 * set with ini_set() does. PHP's request shutdown also drops where
 * mb_output_handler() is in a response and the errors of the last date parsed:
 * those start empty here too, whatever the boot left.
 *
 * mbstring's and date's globals are private to them and their ids are not
 * exported, so they are reached through the module registry, as zlib's are;
 * mbstring may be missing, or loaded as a shared extension.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/mbstring/mbstring.c
 *       PHP_RINIT_FUNCTION(mbstring), PHP_FUNCTION(mb_internal_encoding),
 *       PHP_FUNCTION(mb_http_output), PHP_FUNCTION(mb_substitute_character),
 *       PHP_FUNCTION(mb_detect_order); ext/date/php_date.c
 *       PHP_FUNCTION(date_default_timezone_set), PHP_RSHUTDOWN_FUNCTION(date) */

static void *oxphp_module_globals(const char *name, size_t len, size_t size) {
    const zend_module_entry *module = zend_hash_str_find_ptr(&module_registry, name, len);
    if (module == NULL || module->globals_size != size) {
        return NULL;
    }
    return TSRMG_BULK(*module->globals_id_ptr, void *);
}

static zend_date_globals *oxphp_date_globals(void) {
    static __thread zend_date_globals *globals;
    static __thread bool looked_up;
    if (!looked_up) {
        looked_up = true;
        globals = oxphp_module_globals(ZEND_STRL("date"), sizeof(zend_date_globals));
    }
    return globals;
}

/* What the boot set, from oxphp_regional_floor_take() to
 * oxphp_regional_floor_leave(): NULL where it set no time zone, which leaves
 * date.timezone's. */
static __thread char *oxphp_floor_timezone;

static bool oxphp_timezone_own(const zend_date_globals *date) {
    return date->timezone != NULL
        && (oxphp_floor_timezone == NULL || strcmp(date->timezone, oxphp_floor_timezone) != 0);
}

static void oxphp_timezone_to_floor(zend_date_globals *date) {
    if (date->timezone != NULL) {
        efree(date->timezone);
    }
    date->timezone = oxphp_floor_timezone != NULL ? estrdup(oxphp_floor_timezone) : NULL;
}

/* SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/date/lib/timelib.c
 *       timelib_error_container_dtor(), which libphp does not export */
static void oxphp_date_errors_free(timelib_error_container *errors) {
    for (int i = 0; i < errors->warning_count; i++) {
        timelib_free(errors->warning_messages[i].message);
    }
    timelib_free(errors->warning_messages);
    for (int i = 0; i < errors->error_count; i++) {
        timelib_free(errors->error_messages[i].message);
    }
    timelib_free(errors->error_messages);
    timelib_free(errors);
}

static void oxphp_date_errors_drop(zend_date_globals *date) {
    if (date->last_errors != NULL) {
        oxphp_date_errors_free(date->last_errors);
        date->last_errors = NULL;
    }
}

/* mbstring's globals, as ext/mbstring/mbstring.h declares them. Declared here
 * because mbstring's headers are only there where mbstring was built with PHP —
 * the 8.6 images add it afterwards, as a shared extension — and because the
 * fields past http_output_conv_mimetypes move with mb_regex's (HAVE_MBREGEX),
 * which is mbstring's own configure result, not the one the php_config.h this
 * file sees records. Both forms are declared and the one in use is told by the
 * size the module registered; wherever the header is there, the form it
 * declares is checked against it below.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/mbstring/mbstring.h
 *       ZEND_BEGIN_MODULE_GLOBALS(mbstring) */
typedef struct {
    char *internal_encoding_name;
    const void *internal_encoding;              /* const mbfl_encoding * */
    const void *current_internal_encoding;
    const void *http_output_encoding;
    const void *current_http_output_encoding;
    const void *http_input_identify[OXPHP_MB_INPUT_COUNT]; /* and _get, _post, _cookie, _string */
    const void **http_input_list;
    size_t http_input_list_size;
    const void **detect_order_list;
    size_t detect_order_list_size;
    const void **current_detect_order_list;     /* emalloc */
    size_t current_detect_order_list_size;
    int *default_detect_order_list;             /* enum mbfl_no_encoding * */
    size_t default_detect_order_list_size;
    HashTable *all_encodings_list;
    int filter_illegal_mode;
    uint32_t filter_illegal_substchar;
    int current_filter_illegal_mode;
    uint32_t current_filter_illegal_substchar;
    int language;                               /* enum mbfl_no_language */
    bool encoding_translation;
    bool strict_detection;
    size_t illegalchars;
    bool outconv_enabled;
    unsigned int outconv_state;
    void *http_output_conv_mimetypes;
} oxphp_mb_head;

typedef struct {
    zend_string *last_used_encoding_name;
    const void *last_used_encoding;
    bool internal_encoding_set;
    bool http_output_set;
    bool http_input_set;
} oxphp_mb_tail;

typedef struct {
    oxphp_mb_head head;
    oxphp_mb_tail tail;
} oxphp_mb_globals_plain;

typedef struct {
    oxphp_mb_head head;
    void *mb_regex_globals;
    zend_long regex_stack_limit;
    oxphp_mb_tail tail;
    zend_long regex_retry_limit;
} oxphp_mb_globals_mbregex;

#ifdef OXPHP_HAVE_MBSTRING_H
# ifdef HAVE_MBREGEX
#  define OXPHP_MB_FORM oxphp_mb_globals_mbregex
# else
#  define OXPHP_MB_FORM oxphp_mb_globals_plain
# endif
# define OXPHP_MB_AT(field, mirror) \
    (offsetof(zend_mbstring_globals, field) == offsetof(OXPHP_MB_FORM, mirror))
_Static_assert(sizeof(zend_mbstring_globals) == sizeof(OXPHP_MB_FORM)
               && OXPHP_MB_AT(internal_encoding, head.internal_encoding)
               && OXPHP_MB_AT(current_internal_encoding, head.current_internal_encoding)
               && OXPHP_MB_AT(http_output_encoding, head.http_output_encoding)
               && OXPHP_MB_AT(current_http_output_encoding, head.current_http_output_encoding)
               && OXPHP_MB_AT(http_input_identify, head.http_input_identify[0])
               && OXPHP_MB_AT(http_input_identify_string,
                              head.http_input_identify[OXPHP_MB_INPUT_COUNT - 1])
               && OXPHP_MB_AT(current_detect_order_list, head.current_detect_order_list)
               && OXPHP_MB_AT(current_detect_order_list_size,
                              head.current_detect_order_list_size)
               && OXPHP_MB_AT(current_filter_illegal_mode, head.current_filter_illegal_mode)
               && OXPHP_MB_AT(current_filter_illegal_substchar,
                              head.current_filter_illegal_substchar)
               && OXPHP_MB_AT(illegalchars, head.illegalchars)
               && OXPHP_MB_AT(outconv_enabled, head.outconv_enabled)
               && OXPHP_MB_AT(outconv_state, head.outconv_state)
               && OXPHP_MB_AT(http_output_conv_mimetypes, head.http_output_conv_mimetypes)
               && OXPHP_MB_AT(last_used_encoding_name, tail.last_used_encoding_name)
               && OXPHP_MB_AT(internal_encoding_set, tail.internal_encoding_set)
               && OXPHP_MB_AT(http_output_set, tail.http_output_set),
               "oxphp_mb_globals_* is ext/mbstring/mbstring.h's zend_mbstring_globals");
# undef OXPHP_MB_AT
# undef OXPHP_MB_FORM
#endif

/* The two parts of this thread's mbstring globals the settings live in. */
typedef struct {
    oxphp_mb_head *head;
    oxphp_mb_tail *tail;
} oxphp_mb;

/* Looked up once per thread: every start, park and resume asks. NULL where
 * mbstring is not loaded, or its globals are of neither form. */
static const oxphp_mb *oxphp_mbstring_globals(void) {
    static __thread oxphp_mb mb;
    static __thread bool looked_up;
    if (!looked_up) {
        looked_up = true;
        const zend_module_entry *module =
            zend_hash_str_find_ptr(&module_registry, ZEND_STRL("mbstring"));
        if (module != NULL && module->globals_size == sizeof(oxphp_mb_globals_plain)) {
            oxphp_mb_globals_plain *g = TSRMG_BULK(*module->globals_id_ptr,
                                                   oxphp_mb_globals_plain *);
            mb = (oxphp_mb) {&g->head, &g->tail};
        } else if (module != NULL
                   && module->globals_size == sizeof(oxphp_mb_globals_mbregex)) {
            oxphp_mb_globals_mbregex *g = TSRMG_BULK(*module->globals_id_ptr,
                                                     oxphp_mb_globals_mbregex *);
            mb = (oxphp_mb) {&g->head, &g->tail};
        }
    }
    return mb.head != NULL ? &mb : NULL;
}

/* What the boot set. An encoding is NULL where it set none, which leaves its
 * base, the one mbstring's directives named then. The substitute character and
 * the detection order are the ones the boot left, set or taken from the
 * directives; the order is a copy, since mb_detect_order() frees the list it
 * replaces. */
static __thread const void *oxphp_floor_internal_encoding;
static __thread const void *oxphp_floor_internal_base;
static __thread const void *oxphp_floor_http_output;
static __thread const void *oxphp_floor_http_output_base;
static __thread int oxphp_floor_substitute_mode;
static __thread uint32_t oxphp_floor_substitute_char;
static __thread const void **oxphp_floor_detect_order;
static __thread size_t oxphp_floor_detect_order_size;

/* Whether an encoding is a request's own. Where the boot set none, one that is
 * set is, by the function or by the deprecated directive of its name; one derived
 * from default_charset and its kin follows them, and they are put back with the
 * request's other ini directives. Where the boot set one, so is one marked not
 * set: only the deprecated directive does that, as a request empties it and as it
 * is put back.
 * SYNC: php-src ext/mbstring/mbstring.c mbstring_internal_encoding_changed_hook(),
 *       OnUpdate_mbstring_internal_encoding(), OnUpdate_mbstring_http_output() */
static bool oxphp_encoding_own(bool set, const void *current, const void *floor) {
    return floor == NULL ? set : !set || current != floor;
}

static bool oxphp_internal_encoding_own(const oxphp_mb *mb) {
    return oxphp_encoding_own(mb->tail->internal_encoding_set,
                              mb->head->current_internal_encoding,
                              oxphp_floor_internal_encoding);
}

/* The base too: the deprecated directive moves it, and stays on the worker while
 * its request is parked. Written, not derived again by
 * php_internal_encoding_changed(), which warns where default_charset names an
 * encoding mbstring does not know. */
static void oxphp_internal_encoding_to_floor(const oxphp_mb *mb) {
    mb->tail->internal_encoding_set = oxphp_floor_internal_encoding != NULL;
    mb->head->internal_encoding = oxphp_floor_internal_base;
    mb->head->current_internal_encoding = oxphp_floor_internal_encoding != NULL
        ? oxphp_floor_internal_encoding : oxphp_floor_internal_base;
}

static bool oxphp_http_output_own(const oxphp_mb *mb) {
    return oxphp_encoding_own(mb->tail->http_output_set,
                              mb->head->current_http_output_encoding,
                              oxphp_floor_http_output);
}

static void oxphp_http_output_to_floor(const oxphp_mb *mb) {
    mb->tail->http_output_set = oxphp_floor_http_output != NULL;
    mb->head->http_output_encoding = oxphp_floor_http_output_base;
    mb->head->current_http_output_encoding = oxphp_floor_http_output != NULL
        ? oxphp_floor_http_output : oxphp_floor_http_output_base;
}

/* By value: mbstring.substitute_character's handler sets the current character
 * too, and is put back with the request's other ini directives. */
static bool oxphp_substitute_own(const oxphp_mb *mb) {
    return mb->head->current_filter_illegal_mode != oxphp_floor_substitute_mode
        || mb->head->current_filter_illegal_substchar != oxphp_floor_substitute_char;
}

static void oxphp_substitute_to_floor(const oxphp_mb *mb) {
    mb->head->current_filter_illegal_mode = oxphp_floor_substitute_mode;
    mb->head->current_filter_illegal_substchar = oxphp_floor_substitute_char;
}

static const void **oxphp_detect_order_copy(const void **list, size_t size) {
    if (list == NULL) {
        return NULL;
    }
    const void **copy = safe_emalloc(size, sizeof(*list), 0);
    memcpy(ZEND_VOIDP(copy), list, size * sizeof(*list));
    return copy;
}

/* By value: on 8.6 mbstring.detect_order's handler replaces the current list
 * too, at runtime though not as it is put back. */
static bool oxphp_detect_order_own(const oxphp_mb *mb) {
    size_t size = mb->head->current_detect_order_list_size;
    if (size != oxphp_floor_detect_order_size
            || (mb->head->current_detect_order_list == NULL) != (oxphp_floor_detect_order == NULL)) {
        return true;
    }
    return size > 0 && memcmp(ZEND_VOIDP(mb->head->current_detect_order_list),
                              ZEND_VOIDP(oxphp_floor_detect_order),
                              size * sizeof(*oxphp_floor_detect_order)) != 0;
}

/* mb_output_handler() converts from a response's first piece to its last, and
 * keeps here that it is, and where in a character its input stopped. */
static void oxphp_outconv_to_floor(const oxphp_mb *mb) {
    mb->head->outconv_enabled = false;
    mb->head->outconv_state = 0;
}

/* What mbstring reports of the text it was given: the encodings mb_http_input()
 * names, and the characters mb_get_info() counts as illegal, for which
 * mb_check_encoding() with no argument answers false. */
static void oxphp_mb_reports_to_floor(const oxphp_mb *mb) {
    memset(mb->head->http_input_identify, 0, sizeof(mb->head->http_input_identify));
    mb->head->illegalchars = 0;
}

/* mb_regex's globals are private to ext/mbstring/php_mbregex.c, so its encoding
 * is read and set through mb_regex_encoding(), and only where it can have moved:
 * since the thread was last at its floor that function has set one, or a directive
 * has, which sets mbstring's base to the same one. Where the boot called the
 * function, its encoding need not be the base's and a directive can move it with
 * the base left as it was, so there it is always read. What mb_ereg_search_init()
 * starts stays the worker's: no function reads all of it.
 * SYNC: php-src ext/mbstring/mbstring.c _php_mb_ini_mbstring_internal_encoding_set() */
static __thread bool oxphp_mb_regex_was_set;
static __thread bool oxphp_floor_mb_regex_was_set;
static __thread zend_string *oxphp_floor_mb_regex;

void oxphp_fiber_note_mb_regex_encoding(void) {
    oxphp_mb_regex_was_set = true;
}

/* The encoding, or, given `name`, one it returned before put back; NULL where
 * there is no such function. Its handler is called on a frame of its own, as
 * oxphp_cwd_call_chdir() calls chdir()'s: zend_call_function() would raise the
 * deprecation the function carries from 8.6. */
static zend_string *oxphp_mb_regex_call(zend_string *name) {
    zend_function *fn = zend_hash_str_find_ptr(CG(function_table), ZEND_STRL("mb_regex_encoding"));
    if (fn == NULL || fn->type != ZEND_INTERNAL_FUNCTION) {
        return NULL;
    }
    zval ret;
    ZVAL_NULL(&ret);
    zend_execute_data *call = zend_vm_stack_push_call_frame(ZEND_CALL_TOP_FUNCTION, fn,
                                                            name != NULL, NULL);
    if (name != NULL) {
        ZVAL_STR_COPY(ZEND_CALL_ARG(call, 1), name);
    }
    call->prev_execute_data = EG(current_execute_data);
    EG(current_execute_data) = call;
    fn->internal_function.handler(call, &ret);
    EG(current_execute_data) = call->prev_execute_data;
    zend_vm_stack_free_args(call);
    zend_vm_stack_free_call_frame(call);
    return Z_TYPE(ret) == IS_STRING ? Z_STR(ret) : NULL;
}

/* Put mb_regex's encoding back to the boot's. The one a request set, for the
 * caller to release; NULL where it stood at the boot's. Ahead of
 * oxphp_mbstring_encodings_to_floor(), which puts the base back. */
static zend_string *oxphp_mb_regex_take(const oxphp_mb *mb) {
    if (oxphp_floor_mb_regex == NULL
            || !(oxphp_mb_regex_was_set || oxphp_floor_mb_regex_was_set
                 || mb->head->internal_encoding != oxphp_floor_internal_base)) {
        return NULL;
    }
    zend_string *own = oxphp_mb_regex_call(NULL);
    if (own != NULL && zend_string_equals(own, oxphp_floor_mb_regex)) {
        zend_string_release(own);
        own = NULL;
    }
    if (own != NULL) {
        oxphp_mb_regex_call(oxphp_floor_mb_regex);
    }
    /* Past the call above, which marks it as a request's call does. */
    oxphp_mb_regex_was_set = false;
    return own;
}

/* The list standing is left to the caller. */
static void oxphp_detect_order_to_floor(const oxphp_mb *mb) {
    mb->head->current_detect_order_list = oxphp_detect_order_copy(oxphp_floor_detect_order,
                                                                  oxphp_floor_detect_order_size);
    mb->head->current_detect_order_list_size = oxphp_floor_detect_order_size;
}

static void oxphp_mbstring_floor_take(const oxphp_mb *mb) {
    oxphp_floor_internal_encoding = mb->tail->internal_encoding_set
        ? mb->head->current_internal_encoding : NULL;
    oxphp_floor_internal_base = mb->head->internal_encoding;
    oxphp_floor_http_output = mb->tail->http_output_set
        ? mb->head->current_http_output_encoding : NULL;
    oxphp_floor_http_output_base = mb->head->http_output_encoding;
    oxphp_floor_substitute_mode = mb->head->current_filter_illegal_mode;
    oxphp_floor_substitute_char = mb->head->current_filter_illegal_substchar;
    oxphp_floor_detect_order = oxphp_detect_order_copy(mb->head->current_detect_order_list,
                                                       mb->head->current_detect_order_list_size);
    oxphp_floor_detect_order_size = mb->head->current_detect_order_list_size;
    oxphp_floor_mb_regex = oxphp_mb_regex_call(NULL);
    oxphp_floor_mb_regex_was_set |= oxphp_mb_regex_was_set;
}

static void oxphp_mbstring_encodings_to_floor(const oxphp_mb *mb) {
    zend_string *regex = oxphp_mb_regex_take(mb);
    if (regex != NULL) {
        zend_string_release(regex);
    }
    if (oxphp_internal_encoding_own(mb)) {
        oxphp_internal_encoding_to_floor(mb);
    }
    if (oxphp_http_output_own(mb)) {
        oxphp_http_output_to_floor(mb);
    }
}

static void oxphp_mbstring_to_floor(const oxphp_mb *mb) {
    oxphp_mbstring_encodings_to_floor(mb);
    oxphp_outconv_to_floor(mb);
    oxphp_mb_reports_to_floor(mb);
    if (oxphp_substitute_own(mb)) {
        oxphp_substitute_to_floor(mb);
    }
    if (oxphp_detect_order_own(mb)) {
        if (mb->head->current_detect_order_list != NULL) {
            efree(ZEND_VOIDP(mb->head->current_detect_order_list));
        }
        oxphp_detect_order_to_floor(mb);
    }
}

static void oxphp_mbstring_floor_leave(void) {
    oxphp_floor_internal_encoding = NULL;
    oxphp_floor_http_output = NULL;
    if (oxphp_floor_detect_order != NULL) {
        efree(ZEND_VOIDP(oxphp_floor_detect_order));
        oxphp_floor_detect_order = NULL;
    }
    oxphp_floor_detect_order_size = 0;
    if (oxphp_floor_mb_regex != NULL) {
        zend_string_release(oxphp_floor_mb_regex);
        oxphp_floor_mb_regex = NULL;
    }
}

static void oxphp_mbstring_park(const oxphp_mb *mb, oxphp_request_fiber *fiber) {
    fiber->php_state.mb_regex_parked = oxphp_mb_regex_take(mb);
    if (oxphp_internal_encoding_own(mb)) {
        fiber->php_state.internal_encoding_parked = (oxphp_mb_encoding) {
            true, mb->tail->internal_encoding_set, mb->head->current_internal_encoding,
            mb->head->internal_encoding};
        oxphp_internal_encoding_to_floor(mb);
    }
    if (oxphp_http_output_own(mb)) {
        fiber->php_state.http_output_parked = (oxphp_mb_encoding) {
            true, mb->tail->http_output_set, mb->head->current_http_output_encoding,
            mb->head->http_output_encoding};
        oxphp_http_output_to_floor(mb);
    }
    fiber->php_state.outconv_enabled_parked = mb->head->outconv_enabled;
    fiber->php_state.outconv_state_parked = mb->head->outconv_state;
    oxphp_outconv_to_floor(mb);
    memcpy(fiber->php_state.http_input_parked, mb->head->http_input_identify,
           sizeof(fiber->php_state.http_input_parked));
    fiber->php_state.illegalchars_parked = mb->head->illegalchars;
    oxphp_mb_reports_to_floor(mb);
    if (oxphp_substitute_own(mb)) {
        fiber->php_state.substitute_parked = true;
        fiber->php_state.substitute_mode_parked = mb->head->current_filter_illegal_mode;
        fiber->php_state.substitute_char_parked = mb->head->current_filter_illegal_substchar;
        oxphp_substitute_to_floor(mb);
    }
    if (oxphp_detect_order_own(mb)) {
        fiber->php_state.detect_order_parked = mb->head->current_detect_order_list;
        fiber->php_state.detect_order_size_parked = mb->head->current_detect_order_list_size;
        oxphp_detect_order_to_floor(mb);
    }
}

/* Onto a thread at its floor. */
static void oxphp_mbstring_unpark(const oxphp_mb *mb, oxphp_request_fiber *fiber) {
    if (fiber->php_state.internal_encoding_parked.parked) {
        mb->head->internal_encoding = fiber->php_state.internal_encoding_parked.base;
        mb->head->current_internal_encoding = fiber->php_state.internal_encoding_parked.current;
        mb->tail->internal_encoding_set = fiber->php_state.internal_encoding_parked.set;
    }
    if (fiber->php_state.http_output_parked.parked) {
        mb->head->http_output_encoding = fiber->php_state.http_output_parked.base;
        mb->head->current_http_output_encoding = fiber->php_state.http_output_parked.current;
        mb->tail->http_output_set = fiber->php_state.http_output_parked.set;
    }
    mb->head->outconv_enabled = fiber->php_state.outconv_enabled_parked;
    mb->head->outconv_state = fiber->php_state.outconv_state_parked;
    memcpy(mb->head->http_input_identify, fiber->php_state.http_input_parked,
           sizeof(mb->head->http_input_identify));
    mb->head->illegalchars = fiber->php_state.illegalchars_parked;
    if (fiber->php_state.mb_regex_parked != NULL) {
        oxphp_mb_regex_call(fiber->php_state.mb_regex_parked);
        zend_string_release(fiber->php_state.mb_regex_parked);
        fiber->php_state.mb_regex_parked = NULL;
    }
    if (fiber->php_state.substitute_parked) {
        mb->head->current_filter_illegal_mode = fiber->php_state.substitute_mode_parked;
        mb->head->current_filter_illegal_substchar = fiber->php_state.substitute_char_parked;
    }
    if (fiber->php_state.detect_order_parked != NULL) {
        if (mb->head->current_detect_order_list != NULL) {
            efree(ZEND_VOIDP(mb->head->current_detect_order_list));
        }
        mb->head->current_detect_order_list = fiber->php_state.detect_order_parked;
        mb->head->current_detect_order_list_size = fiber->php_state.detect_order_size_parked;
        fiber->php_state.detect_order_parked = NULL;
    }
}

/* ext/soap's globals, private to it. From 8.5 on the tables of default encodings are
 * the process's and not among them.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/soap/php_soap.h
 *       ZEND_BEGIN_MODULE_GLOBALS(soap) */
typedef struct {
#if PHP_VERSION_ID < 80500
    HashTable default_encodings[3];
#endif
    HashTable *typemap;
    int cur_uniq_ns;
    int soap_version;
    void *sdl;
    char *error_code;
    zval error_object;
    bool use_soap_error_handler;
    char cache_mode;
    char cache_enabled;
    char *cache_dir;
    zend_long cache_ttl;
    zend_long cache_limit;
    HashTable *mem_cache;
    void *encoding;
    HashTable *class_map;
    int features;
    HashTable wsdl_cache;
    int cur_uniq_ref;
    HashTable *ref_map;
    unsigned int decode_depth;
} oxphp_soap_globals;

/* The fields of oxphp_soap_call. ext/soap puts them back as a call returns, but no call
 * is alone on a thread where requests take turns inside one: without these a request
 * would decode its response by another's WSDL, or have a fatal turned into a fault of
 * another's client. */
#define OXPHP_SOAP_CALL_FIELDS(X) \
    X(typemap) X(cur_uniq_ns) X(soap_version) X(sdl) X(error_code) X(error_object) \
    X(use_soap_error_handler) X(encoding) X(class_map) X(features) X(cur_uniq_ref) \
    X(decode_depth)

/* What the boot left. */
static __thread oxphp_soap_call oxphp_floor_soap;

/* The globals of an extension that allocates them itself, so that its module entry names
 * neither them nor their size: a directive bound to one of their fields holds their id and
 * that field's offset. NULL without the extension, or if the field is not where the caller
 * has it.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_ini.h STD_ZEND_INI_ENTRY();
 *       ext/soap/soap.c, ext/filter/filter.c PHP_INI_BEGIN(), PHP_MINIT_FUNCTION() */
static void *oxphp_globals_of_directive(const char *name, size_t len, size_t field) {
    const zend_ini_entry *entry = zend_hash_str_find_ptr(EG(ini_directives), name, len);
    if (entry == NULL || (size_t) entry->mh_arg1 != field) {
        return NULL;
    }
    return TSRMG_BULK(*(const ts_rsrc_id *) entry->mh_arg2, void *);
}

/* The directive's offset is the one check of the layout above there is. */
static oxphp_soap_globals *oxphp_soap(void) {
    static __thread oxphp_soap_globals *globals;
    static __thread bool looked_up;
    if (!looked_up) {
        looked_up = true;
        globals = oxphp_globals_of_directive(ZEND_STRL("soap.wsdl_cache_limit"),
                                             offsetof(oxphp_soap_globals, cache_limit));
    }
    return globals;
}

static void oxphp_soap_copy_out(oxphp_soap_call *to, const oxphp_soap_globals *from) {
#define OXPHP_SOAP_COPY(field) to->field = from->field;
    OXPHP_SOAP_CALL_FIELDS(OXPHP_SOAP_COPY)
}

static void oxphp_soap_copy_in(oxphp_soap_globals *to, const oxphp_soap_call *from) {
    OXPHP_SOAP_CALL_FIELDS(OXPHP_SOAP_COPY)
#undef OXPHP_SOAP_COPY
}

/* ext/soap frees a service description as its memory cache lets go of it, for a newer one
 * of the same address or past soap.wsdl_cache_limit, while the SoapClient and SoapServer
 * objects made with it hold a bare pointer to it: those of a request that waits, or of the
 * bootstrap, would go on with freed memory. Here it is kept for as long as one of them is
 * left, and freed the next time the cache lets go of any. What the thread has as it ends
 * stays allocated, as the cache does: ext/soap frees the main thread's alone.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/soap/php_sdl.c get_sdl(), delete_psdl(),
 *       struct _sdl_cache_bucket; ext/soap/soap.c PHP_MSHUTDOWN_FUNCTION(soap) */
static __thread HashTable oxphp_wsdl_evicted; /* its destructor is the cache's own */

/* NULL, which no object has, for a class disable_classes names, where PHP still has that:
 * the class is left with the handlers of any plain object. */
static const zend_object_handlers *oxphp_soap_handlers(const char *name, size_t len) {
    const zend_class_entry *ce = zend_hash_str_find_ptr(CG(class_table), name, len);
    return ce->default_object_handlers == &std_object_handlers ? NULL : ce->default_object_handlers;
}

/* SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/soap/php_soap.h struct soap_sdl_object,
 *       struct _soapService; ext/soap/soap.c soap_server_object, delete_service();
 *       Zend/zend_objects_API.h SET_OBJ_BUCKET_NUMBER() */
static bool oxphp_wsdl_is_held(const void *sdl) {
    const zend_object_handlers *of_client = oxphp_soap_handlers(ZEND_STRL("soap\\sdl"));
    const zend_object_handlers *server = oxphp_soap_handlers(ZEND_STRL("soapserver"));
    const uint32_t top = EG(objects_store).top;
    for (uint32_t i = 1; i < top; i++) {
        const zend_object *object = EG(objects_store).object_buckets[i];
        if (!IS_OBJ_VALID(object)) {
            /* A free handle has the number of the next one here, an object being freed its
             * address. A server reads its description after destructors that can wait, and
             * nothing tells whether it has yet: one being freed counts as holding any. */
            if (GET_OBJ_BUCKET_NUMBER(object) >= (intptr_t) top) {
                object = (const zend_object *) ((uintptr_t) object & ~(uintptr_t) OBJ_BUCKET_INVALID);
                if (object->handlers == server) {
                    return true;
                }
            }
            continue;
        }
        const bool serves = object->handlers == server;
        if (!serves && object->handlers != of_client) {
            continue;
        }
        const void *held = *(void *const *) ((const char *) object - object->handlers->offset);
        if (serves && held != NULL) {
            held = *(void *const *) held;
        }
        if (held == sdl) {
            return true;
        }
    }
    return false;
}

static int oxphp_wsdl_drop_unheld(zval *evicted) {
    return oxphp_wsdl_is_held(*(void **) Z_PTR_P(evicted)) ? ZEND_HASH_APPLY_KEEP : ZEND_HASH_APPLY_REMOVE;
}

static void oxphp_wsdl_evict(zval *cached) {
    zend_hash_next_index_insert_ptr(&oxphp_wsdl_evicted, Z_PTR_P(cached));
    zend_hash_apply(&oxphp_wsdl_evicted, oxphp_wsdl_drop_unheld);
}

/* ext/soap makes the cache with the first description it puts there. */
static void oxphp_wsdl_cache_watch(const oxphp_soap_globals *soap) {
    if (soap->mem_cache != NULL && soap->mem_cache->pDestructor != oxphp_wsdl_evict) {
        zend_hash_init(&oxphp_wsdl_evicted, 0, NULL, soap->mem_cache->pDestructor, 1);
        soap->mem_cache->pDestructor = oxphp_wsdl_evict;
    }
}

/* A table of values still standing was abandoned by a fatal in the middle of an encoding
 * or decoding, together with the references to those values the call's own C code held.
 * They are lost already, so the ones the table counts are not given back either, which
 * could run a destructor here. */
static void oxphp_soap_to_floor(oxphp_soap_globals *soap) {
    oxphp_wsdl_cache_watch(soap);
    oxphp_soap_copy_in(soap, &oxphp_floor_soap);
    if (soap->ref_map != NULL) {
        soap->ref_map->pDestructor = NULL;
        zend_hash_destroy(soap->ref_map);
        efree(soap->ref_map);
        soap->ref_map = NULL;
    }
}

void oxphp_soap_throws_no_fault(void) {
    oxphp_soap_globals *soap = oxphp_soap();
    if (soap != NULL) {
        soap->use_soap_error_handler = false;
    }
}

void oxphp_regional_floor_take(void) {
    oxphp_locale_floor_take();
    const oxphp_soap_globals *soap = oxphp_soap();
    if (soap != NULL) {
        oxphp_soap_copy_out(&oxphp_floor_soap, soap);
    }
    const oxphp_mb *mb = oxphp_mbstring_globals();
    if (mb != NULL) {
        oxphp_mbstring_floor_take(mb);
    }
    zend_date_globals *date = oxphp_date_globals();
    if (date != NULL && date->timezone != NULL) {
        oxphp_floor_timezone = estrdup(date->timezone);
    }
}

/* The encodings alone, for a request's end to drop before its ini is put back:
 * putting back default_charset or the directives it stands in for moves the
 * encodings derived from them only where none is set, and mbstring's request
 * shutdown drops a request's before the engine puts its ini back.
 * SYNC: php-src main/main.c php_request_shutdown();
 *       ext/mbstring/mbstring.c mbstring_internal_encoding_changed_hook() */
static void oxphp_encodings_to_floor(void) {
    const oxphp_mb *mb = oxphp_mbstring_globals();
    if (mb != NULL) {
        oxphp_mbstring_encodings_to_floor(mb);
    }
}

/* Put the thread back to its floor where what ran there set its own. */
static void oxphp_regional_to_floor(void) {
    oxphp_locale_enter_new();
    oxphp_soap_globals *soap = oxphp_soap();
    if (soap != NULL) {
        oxphp_soap_to_floor(soap);
    }
    const oxphp_mb *mb = oxphp_mbstring_globals();
    if (mb != NULL) {
        oxphp_mbstring_to_floor(mb);
    }
    zend_date_globals *date = oxphp_date_globals();
    if (date != NULL) {
        if (oxphp_timezone_own(date)) {
            oxphp_timezone_to_floor(date);
        }
        oxphp_date_errors_drop(date);
    }
}

void oxphp_regional_floor_leave(void) {
    oxphp_regional_to_floor();
    /* What the boot set stays set, for the script past the loop. */
    oxphp_mbstring_floor_leave();
    if (oxphp_floor_timezone != NULL) {
        efree(oxphp_floor_timezone);
        oxphp_floor_timezone = NULL;
    }
    oxphp_locale_floor_leave();
}

/* Take what a parking request or task set with it and put the thread back to its
 * floor, for what the worker runs in the window. */
static void oxphp_fiber_park_regional(oxphp_request_fiber *fiber) {
    ZEND_ASSERT(fiber->php_state.locale_parked == NULL
                && !fiber->php_state.internal_encoding_parked.parked
                && !fiber->php_state.http_output_parked.parked
                && fiber->php_state.mb_regex_parked == NULL
                && !fiber->php_state.substitute_parked
                && fiber->php_state.detect_order_parked == NULL
                && fiber->php_state.timezone_parked == NULL
                && fiber->php_state.date_errors_parked == NULL);
    fiber->php_state.locale_parked = oxphp_locale_park();
    const oxphp_mb *mb = oxphp_mbstring_globals();
    if (mb != NULL) {
        oxphp_mbstring_park(mb, fiber);
    }
    zend_date_globals *date = oxphp_date_globals();
    if (date != NULL) {
        if (oxphp_timezone_own(date)) {
            fiber->php_state.timezone_parked = date->timezone;
            date->timezone = NULL;
            oxphp_timezone_to_floor(date);
        }
        fiber->php_state.date_errors_parked = date->last_errors;
        date->last_errors = NULL;
    }
    oxphp_soap_globals *soap = oxphp_soap();
    if (soap != NULL) {
        oxphp_soap_copy_out(&fiber->php_state.soap_parked, soap);
        fiber->php_state.soap_refs = soap->ref_map;
        soap->ref_map = NULL;
        oxphp_soap_to_floor(soap);
    }
}

/* And give it back on resume, over whatever the window set with no request to
 * own it. */
static void oxphp_fiber_unpark_regional(oxphp_request_fiber *fiber) {
    oxphp_regional_to_floor();
    oxphp_locale_unpark(fiber->php_state.locale_parked);
    fiber->php_state.locale_parked = NULL;
    const oxphp_mb *mb = oxphp_mbstring_globals();
    if (mb != NULL) {
        oxphp_mbstring_unpark(mb, fiber);
    }
    fiber->php_state.internal_encoding_parked.parked = false;
    fiber->php_state.http_output_parked.parked = false;
    fiber->php_state.substitute_parked = false;
    zend_date_globals *date = oxphp_date_globals();
    if (date != NULL) {
        if (fiber->php_state.timezone_parked != NULL) {
            if (date->timezone != NULL) {
                efree(date->timezone);
            }
            date->timezone = fiber->php_state.timezone_parked;
            fiber->php_state.timezone_parked = NULL;
        }
        date->last_errors = fiber->php_state.date_errors_parked;
        fiber->php_state.date_errors_parked = NULL;
    }
    oxphp_soap_globals *soap = oxphp_soap();
    if (soap != NULL) {
        oxphp_soap_copy_in(soap, &fiber->php_state.soap_parked);
        soap->ref_map = fiber->php_state.soap_refs;
        fiber->php_state.soap_refs = NULL;
    }
}

/* The directory, the file mode mask, the locale, the mbstring settings, the
 * time zone and the SOAP call, for every way a request or task starts, parks and
 * runs again: the scheduler's, and the unwind of one torn down while parked. */
static void oxphp_settings_to_floor(void) {
    oxphp_cwd_enter_new();
    oxphp_umask_enter_new();
    oxphp_regional_to_floor();
}

static void oxphp_fiber_park_settings(oxphp_request_fiber *fiber) {
    oxphp_fiber_park_cwd(fiber);
    oxphp_fiber_park_umask(fiber);
    oxphp_fiber_park_regional(fiber);
}

static void oxphp_fiber_unpark_settings(oxphp_request_fiber *fiber) {
    oxphp_fiber_unpark_cwd(fiber);
    oxphp_fiber_unpark_umask(fiber);
    oxphp_fiber_unpark_regional(fiber);
}

/* For a fiber torn down while parked. */
static void oxphp_fiber_free_regional(oxphp_request_fiber *fiber) {
    oxphp_locale_parked_free(fiber->php_state.locale_parked);
    fiber->php_state.locale_parked = NULL;
    fiber->php_state.internal_encoding_parked.parked = false;
    fiber->php_state.http_output_parked.parked = false;
    fiber->php_state.substitute_parked = false;
    if (fiber->php_state.mb_regex_parked != NULL) {
        zend_string_release(fiber->php_state.mb_regex_parked);
        fiber->php_state.mb_regex_parked = NULL;
    }
    if (fiber->php_state.detect_order_parked != NULL) {
        efree(ZEND_VOIDP(fiber->php_state.detect_order_parked));
        fiber->php_state.detect_order_parked = NULL;
    }
    if (fiber->php_state.timezone_parked != NULL) {
        efree(fiber->php_state.timezone_parked);
        fiber->php_state.timezone_parked = NULL;
    }
    if (fiber->php_state.date_errors_parked != NULL) {
        oxphp_date_errors_free(fiber->php_state.date_errors_parked);
        fiber->php_state.date_errors_parked = NULL;
    }
}

void oxphp_scheduler_release_regional(oxphp_fiber_scheduler *sched) {
    for (oxphp_request_fiber *fiber = sched->fibers_head; fiber; fiber = fiber->next) {
        oxphp_fiber_free_regional(fiber);
    }
}

/* Defined with the rest of the session bookkeeping below. */
static bool oxphp_session_state_present(void);

/* Whether a deadline that ran out stands against the request: the timeout bit
 * the engine's timer raises ahead of the fatal, unless the application caught
 * that fatal as an exception and no deadline has run out since. */
static bool oxphp_deadline_ran_out(const oxphp_request_fiber *fiber) {
    return (PG(connection_status) & PHP_CONNECTION_TIMEOUT) && !fiber->timeout_caught;
}

/* File a request as one that came apart in a window past the handler's, from
 * `source`. A deadline that ran out there is a cancellation, which the engine
 * takes past the interrupt handler, so only the bit says so. `came_apart` is
 * whether the request had already failed before the window: the bit stands for
 * the rest of the request once raised, and read alone it would file a request
 * whose handler fataled and whose later code outlived the deadline as a
 * cancellation, wiping the failure; and the first source named stays. */
static void oxphp_file_failure(oxphp_request_fiber *fiber, bool came_apart, const char *source) {
    if (!came_apart && oxphp_deadline_ran_out(fiber)) {
        fiber->cancelled = true;
    }
    fiber->handler_failed = true;
    if (!came_apart) {
        fiber->failure_source = source;
    }
}

/* The same for a bailout read off CG(unclean_shutdown) once a window that PHP
 * runs under a catch of its own has returned. That flag stays up past whatever
 * raised it, and a fatal that a callback turned into an exception and handed to
 * the application raised it too, however long before; filed alone it would be
 * a request coming apart in a window that did nothing. A deadline that ran out
 * still makes it a cancellation. */
static void oxphp_file_window_bailout(oxphp_request_fiber *fiber, bool came_apart,
                                      const char *source) {
    const bool fault_only = fiber->fault_converted && !fiber->fatal_reported;
    fiber->fault_converted = false;
    if (!fault_only) {
        oxphp_file_failure(fiber, came_apart, source);
    } else if (!came_apart && oxphp_deadline_ran_out(fiber)) {
        fiber->cancelled = true;
    }
}

/* Give back what a bailout in a window past the handler's own abandoned, and
 * read the write path's claim: a stream whose client left is ended by a warning
 * or an echo the window produces, which is the client leaving and not the
 * handler failing — filed as the claim above the final flush files it. The
 * claim is read after the recovery, as that one is: giving the frames back runs
 * destructors, and a fatal one of them raises stands against the claim.
 *
 * CG(unclean_shutdown) is raised again because the window may have lowered it
 * on its way out, and the recovery gives the abandoned frames back the safe way
 * only while it is up.
 *
 * discard_pending: drop the exception standing on the way in too, for the
 * window that was reporting it. */
static void oxphp_recover_late(oxphp_request_fiber *fiber,
                               const oxphp_vm_stack_mark *mark,
                               bool discard_pending) {
    CG(unclean_shutdown) = 1;
    oxphp_recover(mark, discard_pending);
    if (fiber->cancel_bailout_pending) {
        fiber->cancel_bailout_pending = false;
        if (!fiber->fatal_reported) {
            fiber->cancelled = true;
        }
    }
}

/* File a bailout from a window past the handler's own that runs user code on
 * the loop's frame — a save handler as the session is written, a destructor an
 * ini handler drops as the request's ini is put back — and give back what it
 * abandoned. One place, so the windows cannot file the same ending differently.
 * Filed as the shutdown windows file theirs: a fatal there is the request
 * coming apart, and one that does it every time is what the breaker is for; a
 * deadline that ran out is a cancellation. */
static void oxphp_file_late_bailout_ex(oxphp_request_fiber *fiber,
                                       const oxphp_vm_stack_mark *mark,
                                       const char *source,
                                       bool discard_pending) {
    oxphp_file_failure(fiber, fiber->handler_failed, source);
    oxphp_recover_late(fiber, mark, discard_pending);
}

static void oxphp_file_late_bailout(oxphp_request_fiber *fiber,
                                    const oxphp_vm_stack_mark *mark,
                                    const char *source) {
    oxphp_file_late_bailout_ex(fiber, mark, source, false);
}

/* File an out-of-memory error one of those windows ran into. None of them sees
 * it: the engine reports it under a catch of its own and puts the frame back, and
 * the mark it leaves makes the engine refuse every call into user code until
 * something recovers from it.
 * SYNC: php-src/Zend/zend_alloc.c zend_handle_delayed_oom();
 *       php-src/Zend/zend_execute_API.c zend_call_function() */
static void oxphp_file_late_oom(oxphp_request_fiber *fiber, const oxphp_vm_stack_mark *mark) {
    if (oxphp_late_oom_reported()) {
        oxphp_file_late_bailout(fiber, mark, "out-of-memory error after the handler");
    }
}

/* File a fatal that PHP caught itself in one of those windows: session_destroy()
 * in a destructor, say. Nothing but the flag tells of it, and left up it is taken
 * for a fatal of the next request to end. Read as the shutdown windows read it.
 * Running out of memory raises the flag too, and is filed by
 * oxphp_file_late_oom(). */
static void oxphp_file_late_swallowed(oxphp_request_fiber *fiber, const oxphp_vm_stack_mark *mark) {
    if (UNEXPECTED(CG(unclean_shutdown)) && !oxphp_late_oom_reported()) {
        oxphp_drop_swallowed_bailout_frame();
        oxphp_file_window_bailout(fiber, fiber->handler_failed,
                                  "bailout PHP caught as the request ended");
        oxphp_recover_late(fiber, mark, false);
    }
}

/* Report an exception left standing once the handler has returned — by a
 * shutdown function, or by a save handler as the session is written — the way
 * the loop's shutdown window explains below, and mark the request as one that
 * threw. */
static void oxphp_report_late_exception(oxphp_request_fiber *fiber,
                                        const oxphp_vm_stack_mark *mark) {
    if (!EG(exception)) {
        return;
    }
    if (!zend_is_unwind_exit(EG(exception)) && !zend_is_graceful_exit(EG(exception))) {
        fiber->handler_threw = true;
    }
    fiber->late_exception_class = EG(exception)->ce;
    /* The drop inside the guard as well: what the report leaves standing has a
     * destructor to run, and a fatal there is one more bailout in the window.
     * The report runs __toString(), user code, and a fatal in it is the request
     * coming apart as in any other late window: filed, or it would read as the
     * neutral throw above and leave the breaker's count where it was. */
    zend_try {
        zend_exception_error(EG(exception), E_ERROR);
        oxphp_discard_pending_exception();
    } zend_catch {
        oxphp_file_late_bailout_ex(fiber, mark, "bailout reporting an uncaught exception", true);
    } zend_end_try();
    fiber->late_exception_class = NULL;
}

/* Defined with the scheduler's finalize, which drops them too. */
static void oxphp_end_request_superglobals(void);
/* Defined with the per-request superglobal rebuild. */
static void oxphp_latch_request_autoglobal(void);
static zend_auto_global *oxphp_request_autoglobal(void);
static void oxphp_request_autoglobal_resume(bool armed);

static void oxphp_release_request_promises(oxphp_request_fiber *fiber) {
    oxphp_bridge_cleanup_promises_for_fiber(fiber->fiber_id);
}

static void oxphp_release_request_superglobals(oxphp_request_fiber *fiber) {
    (void) fiber;
    oxphp_end_request_superglobals();
}

/* Off the list onto the fiber first, so that what a bailout in one entry's
 * destructor leaves is still on the fiber for the caller to hand back. */
static void oxphp_release_request_tick_functions(oxphp_request_fiber *fiber) {
    oxphp_tick_functions_take(&fiber->php_state.tick_functions);
    oxphp_tick_functions_drop(&fiber->php_state.tick_functions);
}

/* A step of a request's end that lets go of what the request left behind — the
 * closures of the async tasks it dispatched, what its superglobals hold — and
 * runs userland only through the destructors that lets run. In the request's
 * fiber, before its response is sent: what they throw or fatal is the
 * request's, filed and reported as a save handler's is, as it is under FPM,
 * where the engine runs every destructor still due inside the request's
 * shutdown. Later than there: the engine calls the destructor of every live
 * object before the final flush, and frees the superglobals only after the
 * session write, which can read them; a worker cannot call the destructors of
 * objects other requests hold, so these run as the superglobals are freed.
 *
 * Parking is blocked for the step, as for the session write: half of it done,
 * the request is neither live nor ended, and a park would leave it so for
 * whatever the worker ran meanwhile. Outside the zend_try, so a bailout cannot
 * leave it blocked.
 *
 * An out-of-memory error is filed on the way in and on the way out: one the
 * session write or the step before ran into would otherwise have the engine
 * refuse every call into user code this step makes — a stream filter's
 * onClose(), a stream wrapper's stream_close(), a destructor the report did not
 * flag — and one this step ran into, the step after it.
 * SYNC: php-src/main/main.c php_request_shutdown() steps 2 and 8 */
static void oxphp_fiber_late_release(oxphp_request_fiber *fiber,
                                     const oxphp_vm_stack_mark *mark,
                                     void (*release)(oxphp_request_fiber *),
                                     const char *source) {
    oxphp_file_late_oom(fiber, mark);
    volatile bool bailed = false;
    oxphp_park_blocked++;
    zend_try {
        release(fiber);
    } zend_catch {
        bailed = true;
    } zend_end_try();
    oxphp_park_blocked--;
    if (bailed) {
        oxphp_file_late_bailout(fiber, mark, source);
    }
    oxphp_file_late_swallowed(fiber, mark);
    oxphp_report_late_exception(fiber, mark);
    oxphp_file_late_oom(fiber, mark);
}

/* What a request or task leaves on the fiber it ran on about how it ended, and
 * whether the server ended it. A fiber is reused, from the free list or by its
 * own loop, and the next request or task it runs must start with none of it. */
static void oxphp_fiber_reset_outcome(oxphp_request_fiber *fiber)
{
    fiber->completed = false;
    fiber->handler_failed = false;
    fiber->failure_source = NULL;
    fiber->fatal_reported = false;
    fiber->fault_converted = false;
    fiber->timeout_caught = false;
    fiber->cancel_bailout_pending = false;
    fiber->handler_threw = false;
    fiber->cancelled = false;
    fiber->cancel_delivered = OXPHP_UNWOUND_NONE;
    fiber->drain_kill = false;
}

/* End the output buffers a request opened, which are those above `level`, and send its
 * headers; or all that are left of a task's. Returns whether that bailed out, which
 * it recovers from but leaves for the caller to file. */
static bool oxphp_fiber_end_output(const oxphp_request_fiber *fiber, int level, oxphp_vm_stack_mark *mark) {
    volatile bool ended;
    volatile bool bailed = false;
    volatile int bailed_at = level;
    do {
        ended = true;
        zend_try {
            if (fiber->task_mode) {
                php_output_end_all();
            } else {
                /* Every layer, as php_request_shutdown() ends them with
                 * php_output_end_all(), whose forced pop has no counterpart that
                 * stops at a level: php_output_end() refuses a handler that is
                 * not removable, so each is made removable first. A zlib
                 * handler that has started compressing is not (it locks
                 * itself), nor is a buffer opened without the flag; left on the
                 * stack, either keeps the rest of its request's output.
                 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 main/output.c
                 * php_output_stack_pop(), php_output_end_all() */
                while (php_output_get_level() > level && OG(active) != NULL) {
                    OG(active)->flags |= PHP_OUTPUT_HANDLER_REMOVABLE;
                    php_output_end();
                }
                sapi_send_headers();
            }
        } zend_catch {
            bailed = true;
            oxphp_recover_from_bailout(mark);
            /* The layers below are still to be ended, and left standing they
             * would take the output of what runs next. The recovery disabled
             * the handler that bailed out, so the next turn pops it without
             * running it. A second bailout at one level ends the loop, as one
             * ends php_output_end_all() in php_request_shutdown(). */
            if (php_output_get_level() > level && php_output_get_level() != bailed_at) {
                bailed_at = php_output_get_level();
                ended = false;
            }
        } zend_end_try();
    } while (!ended);
    /* One that PHP caught itself in there is recovered from as one that
     * reached the catch above is, and filed as that one is. */
    if (UNEXPECTED(CG(unclean_shutdown))) {
        bailed = true;
        oxphp_drop_swallowed_bailout_frame();
        oxphp_recover_from_bailout(mark);
    }
    return bailed;
}

/* The loop every fiber runs, as the body of the fabricated callable the engine
 * starts it with. Its C stack is allocated once by zend_fiber_start and reused
 * for every request or task assigned to this fiber: after each one the loop
 * parks back to the scheduler, which resumes it for the next without
 * mmap/munmap.
 *
 * The frame this runs in never returns while the fiber is alive, which is why
 * the fiber pointer can live in it — no back-pointer on the context is needed.
 *
 * If the handler suspends mid-request (oxphp_sleep/oxphp_async_await), the
 * scheduler creates additional fibers for concurrent requests. */
static ZEND_NAMED_FUNCTION(oxphp_fiber_loop_handler) {
    (void)execute_data;
    (void)return_value;

    /* Consume the one-shot handoff: zend_fiber_start entered this fiber
     * synchronously, so the pointer set immediately before it is still ours. */
    oxphp_request_fiber *fiber = oxphp_fiber_starting;
    oxphp_fiber_starting = NULL;
    ZEND_ASSERT(fiber != NULL);
    EG(fiber_stack_size) = oxphp_fiber_stack_size_live;

    /* Record this fiber's C-stack bounds ONCE (the C stack is reused). Under
     * ZEND_CHECK_STACK_LIMIT, zend_fiber_execute has just set them for the
     * stack zend_fiber_start allocated for this fiber, with the limit
     * zend.reserved_stack_size above its bottom: internal code keeps using
     * the stack after the last check, and that reserve is what keeps it off
     * the guard page. In a build without ZEND_CHECK_STACK_LIMIT nothing in
     * the engine reads either field. */
    fiber->saved_stack_base = EG(stack_base);
    fiber->saved_stack_limit = EG(stack_limit);

    /* ── Request/task processing loop ───────────────────── */
    for (;;) {
        oxphp_current_fiber = fiber;

        /* No VM stack management here. zend_fiber_execute built this fiber's VM
         * stack before calling us and pointed zf->stack_bottom into it, and
         * every zend_fiber_resume writes through that pointer — so destroying
         * the stack per request would hand the engine freed memory on the next
         * resume. One stack now lives as long as the fiber does. */

        /* Start each request or task uncoupled from any trace recording left in
         * flight by the previous one on this fiber. zend_fiber_execute does this
         * once on entry; the loop needs it per iteration. */
        EG(jit_trace_num) = 0;

        /* With nothing of anyone else's in the travelling directives. A resume
         * sweeps on its way in (see oxphp_fiber_unpark_ini()); a fiber's first
         * request is not entered through one. Not for a task: the task
         * scheduler parks no ini, so what stands on a task thread belongs to
         * the tasks suspended on it, and sweeping would take a suspended
         * task's settings from under it. */
        if (!fiber->task_mode) {
            oxphp_ini_sweep();
        }

        /* And at the reporting level the directive gives, rather than the one
         * the previous request on this fiber left. The engine carries the live
         * level with each fiber across a switch, so a fiber that parks at the
         * end of one request and is resumed for the next comes back at whatever
         * error_reporting() last set on it. zend_fiber_execute seeds it from the
         * directive once on entry, for the same reason; this repeats that. */
        {
#if PHP_VERSION_ID >= 80600
            /* Never unset: oxphp_bridge_server_ini_defaults() gives the
             * directive a value, because PHP's own fiber start has no E_ALL
             * fallback either (8.6.1). */
            zend_long error_reporting = zend_ini_long_literal("error_reporting");
#else
            zend_long error_reporting = INI_INT("error_reporting");
            if (!error_reporting && !INI_STR("error_reporting")) {
                error_reporting = E_ALL;
            }
#endif
            EG(error_reporting) = (int) error_reporting;
        }

        /* With no serialize(), unserialize() or sort call counted on this
         * stack, and no class name in the autoload table: what the previous
         * request or task on this fiber called has returned, or ended in a
         * fatal and been put back to the mark below by the recovery, and every
         * request or task still suspended has taken its names with it. After
         * the ini sweep, whose handlers can run destructors and which swallows
         * a bailout out of them. */
        oxphp_call_cells_reset();
        HashTable *autoloading = oxphp_in_autoload();
        if (autoloading != NULL) {
            zend_hash_clean(autoloading);
        }

        /* Where the VM stack stands before this iteration runs any PHP. A
         * normal return unwinds to here by itself, but a bailout does not: it
         * longjmps out of the interrupted frame with EG(vm_stack_top) and
         * EG(current_execute_data) still pointing into it, and this loop —
         * unlike zend_fiber_execute, which lets the fiber die — carries that
         * state into the next request on this fiber. Left alone it costs the
         * abandoned frames and their zvals for the life of the worker, and
         * chains the next request's frames onto a dead one, which is what a
         * backtrace or an exception trace would then walk. The zend_catch arms
         * below rewind to this snapshot. */
        oxphp_vm_stack_mark mark;
        oxphp_vm_stack_save(&mark);
        /* So a recovery to this mark leaves the next request or task no call
         * counted open, which is what lets the arms below go without a reset
         * of their own. */
        ZEND_ASSERT(oxphp_call_cells_slot < 0 || !oxphp_call_cells_open(PG(in_user_include)));
        ZEND_ASSERT(oxphp_in_autoload_count() == 0);
        /* Nothing recorded by an earlier iteration may be walked as if it
         * belonged to this one. */
        oxphp_bailout_frame.context = NULL;
        oxphp_bailout_frame.frame = NULL;

        /* Where the output buffer stack stands before this request opens any
         * of its own — what the end of the request ends down to. */
        int ob_level = php_output_get_level();

        if (fiber->task_mode) {
            /* An oxphp_async() task: run the per-task closure that spawn
             * reconstructed into task_fci/task_fcc, capture its result where the
             * driver can drain it, and park. The fiber stays in the active list
             * until the driver has drained it and released it. */
            ZVAL_UNDEF(&fiber->task_retval);

            zend_try {
                fiber->task_fci.retval = &fiber->task_retval;
                fiber->task_fci.param_count = fiber->task_argc;
                fiber->task_fci.params = fiber->task_args;
                zend_result called = zend_call_function(&fiber->task_fci, &fiber->task_fcc);
                /* A task that ran out of memory is a fatal, as in the request
                 * branch below: the exception it was unwound with is the one
                 * exit() raises, and taken as the task's outcome it would hand
                 * the awaiter an exit instead. */
                if (oxphp_engine_reported_oom()) {
                    zend_bailout();
                }
                if (called != SUCCESS) {
                    fiber->task_exc_class = oxphp_task_exc_class_or_fallback(strdup("RuntimeException"));
                    fiber->task_exc_message = strdup("Failed to call async closure");
                } else if (EG(exception)) {
                    /* A graceful exit is the scheduler ending this fiber, not
                     * an outcome of the task, so it is not taken as a result:
                     * a destroyed fiber is resumed with one so it unwinds, and
                     * so is a task that kept retrying Fiber::suspend(), whose
                     * outcome is already set: recorded by
                     * oxphp_fiber_end_after_refusals(), or the value the
                     * closure returned before what it left behind retried.
                     * It is left pending until the late report below, which
                     * consumes it without logging anything; the park after
                     * that returns at once for a destroyed fiber and parks the
                     * other as usual. exit()/die() raises UnwindExit instead,
                     * which IS the task's outcome and is captured like any
                     * other. */
                    if (!zend_is_graceful_exit(EG(exception))) {
                        task_capture_exception(fiber);
                    }
                }
            } zend_catch {
                oxphp_fiber_forget_io_names(fiber);
                task_capture_fatal(fiber);
                oxphp_recover_from_bailout(&mark);
            } zend_end_try();

            /* Whatever the task registered with register_shutdown_function()
             * ends with the task, the way a request's registrations end with the
             * request below. The registry is one per thread, and the thread a
             * task runs on opens a single request for its whole life and closes
             * it only when the process stops — so a registration left standing
             * here stays for as long as that thread lives, holding the closure
             * and everything the closure captured, and every task's would then
             * run together at the end, at a point where there is no task left to
             * run them for.
             *
             * Freed rather than called: a task has no response for a shutdown
             * function to write into and no caller for one to throw at, so what
             * registering one from a task should mean is a question this does
             * not answer. It only keeps the registry from being somewhere things
             * accumulate.
             *
             * Destroying the entries runs the destructors of what they held, and
             * a destructor can fatal; the free swallows that bailout of its own,
             * so the flag is asked after it, as at the end of a request. */
            php_free_shutdown_functions();
            if (CG(unclean_shutdown)) {
                oxphp_drop_swallowed_bailout_frame();
                oxphp_recover_from_bailout(&mark);
            }

            /* An exception out of one of those destructors stays pending, as the
             * loop's frame is no user code: reported first, since PHP calls no
             * output handler while one is. */
            oxphp_report_late_exception(fiber, &mark);

            /* The output buffers it left open end with it, as a request's do. What
             * comes out of them has no client, as anything a task writes. */
            oxphp_fiber_end_output(fiber, 0, &mark);

#if PHP_VERSION_ID >= 80500
            /* And the backtrace of a fatal the task raised, with everything its
             * frames were given: the thread runs other tasks after this one and
             * shuts no request down between them, so short of the next error
             * raised there nothing lets go of it while they keep the thread
             * busy. Guarded as the free above is, for the same reason — what it
             * frees can have a destructor left to run. */
            if (!Z_ISUNDEF(EG(last_fatal_error_backtrace))) {
                zend_try {
                    oxphp_fatal_backtrace_release();
                } zend_end_try();
                if (CG(unclean_shutdown)) {
                    oxphp_drop_swallowed_bailout_frame();
                    oxphp_recover_from_bailout(&mark);
                }
            }
#endif

            /* An output handler, or a destructor run by what was let go of since,
             * can leave an exception standing as well. Nothing catches
             * it on the way — the loop's frame is no user code, so the engine
             * leaves it pending rather than rethrowing it — and the scheduler
             * drops whatever a parking fiber hands it, so unless it is reported
             * here it is gone without a line in the log. Reported as the request
             * branch reports one its shutdown window leaves; the flag that raises
             * is a request's, and nothing reads it on a task. What the task
             * itself returned or threw was taken above and stays its outcome. */
            oxphp_report_late_exception(fiber, &mark);

            /* The task is over: release the socket streams it claimed, so a
             * sibling task waiting for one of them can go on. Same point, and
             * the same reasoning, as the release the request branch below does
             * at its own end. */
            oxphp_claim_release_fiber(fiber);

            /* Running out of memory in the report just above — in the
             * __toString() it calls on the exception — is swallowed by the
             * engine with its bailout, and nothing after the report looks for
             * it; the C code of that report can also run out with no point
             * after it that reports the error. Either is the task's own and
             * goes no further: left on the thread, the next task's call into
             * its closure would be refused for it. What the task returned stays
             * its outcome. */
            if (oxphp_late_oom_reported()) {
                oxphp_recover_from_bailout(&mark);
            }

            /* And memory_limit put back in force if an error reported past it
             * took it out — that one included — as the request branch below does
             * at its own end, for the tasks that run before this one is released.
             * Whether the thread is replaced where it cannot be is decided at the
             * release (oxphp_async_sched_release()): the closure and its static
             * variables, which can hold what took the task past the limit, go
             * only there. */
            oxphp_fiber_heap_back_under_limit();

            /* The environment variables it set with putenv(), the file mode mask, the
             * locale, the mbstring settings and the time zone it set end with it,
             * past the last point above that runs user code for it, and before its
             * awaiter is woken. */
            oxphp_fiber_end_request_putenv(fiber);
            oxphp_umask_end();
            oxphp_regional_to_floor();

            oxphp_current_fiber = NULL;
            fiber->completed = true;

            if (oxphp_fiber_park(fiber) != 0) {
                /* Torn down rather than handed another task — return and let
                 * the engine unwind. */
                return;
            }

            /* ── HANDED THE NEXT TASK ────────────────────────
             * spawn has reconstructed a fresh closure into task_fci/task_fcc,
             * set task_args/argc, and cleared `completed` before resuming. */
            continue;
        }

        /* Call the PHP handler with zend_try protection */
        zval retval;
        ZVAL_UNDEF(&retval);

        /* Whether the input build below is still holding fiber switching down.
         * volatile because the zend_catch arm reads it after a longjmp. */
        volatile bool input_switch_blocked = false;

        zend_try {
            /* Build this request's input here, inside the request, rather than
             * in the per-request prep that runs on the worker's own stack.
             *
             * Reading the body runs PHP: post_max_size, max_input_vars,
             * max_file_uploads and every upload error are php_error_docref()
             * calls, and an application with a set_error_handler installed —
             * which in worker mode outlives the request that installed it, since
             * nothing here runs the shutdown that would drop it — has that
             * handler called from wherever the read happens. On the worker's
             * stack that means userland running outside any request: with no
             * user frame beneath it, with the previous request's superglobals
             * still bound, with an exception it throws left pending where the
             * handler call below returns on sight of it and answers nothing, and
             * with a fatal longjmping past the scheduler teardown, taking every
             * request parked on this worker with it. In here it is an ordinary
             * part of the request: the arms below own the fatal, the branch
             * below owns the exception, and everything it reads is its own.
             *
             * The order is the point. The output php.ini opens goes first, as
             * php_request_startup() opens it before php_hash_environment(); a
             * warning about the handler output_handler names therefore reaches
             * an error handler before this request's $_SERVER is in place, as a
             * warning from building $_GET or $_COOKIE does. Then the SAPI post
             * state of whoever ran last, so that nothing of theirs is still
             * registered when the auto-globals fire; then the context — $_SERVER
             * above all, which is what a Sentry-style handler reports the
             * request by; then zlib's request startup, which reads the client's
             * Accept-Encoding from it; then the body and the arrays it produces.
             *
             * Switching is held down for the length of it, because the userland
             * this runs is the one thing here that could ask to park. Some of
             * what the parse works through is one slot per worker thread and is
             * NOT part of what a fiber takes with it when it suspends:
             * SG(request_info).post_entry and content_type_dup, which
             * sapi_read_post_data() sets and sapi_handle_post() reads back after
             * the reader has returned, and PG(rfc1867_protected_variables),
             * which rfc1867_post_handler initialises on the way in and destroys
             * on the way out. A request parked between those two points would
             * come back to a sibling's entry, to a content type the sibling had
             * already freed, and — for two multipart bodies at once — to a
             * protected-variables table the sibling had destroyed, which is a
             * read and then a write into freed memory and a second destroy after
             * it. Blocked switching is what the worker's own stack used to give
             * this code for free; the suspend points answer it by taking their
             * blocking path, and a userland Fiber::suspend() by throwing, which
             * is the same answer the engine gives inside a tick handler. */
            zend_fiber_switch_block();
            input_switch_blocked = true;

            /* First, so that a warning the input build below displays is
             * buffered with the rest of the request's output. In the blocked
             * window, since opening it can run userland: a handler php.ini names
             * that PHP cannot call is a warning, and a method's name can
             * autoload. */
            oxphp_fiber_start_request_output();
            oxphp_reset_request_post_state();
            oxphp_reset_request_context_globals();
            oxphp_fiber_start_request_zlib();
            oxphp_reset_request_body_globals();

            input_switch_blocked = false;
            zend_fiber_switch_unblock();

            fiber->fci->retval = &retval;
            fiber->fci->param_count = 0;
            fiber->fci->params = NULL;
            if (zend_call_function(fiber->fci, fiber->fcc) == SUCCESS) {
                zval_ptr_dtor(&retval);
            }
            if (EG(exception)) {
                if (!zend_is_unwind_exit(EG(exception)) && !zend_is_graceful_exit(EG(exception))) {
                    fiber->handler_threw = true;
                    /* Normal (non-bailout) unwind of an uncaught handler
                     * exception — the worker's only path to observe it, since
                     * the fiber swallows it before zend_exception_error runs.
                     * Threw rather than failed: the engine is intact, and the
                     * consecutive-error breaker must not read an application
                     * that answers 500 as a worker that has to be replaced.
                     * Capture the live object for the root span before release.
                     * (The zend_catch arm below is the zend_bailout/fatal path:
                     * fatals are already recorded by oxphp_error_cb, and calling
                     * getTraceAsString there could re-bailout — so no capture
                     * there.) */
                    oxphp_capture_unhandled(EG(exception));
                }
                /* The most reachable discard in the file, and the one whose
                 * price was measured: every request whose handler threw an
                 * exception carrying a destructor used to pay it. Releasing
                 * while the slot still named the object cost a core error, so
                 * the destructor never ran; the object did not go away either,
                 * because the refusal comes after the store has taken its own
                 * reference for the call it was about to make, so the arm below
                 * met a refcount of two and its own discard brought it only to
                 * one — exception and trace stayed allocated for the life of the
                 * worker, once per request that threw. The fatal also flagged
                 * every object alive on the worker as already destructed on its
                 * way past, so none of them ever ran a destructor again, and the
                 * arm filed an answered throw as a worker that came apart.
                 *
                 * The shutdown functions this request is about to run are what
                 * the draining in oxphp_discard_pending_exception() is for here:
                 * php_call_shutdown_functions() is the next thing on this path,
                 * and zend_call_function returns SUCCESS without calling
                 * anything while an exception is pending. */
                oxphp_discard_pending_exception();
            }
            /* Ran out of memory: the engine reported it and swallowed the
             * bailout, then unwound the code that ran out with the exception
             * exit() raises — which nothing in userland can catch, so a
             * handler that returns with the report standing is a handler it
             * ended. Raised again here, into the arm below, so the request is
             * filed as the fatal it was and the recovery runs before the
             * shutdown functions, which the engine would otherwise refuse to
             * call. Asked after the exception above has been let go of, not
             * before: letting go of an uncaught one runs its destructor and
             * those of what its trace holds, user code that can run out of
             * memory too, and nothing after this would recover from that ahead
             * of the shutdown functions. Where the handler itself ran out, all
             * there is to let go of is the exception exit() raises, which runs
             * no user code. A report left standing by user code the worker ran
             * outside any request's windows — the save handler of a session a
             * finished request let go of, say — is not this handler's, and is
             * recovered from before the thread switches into a fiber, so it
             * does not get this far. One the sweep of travelling directives at
             * the top of this loop runs into is inside the fiber, and still
             * does: this request is filed for it. An allocation past the limit
             * that C code between two slices made and left unreported is still
             * reported into whatever the thread runs next. */
            if (oxphp_engine_reported_oom()) {
                zend_bailout();
            }
        } zend_catch {
            oxphp_fiber_forget_io_names(fiber);
            fiber->handler_failed = true;
            fiber->failure_source = "bailout in the handler";
            /* max_execution_time does not come through the interrupt handler
             * that marks every other cancellation. The engine checks
             * EG(timed_out) itself, ahead of zend_interrupt_function, and calls
             * zend_timeout() — which reaches the same bailout as a fatal and is
             * indistinguishable from one here. What tells them apart is the bit
             * the engine's timer raises ahead of it, through the on_timeout
             * hook: the request that ran out of time is the one carrying
             * PHP_CONNECTION_TIMEOUT. Both dispatch paths clear
             * connection_status when a request starts and a suspended fiber
             * carries its own, so the bit belongs to this request.
             *
             * Marked here rather than left to count, because a deadline is the
             * server ending the request — and it is the shape a slow dependency
             * gives every request it touches, which is precisely what must not
             * rotate the pool.
             * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_execute_API.c
             *       zend_timeout_handler(), zend_timeout() */
            if (oxphp_deadline_ran_out(fiber)) {
                fiber->cancelled = true;
            }
            /* A fatal inside the input build jumps over the line that lifts the
             * block, and the counter is the worker's rather than the request's —
             * left up, nothing on this worker would ever park again. */
            if (input_switch_blocked) {
                zend_fiber_switch_unblock();
            }
            /* And a multipart parse it cut short leaves the table rfc1867 keeps
             * its upload names in, on a heap no request end frees; any parse it
             * cut short, a frame on the stack the jump left. */
            oxphp_multipart_parse_abandon();
            oxphp_body_parse_abandon();
            /* The exception left standing goes with the rest: not every bailout
             * caught here has been through php_error_cb — a write to a cancelled
             * request makes a bare one, with nothing flagged — so it can still
             * have a destructor to run, and the recovery is what runs one
             * safely. */
            oxphp_recover(&mark, true);
        } zend_end_try();

        /* Neither of the two ways a shutdown function can end badly reaches the
         * arm above, and each needs undoing here.
         *
         * A fatal: php_call_shutdown_functions runs them under a zend_try of its
         * own with no catch, so the bailout stops there and this loop is handed a
         * normal return with everything the fatal left in place — the abandoned
         * frames, a VM stack top inside them, EG(current_execute_data) cleared,
         * and both flags up. Carried into the next request on this fiber, the
         * cleared cursor alone is enough to cost the release walk its safety
         * check: "the chain must end on the frame the mark names" degenerates
         * into "must end on NULL", which the chain of any fiber does. The flag is
         * a reliable witness of it — nothing but zend_bailout raises it, and the
         * arm above has already lowered it for the fatal it caught. Wrapping the
         * call instead would not work: the inner zend_try catches first, and this
         * loop's would never see it.
         *
         * Undone before the free below rather than after it, because the free
         * destroys the registered entries and runs the destructors of everything
         * they were holding — a __destruct with both flags still up buffers no
         * possible root, and a generator closed there gives up its frame the
         * short way and loses the rest. That free swallows a bailout of its own
         * too, so the flag is asked after it as well.
         *
         * And the request is failed on the same witness, for the same reason the
         * repair is done at all: a request after which frames had to be released
         * by hand is a request that came apart, which is the whole of what the
         * consecutive-error breaker counts. Without this the two sites are worse
         * than blind to it — a request reaching finalize with no flag raised
         * takes the branch that reads a healthy worker and *clears* the run, so
         * an application fataling in its shutdown function on every request
         * looked like proof the worker was fine, and alternating between a fatal
         * in the handler and one here held the count at one for the life of the
         * process.
         *
         * The deadline is asked about again here, and it has to be. Every other
         * cancellation is marked before it unwinds — the interrupt handler sets
         * the flag and then ends the request — so finalize reads it ahead of the
         * failure whatever swallowed the bailout on the way. max_execution_time
         * is the one that is not: the engine takes it past the interrupt handler
         * entirely, and the arm above is what recognises it, by the same bit, for
         * the deadlines that reach the arm. One that expires in here reaches no
         * arm at all — the shutdown window is inside the engine's own guard — so
         * without this it would arrive at finalize as an unqualified failure. It
         * is the same server-ended request as any other deadline, and it is the
         * shape a slow dependency gives every request of an application that
         * defers work to the end of one; counting it would rotate the pool three
         * requests at a time for something no worker of that pool can fix.
         *
         * Only for a request that had not already come apart, though, which is
         * what `came_apart` carries down. The bit is not the mirror of the flag
         * beside it: every recovery lowers CG(unclean_shutdown), so that one
         * witnesses this window and nothing else, while the bit is raised once
         * and stands for the rest of the request. Read on its own it answers "did
         * this request's deadline expire at some point", and a request whose
         * handler fataled and whose shutdown function then outlived the remaining
         * deadline would answer yes — and be filed as a cancellation, wiping a
         * failure that had already been established correctly. The engine state
         * that failure left is not put back by whatever happened afterwards. It
         * would also be the application's own lever: register one slow shutdown
         * function and a handler that fatals on every request keeps its worker
         * forever, which is the very case the breaker exists for. */
        bool came_apart = fiber->handler_failed;
        php_call_shutdown_functions();
        if (CG(unclean_shutdown)) {
            oxphp_file_window_bailout(fiber, came_apart, "bailout in a shutdown function");
            oxphp_drop_swallowed_bailout_frame();
            oxphp_recover_from_bailout(&mark);
        }
        came_apart = fiber->handler_failed;
        php_free_shutdown_functions();
        if (CG(unclean_shutdown)) {
            oxphp_file_window_bailout(fiber, came_apart, "bailout freeing the shutdown functions");
            oxphp_drop_swallowed_bailout_frame();
            oxphp_recover_from_bailout(&mark);
        }

        /* An exception: with no bailout there is no flag, and nothing reports it
         * either. Every other SAPI calls the shutdown functions from
         * php_request_shutdown, with no frame on the stack — so the tail of
         * zend_call_function finds EG(current_execute_data) NULL and hands the
         * exception to zend_throw_exception_internal, which is what turns it into
         * the "Uncaught ..." fatal a shutdown function's exception is everywhere
         * else. A worker calls them from inside this frame, which is neither NULL
         * nor user code, so neither branch of that tail runs: the exception is
         * not reported, not rethrown, and simply stays in EG(exception) until
         * this fiber parks and the backstop in oxphp_fiber_enter drops it. So it
         * costs the next request nothing — and the request that raised it answers
         * the 200 of a request that did nothing wrong, with no fatal, no log
         * line, and nothing in its body. The error is not mishandled anywhere; it
         * disappears.
         *
         * Reported the way that tail reports it, minus the user exception
         * handler: that slot is thread-wide and outlives the request that
         * installed it, so calling it here would run one request's handler for
         * another request's exception. zend_exception_error consumes what it
         * reports and asks for no bailout, but it does call __toString on the
         * exception, which is user code and can fatal — hence the arm.
         *
         * Marked as a throw for the same reason the handler's own is, and it has
         * to be marked here rather than left to the flags above: the report goes
         * out with E_DONT_BAIL, so nothing raises CG(unclean_shutdown) and this
         * request would otherwise reach the breaker with nothing said about it at
         * all — which is the branch that reads a healthy worker and clears the
         * run. Neutral is the documented answer for an uncaught exception, and
         * neutral has two halves: three of these must not retire a worker, and
         * one between two fatals must not wipe their count either. Unwind and
         * graceful exit are excluded, as they are in the handler: exit() from a
         * shutdown function lands here too and is a request that finished. */
        oxphp_report_late_exception(fiber, &mark);

        /* Everything the request itself had to do is done, so a cancellation
         * the write path claimed up to here ended a request that still had work
         * left — file it. Past this line the same claim means something else,
         * which is the whole reason the write path raises a claim instead of
         * writing the verdict: what is left below is the loop's own flush, and a
         * response nobody is there to read does not make the request that
         * produced it a failure. Cleared after that flush, so the claim can
         * never outlive the window it belongs to.
         *
         * One place for all of it because every way this request could have come
         * apart — the handler's catch, either shutdown-function window, the
         * display of an uncaught exception — passes through here on its way
         * down, and none of them reads the verdict before this point.
         *
         * Which is also what makes the second half of the question answerable
         * here and nowhere else. The write path only ever raises the claim for a
         * request that had reported no fatal at the time, so a fatal standing now
         * is one that came after — a shutdown function that ran out of memory, or
         * redeclared, or overflowed the stack, on a request already on its way
         * out. That is a failure of this worker's engine state, and it is not
         * undone by the client having left first: the wreckage the next request
         * on this worker would inherit is the same wreckage any other fatal
         * leaves. So the claim answers for the cancellation and not for what
         * happened afterwards. The other order — a fatal first, a cancellation
         * after — is refused at the mark itself, for the same reason read the
         * other way round. */
        if (fiber->cancel_bailout_pending) {
            fiber->cancel_bailout_pending = false;
            if (!fiber->fatal_reported) {
                fiber->cancelled = true;
            }
        }

        /* Close the request the way php_request_shutdown closes one, and for
         * the same two reasons. An output buffer the request left open holds
         * its response body: ended here it reaches the client that asked for
         * it, and left open it is flushed by whatever the worker resets for
         * next — which sends one client's content to another. And a response
         * that wrote nothing still has headers to send; without this the
         * engine's own Content-Type never reaches the wire, which every other
         * SAPI does send.
         *
         * Only the layers this request opened are ended: the stack is
         * thread-wide, and anything standing on it below this mark was opened
         * for the worker rather than for this request. Both calls are no-ops for
         * a request that has already flushed. */
        came_apart = fiber->handler_failed;
        bool flush_bailed = oxphp_fiber_end_output(fiber, ob_level, &mark);
        /* The flush above is the one write of the request that is not the
         * request's: a client that left before it is a client that left after
         * being served. Drop the claim rather than file it. Any other bailout
         * there — an output callback that fatals or runs out of memory, a
         * destructor the recovery runs — is the request coming apart, as in the
         * windows above; so is a fatal after the claim, which the claim does
         * not answer for. */
        if (flush_bailed && (!fiber->cancel_bailout_pending || fiber->fatal_reported)) {
            oxphp_file_window_bailout(fiber, came_apart, "bailout in the final flush");
        }
        fiber->cancel_bailout_pending = false;

        /* An output callback or a header callback can throw in the flush, and
         * under the loop's frame the engine neither reports nor rethrows it.
         * Reported now, as the engine reports it at this step of its own
         * request shutdown, and not after the session write below: with an
         * exception pending, every call into userland returns at once without
         * running, so a user save handler would be neither written nor closed —
         * the data lost and the store's lock held until it expires.
         *
         * SYNC: php-src/Zend/zend_execute_API.c zend_call_function() */
        oxphp_report_late_exception(fiber, &mark);

        /* Give back the session the way php_request_shutdown gives it back: the
         * session module's own shutdown writes it, and only after that are the
         * ini directives put back. So the write runs under the request's
         * settings — the serialize_precision its floats are written with, the
         * socket timeouts a save handler that talks to a database or a cache
         * relies on, the error_log a failed write is reported to — and as part
         * of the request, which is where a user save handler's errors belong.
         * Before the claims are released, too, so a handler writing over a
         * connection this request holds still holds it.
         *
         * Whatever session state stands here is this request's: every
         * request's session is taken off the thread whenever its request parks
         * and put back as it resumes (see oxphp_session_after_slice()).
         *
         * The release guards each step that runs user code on its own, so a
         * fatal inside a save handler comes back here rather than past this
         * frame — but with the VM left where the fatal left it, which is the
         * state every other window in this loop recovers from. zend_bailout()
         * clears EG(current_execute_data) on its way, and nothing else here
         * does, so that is how one is told apart.
         *
         * SYNC: php-src/main/main.c php_request_shutdown() steps 5 and 9;
         *       php-src/Zend/zend.c _zend_bailout() */
        /* Except the locale: basic's shutdown puts that back before the
         * session module's writes the session, so a save handler run then runs
         * under the worker's. The mbstring settings and the time zone stay the
         * request's past the write, below, as a built-in mbstring's and date's
         * shutdowns leave them to it.
         * SYNC: php-src/ext/standard/basic_functions.c PHP_RSHUTDOWN_FUNCTION(basic) */
        oxphp_locale_enter_new();
        if (oxphp_session_state_present()) {
            zend_execute_data *frame = EG(current_execute_data);
            /* Parking blocked for the whole release, so the request gives its
             * session back in one piece before the worker runs anything else:
             * a save handler that talks to a store sleeps or reads inside its
             * write, and a release that parked there would leave the session
             * half given back for as long as it was parked. Blocked, our suspend
             * points take their blocking path. Ours only, not the engine's
             * switch block, which would make a handler's own Fiber::start()
             * throw. Guarded as a whole, not only where it runs user code: a
             * bailout from anywhere in it past the lowering would leave parking
             * blocked on this worker for good. */
            oxphp_park_blocked++;
            zend_try {
                oxphp_session_release_request_state();
            } zend_end_try();
            oxphp_park_blocked--;
            if (EG(current_execute_data) != frame) {
                oxphp_file_late_bailout(fiber, &mark, "bailout writing the session");
            }
            oxphp_file_late_swallowed(fiber, &mark);
            /* A save handler that throws leaves the exception here, where a
             * shutdown function's would be, and it is reported the same way. */
            oxphp_report_late_exception(fiber, &mark);
        }

        /* Running out of memory in a window above where the engine looks for
         * the error nowhere — the files save handler and the serializer it
         * writes are C code — leaves it not reported yet. It is reported here,
         * while the request's own settings stand, so it is displayed and logged
         * as the request set display_errors, log_errors and error_log; and
         * ahead of the release of a fatal's backtrace and of the check of
         * memory_limit below, which let go of what reporting an error past the
         * limit leaves on the thread. The exception its report leaves pending,
         * the one exit() raises, has nothing to log and is dropped at once, so
         * no step below runs with it standing. The request is filed for the
         * error as the first release below begins (see
         * oxphp_fiber_late_release()). */
        if (oxphp_report_pending_oom()) {
            oxphp_discard_pending_exception();
        }

        /* What the request leaves for its end to let go of. The closure of a
         * task that has not started goes now, and with it what the closure
         * captured; a task already running is cancelled, and its closure is
         * released by the tick once it has stopped. Then the superglobals, after
         * the session write, which reads them, and before the ini directives are
         * put back. Nothing after this point reads them for the request: not the
         * claims' release, and not the response, which is sent from what the
         * request wrote. */
        oxphp_fiber_late_release(fiber, &mark, oxphp_release_request_promises,
                                 "bailout releasing the request's async tasks");
        oxphp_fiber_late_release(fiber, &mark, oxphp_release_request_superglobals,
                                 "bailout releasing the request's superglobals");
        /* And the declare(ticks) functions it registered, where the engine's
         * request shutdown destroys the list (RSHUTDOWN(basic)). Called until
         * then on its ticks, the session write's included, which the engine
         * runs after php_deactivate_ticks(), as on 8.4 it runs the shutdown
         * functions and the destructors too (php_request_shutdown(),
         * 8.4.29 / 8.5.14 / 8.6.1 main/main.c). What a bailout left on the
         * fiber goes back on the thread, which lets go of it as nobody's before
         * the next request. */
        oxphp_fiber_late_release(fiber, &mark, oxphp_release_request_tick_functions,
                                 "bailout releasing the request's tick functions");
        oxphp_tick_functions_put(&fiber->php_state.tick_functions);
        oxphp_fiber_late_release(fiber, &mark, oxphp_error_handler_calls_release,
                                 "bailout releasing the request's error handler calls");

#if PHP_VERSION_ID >= 80500
        /* Let go of the backtrace of this request's last fatal where the engine
         * lets go of it in any other SAPI: as the executor is shut down, after
         * the shutdown functions, the final flush and the session write — all
         * of which can still read it through error_get_last() — and before the
         * ini directives are put back. Left standing it keeps everything the
         * fatal's frames were given alive until another request starts or
         * resumes on this thread, and the serve loop's check of heap growth,
         * made once no request is in flight, comes before either and counts it
         * as growth.
         *
         * That can drop the last reference to an object whose destructor has
         * not run — a fatal a user error handler took over flags nothing, and
         * neither does one displayed on a request already cancelled, whose
         * display write bails out before the flag is set — so the release is
         * guarded and filed as the session write is, and an exception the
         * destructor throws is reported the same way. Parking is not blocked:
         * the backtrace is off the thread before any of it is freed, so a
         * destructor that suspends leaves nothing of it for the request served
         * in the window. Before the claims are released, for the reason the
         * session write is.
         *
         * SYNC: php-src/main/main.c php_request_shutdown() step 9;
         *       php-src/Zend/zend_execute_API.c zend_shutdown_executor_values() */
        if (!Z_ISUNDEF(EG(last_fatal_error_backtrace))) {
            volatile bool bailed = false;
            zend_try {
                oxphp_fatal_backtrace_release();
            } zend_catch {
                bailed = true;
            } zend_end_try();
            if (bailed) {
                oxphp_file_late_bailout(fiber, &mark, "bailout releasing a fatal error's backtrace");
            }
            oxphp_report_late_exception(fiber, &mark);
        }
#endif

        /* The request is over, so any socket stream this fiber claimed is free
         * for the next fiber that wants it. Here rather than in finalize because
         * this point is past every zend_try above and inside none of them: it is
         * reached on every outcome, an uncaught exception and a bailout
         * included, and it is the one place both request dispatch paths share. */
        oxphp_claim_release_fiber(fiber);

        /* And its ini changes end with it, at the point the engine ends them
         * in any other SAPI — after the shutdown functions, the final flush and
         * the session write, which all still run under the request's own
         * settings.
         *
         * Putting one back can run user code — assert.callback lets go of the
         * callback it holds, and with it the last reference to an object with a
         * destructor — so a bailout there is filed as one in a save handler
         * is — and retires the worker, for the reason given at
         * oxphp_ini_retire_after_bailout() — and an exception that destructor
         * throws is reported as a save handler's is: under the loop's frame the
         * engine neither reports nor rethrows it.
         *
         * The encodings the request set go first: see oxphp_encodings_to_floor(). */
        oxphp_encodings_to_floor();
        if (oxphp_fiber_end_request_ini(fiber)) {
            oxphp_file_late_bailout(fiber, &mark, "bailout putting back ini");
        }
        oxphp_report_late_exception(fiber, &mark);

        /* Running out of memory in a window since the releases of what the
         * request left behind, which file what comes before them — the release
         * of a fatal's backtrace, an ini handler — is filed past the last of
         * them, so the request that ran out is the one filed for it, and the
         * next one on this worker is not handed an engine that refuses to call
         * its handler. (The shutdown functions are watched by the flag the
         * bailout raises, which does see it.)
         *
         * What the C code of those steps can still leave unreported — an ini
         * handler putting a directive back, the report of an exception — is
         * reported here too, before this fiber's park would hand it to
         * whatever runs next on the thread. */
        oxphp_file_late_oom(fiber, &mark);
        oxphp_file_late_swallowed(fiber, &mark);

        /* With that backtrace gone and what the steps above can still raise
         * filed, memory_limit can be put back in force if an error reported past
         * it took it out — see oxphp_heap_past_limit. At the end of every
         * request, not once the worker has nothing in flight: each request it
         * serves in between would fail as soon as it needs a new chunk. The
         * request that failed does not park before this point while the limit
         * is out (oxphp_fiber_heap_refuses_park()), so what only it held is gone
         * by now. Where the limit still cannot be put back, something that
         * outlives the request holds the memory, and the serve loop stops taking
         * requests and retires the worker. */
        oxphp_fiber_heap_back_under_limit();

        /* And the copies of the error handler once more, past the last point
         * above that runs user code: a destructor the release of a fatal's
         * backtrace runs can call the handler, which records a copy, and a
         * bailout in the release above leaves the copies it had not reached.
         * Left on the fiber, they would outlive the request. */
        while (fiber->error_handler_calls.count > 0) {
            oxphp_fiber_late_release(fiber, &mark, oxphp_error_handler_calls_release,
                                     "bailout releasing the request's error handler calls");
        }

        /* The environment variables it set with putenv() end last, past every
         * point above that can run user code for the request. What runs later
         * — the closure of a task the request left running, released by the
         * tick once the task has stopped — runs with no request current, so a
         * putenv() there has no owner and the next request to end on this
         * worker puts it back. */
        oxphp_fiber_end_request_putenv(fiber);
        /* And the file mode mask, the locale, the mbstring settings and the time
         * zone it set, at the same point for the same reason. */
        oxphp_umask_end();
        oxphp_regional_to_floor();

        oxphp_current_fiber = NULL;

        /* Mark completed and suspend back to scheduler.
         * Scheduler will resume us for the next request (looping coroutine). */
        fiber->completed = true;

        if (oxphp_fiber_park(fiber) != 0) {
            /* Resumed with an exception pending — the fiber is being torn down,
             * not handed another request. Return and let the engine unwind. */
            return;
        }

        /* ── HANDED THE NEXT REQUEST ─────────────────────────
         * A start, not a resume: nothing was restored from php_state, and this
         * request's own prep has already run (oxphp_scheduler_start_fiber). */
        oxphp_fiber_reset_outcome(fiber);
    }
}

/* End a fiber's suspension. Every path that resumes a fiber goes through here
 * rather than assigning suspend_reason directly, because a descriptor wait has
 * bookkeeping to undo and there are four unrelated places that end one: the two
 * readiness passes, the drain sweep and the task cancellation pass. Keeping the
 * assignment in one place is what stops the fifth from being written without
 * it.
 *
 * Clearing the borrowed descriptor pointer matters: once the fiber resumes, the
 * frame that owned the array may return, and a stale pointer in a struct that
 * outlives it is the kind of thing a later reader will dereference. */
static inline void oxphp_fiber_clear_suspend(oxphp_request_fiber *fiber) {
    if (fiber->suspend_reason == OXPHP_SUSPEND_IO_WAIT) {
        /* Before the pointers are dropped: unparking reads the set to know what
         * to stop watching. */
        oxphp_io_unpark(fiber);
        fiber->suspend_data.io.fds = NULL;
        fiber->suspend_data.io.owners = NULL;
        fiber->suspend_data.io.nfds = 0;
    }
    fiber->suspend_reason = OXPHP_SUSPEND_NONE;
}

/* ─── Fiber Creation ───────────────────────────────────── */

oxphp_request_fiber *oxphp_scheduler_create_fiber(
    oxphp_fiber_scheduler *sched,
    zend_fcall_info *fci,
    zend_fcall_info_cache *fcc
) {
    /* Reused: the loop is parked inside zend_fiber_suspend, waiting to be
     * resumed, and keeps both stacks, so the struct is not cleared either. */
    oxphp_request_fiber *fiber = oxphp_fiber_take_free(sched);
    if (fiber == NULL) {
        fiber = ecalloc(1, sizeof(oxphp_request_fiber));
        oxphp_fibers_created++;
        oxphp_fiber_make_object(fiber);
    }

    fiber->fiber_id = oxphp_next_fiber_id++;
    fiber->owner_sched = sched;
    fiber->fci = fci;
    fiber->fcc = fcc;
    oxphp_fiber_clear_suspend(fiber);
    /* A change its last request made past the end of its ini — from the report
     * of a late exception, say — is that request's, not this one's. */
    oxphp_ini_changes_forget(fiber);
    oxphp_fiber_reset_outcome(fiber);
    fiber->consecutive_errors = 0;
    /* Capture this request's cancel cell here, in the one place both request
     * paths share: the Rust prep (setup_request_tls) installed it into the
     * bridge ctx immediately before this call — via worker_wait on the fast
     * path, via prepare_request on the event-loop path. Doing it at creation
     * also clears a free-list fiber's stale pointer from its previous request
     * (dangling once that request's CancellationState is dropped). Re-installed
     * into the bridge ctx on every resume — see oxphp_fiber_restore_php_state. */
    fiber->request_cancel_ptr = oxphp_bridge_get_cancel_ptr();

    /* Add to scheduler's active list */
    fiber->prev = sched->fibers_tail;
    fiber->next = NULL;
    if (sched->fibers_tail) {
        sched->fibers_tail->next = fiber;
    } else {
        sched->fibers_head = fiber;
    }
    sched->fibers_tail = fiber;
    sched->fiber_count++;

    return fiber;
}

/* ─── State Save / Restore ─────────────────────────────── */

/* The superglobals a suspended request owns, in php_state.symbol_globals order.
 * _ENV is absent on purpose — it is process state in worker mode, not request
 * state, so a resuming fiber must leave the table's entry alone. */
const struct oxphp_symbol_global_name
    oxphp_symbol_global_names[OXPHP_SYMBOL_GLOBAL_COUNT] = {
        { ZEND_STRL("_POST") },   { ZEND_STRL("_GET") },
        { ZEND_STRL("_COOKIE") }, { ZEND_STRL("_SERVER") },
        { ZEND_STRL("_FILES") },  { ZEND_STRL("_REQUEST") },
};

__thread uint32_t oxphp_park_blocked = 0;

/* ─── The input ext/filter keeps beside the superglobals ─
 *
 * filter_input(), filter_input_array() and filter_has_var() do not read $_GET, $_POST or
 * $_COOKIE but arrays of the extension's own, which the SAPI input filter adds to every
 * time the engine rebuilds one of those. PHP empties them once per worker, in the
 * extension's RSHUTDOWN: per request it is up to this file, or each request would read
 * the input of all before it. They go with the request they are of, as the superglobals
 * do.
 *
 * Its other two arrays stay unset: ENV and SERVER never go through the input filter here.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/filter/filter.c php_sapi_filter(),
 *       php_filter_get_storage() */

/* NULL without the extension, `i` counts up to OXPHP_FILTER_INPUT_COUNT. */
static zval *oxphp_filter_input(size_t i) {
#ifdef OXPHP_HAVE_FILTER
    static __thread zend_filter_globals *globals;
    static __thread bool looked_up;
    if (!looked_up) {
        looked_up = true;
        globals = oxphp_globals_of_directive(ZEND_STRL("filter.default"),
                                             offsetof(zend_filter_globals, default_filter));
    }
    if (globals != NULL) {
        zval *const input[OXPHP_FILTER_INPUT_COUNT] = {
            &globals->post_array, &globals->get_array, &globals->cookie_array,
        };
        return input[i];
    }
#endif
    return NULL;
}

/* Strings and arrays of them, which run no destructor; _nogc for the reason
 * oxphp_reset_request_context_globals() gives. */
static void oxphp_filter_input_release(void) {
    for (size_t i = 0; i < OXPHP_FILTER_INPUT_COUNT; i++) {
        zval *input = oxphp_filter_input(i);
        if (input != NULL) {
            zval_ptr_dtor_nogc(input);
            ZVAL_UNDEF(input);
        }
    }
}

static void oxphp_filter_input_park(oxphp_request_fiber *fiber) {
    for (size_t i = 0; i < OXPHP_FILTER_INPUT_COUNT; i++) {
        zval *input = oxphp_filter_input(i);
        if (input != NULL) {
            ZVAL_COPY_VALUE(&fiber->php_state.filter_input[i], input);
            ZVAL_UNDEF(input);
        }
    }
}

static void oxphp_filter_input_unpark(oxphp_request_fiber *fiber) {
    oxphp_filter_input_release();
    for (size_t i = 0; i < OXPHP_FILTER_INPUT_COUNT; i++) {
        zval *input = oxphp_filter_input(i);
        if (input != NULL) {
            ZVAL_COPY_VALUE(input, &fiber->php_state.filter_input[i]);
            ZVAL_UNDEF(&fiber->php_state.filter_input[i]);
        }
    }
}

/* ─── The URL rewriter ─────────────────────────────────── */

/* The part of a URL rewriter's state the engine starts afresh for each request:
 * everything ahead of the tag table, which url_rewriter.tags and
 * session.trans_sid_tags configure.
 * SYNC: php-src/ext/standard/url_scanner_ex.re php_url_scanner_ex_activate() */
#define OXPHP_URL_REWRITER_REQUEST_PART offsetof(url_adapt_state_ex_t, tags)

/* Free what `ctx` holds for a request and zero it, as the engine's request
 * shutdown does. Not while a rewriter's output handler can still run: the
 * handler reads what it appends without checking that it is there.
 * SYNC: php-src/ext/standard/url_scanner_ex.re PHP_RSHUTDOWN_FUNCTION(url_scanner) */
static void oxphp_url_rewriter_free(url_adapt_state_ex_t *ctx) {
    smart_str_free(&ctx->tag);
    smart_str_free(&ctx->arg);
    smart_str_free(&ctx->val);
    smart_str_free(&ctx->buf);
    smart_str_free(&ctx->result);
    smart_str_free(&ctx->form_app);
    smart_str_free(&ctx->url_app);
    smart_str_free(&ctx->attr_val);
    memset(ctx, 0, OXPHP_URL_REWRITER_REQUEST_PART);
}

/* The SID constant, or NULL until the session module has defined it. The first
 * session started on a thread defines it, and it stays for the life of the
 * worker: nothing takes an entry out of the constant table while a request
 * runs, so the module changes its value in place, and so does this file.
 * SYNC: php-src/ext/session/session.c php_session_reset_id() */
static zval *oxphp_sid(void) {
    return zend_get_constant_str("SID", sizeof("SID") - 1);
}

static void oxphp_sid_clear(void) {
    zval *sid = oxphp_sid();
    if (sid != NULL && !(Z_TYPE_P(sid) == IS_STRING && Z_STRLEN_P(sid) == 0)) {
        zval_ptr_dtor(sid);
        ZVAL_EMPTY_STRING(sid);
    }
}

/* Take what `fiber`'s request has given the URL rewriter, and the SID
 * constant's value, off the thread as the request parks. The rewriter's output
 * handler is one of the buffers the request takes with it, and what that
 * handler appends goes too. Left standing, what the request served in the
 * window adds would land on top of it — that request's own session id in this
 * one's links — and the rewriter's record that its handler is running would
 * keep that request from starting one of its own. Moved rather than copied, so
 * the thread is left as a request that never used the rewriter finds it. No
 * user code runs here. */
static void oxphp_url_rewriter_park(oxphp_request_fiber *fiber) {
    memcpy(&fiber->php_state.url_rewriter_session, &BG(url_adapt_session_ex), OXPHP_URL_REWRITER_REQUEST_PART);
    memset(&BG(url_adapt_session_ex), 0, OXPHP_URL_REWRITER_REQUEST_PART);
    memcpy(&fiber->php_state.url_rewriter_output, &BG(url_adapt_output_ex), OXPHP_URL_REWRITER_REQUEST_PART);
    memset(&BG(url_adapt_output_ex), 0, OXPHP_URL_REWRITER_REQUEST_PART);

    zval *sid = oxphp_sid();
    if (sid != NULL && !(Z_TYPE_P(sid) == IS_STRING && Z_STRLEN_P(sid) == 0)) {
        ZVAL_COPY_VALUE(&fiber->php_state.sid, sid);
        ZVAL_EMPTY_STRING(sid);
    }
}

/* The scanner's states, local to url_scanner_ex.re: the first two are outside a tag the
 * table names, the rest inside one, where the scan reads the table's entry for it.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/standard/url_scanner_ex.re (STATE_PLAIN,
 *       STATE_TAG), handle_tag(), tag_arg() */
#define OXPHP_URL_SCANNER_STATE_PLAIN 0
#define OXPHP_URL_SCANNER_STATE_TAG 1

/* A scan that parked inside a tag points into the table of tags, which is the thread's: a
 * request in the window that set url_rewriter.tags or session.trans_sid_tags built it anew
 * and freed the entry. Look the tag up again; gone from the table, the rest of it passes
 * through as it is. */
static void oxphp_url_rewriter_find_tag_again(url_adapt_state_ex_t *ctx) {
    if (ctx->state == OXPHP_URL_SCANNER_STATE_PLAIN || ctx->state == OXPHP_URL_SCANNER_STATE_TAG) {
        return;
    }
    ctx->lookup_data = ctx->tags != NULL && ctx->tag.s != NULL
                           ? zend_hash_str_find_ptr(ctx->tags, ZSTR_VAL(ctx->tag.s), ZSTR_LEN(ctx->tag.s))
                           : NULL;
    if (ctx->lookup_data == NULL) {
        ctx->state = OXPHP_URL_SCANNER_STATE_PLAIN;
    }
}

/* Put back what oxphp_url_rewriter_park() took, giving up what stands in its
 * place. That belongs to a request that has ended — one still running would
 * have taken its own — and the handlers that could read it went with the stack
 * the resume has just replaced. */
static void oxphp_url_rewriter_unpark(oxphp_request_fiber *fiber) {
    oxphp_url_rewriter_free(&BG(url_adapt_session_ex));
    memcpy(&BG(url_adapt_session_ex), &fiber->php_state.url_rewriter_session, OXPHP_URL_REWRITER_REQUEST_PART);
    memset(&fiber->php_state.url_rewriter_session, 0, OXPHP_URL_REWRITER_REQUEST_PART);
    oxphp_url_rewriter_find_tag_again(&BG(url_adapt_session_ex));
    oxphp_url_rewriter_free(&BG(url_adapt_output_ex));
    memcpy(&BG(url_adapt_output_ex), &fiber->php_state.url_rewriter_output, OXPHP_URL_REWRITER_REQUEST_PART);
    memset(&fiber->php_state.url_rewriter_output, 0, OXPHP_URL_REWRITER_REQUEST_PART);
    oxphp_url_rewriter_find_tag_again(&BG(url_adapt_output_ex));

    if (Z_ISUNDEF(fiber->php_state.sid)) {
        oxphp_sid_clear();
        return;
    }
    zval *sid = oxphp_sid();
    ZEND_ASSERT(sid != NULL);
    zval_ptr_dtor(sid);
    ZVAL_COPY_VALUE(sid, &fiber->php_state.sid);
    ZVAL_UNDEF(&fiber->php_state.sid);
}

/* What a fiber torn down while parked took of the rewriter and SID. */
static void oxphp_url_rewriter_drop(oxphp_request_fiber *fiber) {
    oxphp_url_rewriter_free(&fiber->php_state.url_rewriter_session);
    oxphp_url_rewriter_free(&fiber->php_state.url_rewriter_output);
    zval_ptr_dtor(&fiber->php_state.sid);
    ZVAL_UNDEF(&fiber->php_state.sid);
}

/* A request has ended: give back what it left the URL rewriter, as the engine's
 * request shutdown does, and empty SID, so the next request on the thread
 * starts with neither — rather than with the last session's id appended to its
 * links as soon as it adds a variable of its own, and named by SID. The
 * engine's shutdown removes SID instead; here it stays defined, empty, for the
 * life of the worker (see oxphp_sid()), so defined('SID') is true in a request
 * that has started no session.
 *
 * Unless a rewriter's output handler is still on the stack: left under a buffer
 * the end of the request gave up on after a second bailout at its level, or
 * started after it. That handler can still run, and freeing would pull what it
 * reads from under it, so the variables are emptied in place instead, as
 * output_reset_rewrite_vars() empties them, and the handler passes what it is
 * given through unchanged. The rest is freed once the handler has gone: by a
 * resume, or by oxphp_url_rewriter_reset(). Both rewriters' handlers go by one
 * name, so this cannot tell whose is left and keeps both: if only the other's
 * is, the one whose handler has gone still counts as running until then, and a
 * request taken in the meantime gets no rewriting from it.
 * SYNC: php-src/ext/standard/url_scanner_ex.re php_url_scanner_add_var_impl() */
static void oxphp_url_rewriter_release(void) {
    if (php_output_handler_started(ZEND_STRL("URL-Rewriter"))) {
        php_url_scanner_reset_session_vars();
        php_url_scanner_reset_vars();
    } else {
        oxphp_url_rewriter_free(&BG(url_adapt_session_ex));
        oxphp_url_rewriter_free(&BG(url_adapt_output_ex));
    }
    oxphp_sid_clear();
}

void oxphp_url_rewriter_reset(void) {
    oxphp_url_rewriter_free(&BG(url_adapt_session_ex));
    oxphp_url_rewriter_free(&BG(url_adapt_output_ex));
}

/* The error mode a request or task parks with, which `new PDO()`,
 * `new SplFileObject()` and the like switch to for the length of their open:
 * the user error handler skipped, a warning turned into an exception. Taken off
 * the thread at every park, so what the worker runs in the window raises its
 * errors in the normal mode, and put back on resume. Two such opens on one
 * worker need not end in the reverse of the order they began, and each restores
 * what it found on entry — so left on the thread, one that began inside the
 * other's window and ended after it would put that window's mode back for every
 * request the worker serves after. */
static void oxphp_error_mode_park(oxphp_request_fiber *fiber) {
    zend_replace_error_handling(EH_NORMAL, NULL, &fiber->php_state.error_handling);
}

static void oxphp_error_mode_unpark(oxphp_request_fiber *fiber) {
    zend_restore_error_handling(&fiber->php_state.error_handling);
}

void oxphp_fiber_save_php_state(oxphp_request_fiber *fiber) {
    /* Ahead of the output stack below, which it puts in order first. */
    oxphp_swallowed_fatal_park(fiber);

    /* Next, as the restore takes it back last: what the steps below can run, a
     * destructor an ini handler drops, must raise into no operation of this
     * request. */
    oxphp_stream_errors_park(fiber);

    /* Its cancel cell leaves with it, so nothing the worker runs before the
     * next resume — a collection, a destructor — reads this request's reason as
     * its own. The resume puts it back from request_cancel_ptr. */
    oxphp_bridge_set_cancel_ptr(NULL);

    /* ORDERING IS CRITICAL:
     * 1. Park the output buffers this request has open — before the Rust TLS
     *    below, so nothing this request wrote can reach another one's response
     * 2. Save Rust TLS (snapshots RESPONSE.output, EARLY_TX, REQUEST_DATA)
     * 3. Save PHP superglobals and SAPI headers */

    /* Step 1: take this request's output buffers with it.
     *
     * The stack is thread-wide. Left standing, an ob_start() this request has
     * open catches everything the worker echoes for the request it serves in the
     * window — one client's content written into another client's buffer, and
     * ended into a response it does not belong to. Taken along, it also comes
     * back: what this request buffered before suspending is still in it when the
     * request resumes, which is what ob_get_clean() after a suspension is
     * supposed to return.
     *
     * Nothing is flushed on the way out, which is what stood here before. For a
     * buffer, flushing means sending: the part written before the suspension
     * went to the client on its own, ahead of headers the rest of the request
     * had yet to set, out of a buffer whose whole point was that it had not been
     * sent — and through any handler the script installed, called with half of
     * what it was given to transform. The bytes stay where the request put them
     * and reach ub_write when it flushes or ends, with this fiber's Rust ctx
     * installed, since a resume restores that before returning to PHP. */
    oxphp_output_stack_park(fiber);
    /* With where its output started and its own bits of OG(flags). The other
     * bits are the thread's: PHP_OUTPUT_ACTIVATED says the stack exists at all,
     * and PHP_OUTPUT_DISABLED comes only from a HEAD boot request, a failed
     * header send or an aborted connection, none of which a worker's requests
     * reach. */
    fiber->php_state.output_start_filename = OG(output_start_filename);
    fiber->php_state.output_start_lineno = OG(output_start_lineno);
    fiber->php_state.output_flags = OG(flags) & OXPHP_OUTPUT_REQUEST_FLAGS;
    OG(output_start_filename) = NULL;
    OG(output_start_lineno) = 0;
    OG(flags) &= ~OXPHP_OUTPUT_REQUEST_FLAGS;
    /* With what the URL rewriter among them appends. */
    oxphp_url_rewriter_park(fiber);

    /* Step 1b: and its last error, for the same reason and by the same move. A
     * request that suspends holding one must find it again on resume, and must
     * not leave it where the request the worker serves in the window would read
     * it as its own. Taken rather than copied, so what stands here is empty
     * until something installs a request's own — a resume below, or the reset a
     * new request runs. */
    fiber->php_state.last_error_type = PG(last_error_type);
    fiber->php_state.last_error_lineno = PG(last_error_lineno);
    fiber->php_state.last_error_message = PG(last_error_message);
    fiber->php_state.last_error_file = PG(last_error_file);
    PG(last_error_type) = 0;
    PG(last_error_lineno) = 0;
    PG(last_error_message) = NULL;
    PG(last_error_file) = NULL;
#if PHP_VERSION_ID >= 80500
    /* With the backtrace of its last fatal, which error_get_last() reports
     * beside the message. Taken here, ahead of the ini step below: anything a
     * directive's handler raises on the way out would let go of it. */
    ZVAL_COPY_VALUE(&fiber->php_state.last_fatal_error_backtrace, &EG(last_fatal_error_backtrace));
    ZVAL_UNDEF(&EG(last_fatal_error_backtrace));
#endif
    oxphp_error_mode_park(fiber);
    oxphp_error_handler_park(fiber);

    /* Step 1c: and the shutdown functions it registered, by the same move once
     * more. The registry is thread-wide, and the end of a request runs
     * everything standing in it and then frees the lot — so a registration left
     * here is run by the request the worker serves in the window, echoing into
     * that request's response and doing that request's session write, log flush
     * or error report on behalf of one that has not finished, and is gone by the
     * time the request that registered it ends.
     *
     * Safe to take mid-run: a shutdown function may itself suspend, and the walk
     * that is calling it holds the registry it was handed rather than re-reading
     * this slot, so what it does with the entries after the resume below hands
     * this one back is unaffected. */
    fiber->php_state.shutdown_functions = BG(user_shutdown_function_names);
    BG(user_shutdown_function_names) = NULL;
    /* And its declare(ticks) functions, which the ticks of the request served
     * in the window would call. */
    oxphp_tick_functions_take(&fiber->php_state.tick_functions);

    /* Step 1f: and the header callback it registered, by the same move. */
    oxphp_header_callback_take(&fiber->php_state.header_callback);
    /* With the headers of its last http:// fetch and its strtok() string. */
    ZVAL_COPY_VALUE(&fiber->php_state.last_http_headers, &BG(last_http_headers));
    ZVAL_UNDEF(&BG(last_http_headers));
    fiber->php_state.strtok_string = BG(strtok_string);
    fiber->php_state.strtok_last = BG(strtok_last);
    fiber->php_state.strtok_len = BG(strtok_len);
    BG(strtok_string) = NULL;
    BG(strtok_last) = NULL;
    BG(strtok_len) = 0;
    /* And what zlib decided for it. */
    oxphp_fiber_park_zlib(fiber);

    /* Step 1e: and the ini directives it changed. Ahead of step 2, so that
     * anything a handler reports on the way is logged against this request. */
    oxphp_fiber_park_ini(fiber);

    /* And the directory it moved to, with the file mode mask, the locale, the
     * mbstring settings and the time zone it set. */
    oxphp_fiber_park_settings(fiber);

    /* Step 1g: and the class names whose autoloaders it is running. After the
     * last step that can run PHP for it, a handler step 1e puts back. */
    oxphp_fiber_park_autoloading(fiber);

    /* Step 1d: and the profiler observer's share of the request, by the same
     * move as the three above. Ahead of step 2 rather than after it, because
     * parking it drains the observer's ring buffer, and the span stack those
     * events belong in is the one step 2 takes away — drained afterwards they
     * would land in whichever request's stack is installed by then. */
    oxphp_bridge_profiler_park(&fiber->php_state.prof);

    /* Step 2: Save Rust TLS (RESPONSE, EARLY_TX, REQUEST_DATA, deadline) */
    oxphp_bridge_fiber_save_ctx(fiber->fiber_id);

    /* Step 3: Save superglobals.
     *
     * TRACK_VARS_ENV stays on the thread — it is the worker's, not this
     * request's; oxphp_reset_request_context_globals() has the whole of why.
     * What only this site knows is the shape of getting it wrong: taken along,
     * the request served in this window reads INPUT_ENV out of an undefined
     * slot, and a second request suspending while it is undefined saves that
     * emptiness and hands it back over the array this one restores — after
     * which no request the worker serves ever sees the environment again. */
    for (int i = 0; i < 6; i++) {
        if (i == TRACK_VARS_ENV) {
            continue;
        }
        ZVAL_COPY_VALUE(&fiber->php_state.http_globals[i], &PG(http_globals)[i]);
        /* Left at rest as between two requests, for the reason
         * oxphp_end_request_superglobals() gives: IS_UNDEF would rewrite only
         * the type word, and php_auto_globals_create_request() merges GET, POST
         * and COOKIE without asking it — so a $_REQUEST built while this request
         * is parked would be built from its arrays. */
        ZVAL_EMPTY_ARRAY(&PG(http_globals)[i]);
    }

    /* Step 3b: save what userland reads. The slots above are the engine's own
     * copies; a script reads EG(symbol_table), and the two part company the
     * moment the script writes — `$_GET['x'] = 1` finds the array shared with
     * the slot and separates it by COW, leaving the written copy in the table
     * only. Whatever wrapper the entry carries is preserved as-is: `global
     * $_GET` inside a function turns it into an IS_REFERENCE, and handing the
     * same reference back on resume keeps the aliasing the function set up.
     *
     * The entry then leaves the table, as at the end of a request: until this
     * request resumes, the worker runs PHP that is no request's — the
     * destructors of what an ended request's async task held, the cycle
     * collector's — and that must not read this request's query, cookies and
     * headers. The reference taken here is what keeps the array alive, so
     * deleting the entry runs no destructor. */
    oxphp_latch_request_autoglobal();
    fiber->php_state.request_autoglobal_armed = oxphp_request_autoglobal()->armed;
    oxphp_request_autoglobal()->armed = true;
    for (size_t i = 0; i < OXPHP_SYMBOL_GLOBAL_COUNT; i++) {
        zval_ptr_dtor(&fiber->php_state.symbol_globals[i]);
        ZVAL_UNDEF(&fiber->php_state.symbol_globals[i]);

        zval *entry = zend_hash_str_find(&EG(symbol_table),
                                         oxphp_symbol_global_names[i].name,
                                         oxphp_symbol_global_names[i].len);
        if (entry == NULL) {
            continue;
        }
        if (!Z_ISUNDEF_P(entry)) {
            ZVAL_COPY(&fiber->php_state.symbol_globals[i], entry);
        }
        zend_hash_str_del(&EG(symbol_table), oxphp_symbol_global_names[i].name,
                          oxphp_symbol_global_names[i].len);
    }

    /* Step 4: Save SAPI header state (move, not copy) */
    fiber->php_state.sapi_headers = SG(sapi_headers).headers;
    zend_llist_init(&SG(sapi_headers).headers,
                    sizeof(sapi_header_struct),
                    (void(*)(void*))sapi_free_header, 0);
    fiber->php_state.sapi_mimetype = SG(sapi_headers).mimetype;
    SG(sapi_headers).mimetype = NULL;
    fiber->php_state.send_default_content_type = SG(sapi_headers).send_default_content_type;
    SG(sapi_headers).send_default_content_type = 1;
    fiber->php_state.http_response_code = SG(sapi_headers).http_response_code;
    fiber->php_state.headers_sent = SG(headers_sent);
    fiber->php_state.connection_status = PG(connection_status);

    /* Step 4b: and the body it has read, by the same move. The stream php://input
     * reads from, and the two counters that say how much of the body has already
     * come out of the SAPI, are one set per thread — so a request left holding
     * them is a request whose body the one served in the window reads as its own,
     * and whose own body is gone by the time it resumes. What stands here after
     * the take is what a new request's init leaves anyway (see
     * oxphp_fiber_init_request_state), which is what makes the SAPI hand the next
     * request its own bytes. The stream comes with them: worker mode closes it
     * where the request ends rather than leaving it to the engine's resource
     * list, which here belongs to the worker and outlives every request on it.
     *
     * The uploaded-file hash travels for the same reason and by the same move —
     * left standing, this request's temp files are unlinked by the end of
     * whichever request the worker takes in the window, and is_uploaded_file()
     * on resume answers about that request's uploads instead of its own.
     *
     * The body's resource travels with the pointer and by the same move: it is
     * the request's claim on the stream, the reference behind it is the
     * request's to give back, and a claim left standing here would have the next
     * request answering for a body that is not its own. */
    fiber->php_state.request_body = SG(request_info).request_body;
    fiber->php_state.request_body_res = oxphp_owned_body_res;
    oxphp_installed_fiber = NULL;
    fiber->php_state.read_post_bytes = SG(read_post_bytes);
    fiber->php_state.post_read = SG(post_read);
    fiber->php_state.rfc1867_uploaded_files = SG(rfc1867_uploaded_files);
    SG(request_info).request_body = NULL;
    oxphp_owned_body_res = NULL;
    SG(read_post_bytes) = 0;
    SG(post_read) = 0;
    SG(rfc1867_uploaded_files) = NULL;

    /* The thread-local bridge ctx is still THIS fiber's request here (the
     * fiber just suspended; nothing else ran yet) — capture its per-request
     * flags before the next multiplexed request's prep wipes them, and its
     * start time before that request's own end zeroes it. */
    fiber->php_state.bridge_stream_mode = oxphp_bridge_is_streaming();
    fiber->php_state.bridge_headers_sent = oxphp_bridge_get_headers_sent();
    fiber->php_state.bridge_finished = oxphp_bridge_is_finished();
    fiber->php_state.bridge_finishing = oxphp_bridge_is_finishing();
    fiber->php_state.bridge_request_time = oxphp_bridge_get_request_time();

    /* Park any unhandled-exception capture with this fiber. A capture only
     * exists here when the handler already threw and a shutdown function is
     * suspending; taking it off the thread-active slot keeps the next request's
     * oxphp_bridge_reset_request_ctx from wiping it. NULL (the common case)
     * leaves php_state.unhandled_exc NULL. */
    fiber->php_state.unhandled_exc = oxphp_bridge_take_unhandled();

    oxphp_filter_input_park(fiber);
}

/* Installs a parked request's state over what stands on the thread, which
 * oxphp_fiber_release_what_stands() has let go of. Nothing here lets go of a
 * value that can run a destructor: such a slot is overwritten, not released.
 * The one exception is a claim on a request body, which should never be
 * standing here; see where it is given back. */
void oxphp_fiber_restore_php_state(oxphp_request_fiber *fiber) {
    /* Restore Rust TLS first (so ub_write goes to the right buffer) */
    oxphp_bridge_fiber_restore_ctx(fiber->fiber_id);

    /* Then the observer state that was taken just before it, in the order that
     * undoes the save: the span stack the restore above put back is the one the
     * counters and the open-frame mirror below are matched to, so nothing may
     * be recorded between the two. Nothing is — no PHP runs until this function
     * returns and the fiber is entered. */
    oxphp_bridge_profiler_unpark(&fiber->php_state.prof);

    /* And point the SAPI at this request's cookie string, the way a new
     * request's init does (see oxphp_fiber_init_request_state). The engine
     * holds the pointer for the length of a request, and what stands here names
     * the per-request data the restore above just replaced — freeing the string
     * it points into. The rest of SG(request_info) is re-pointed by the restore
     * itself, which owns those strings on the Rust side. */
    if (sapi_module.read_cookies) {
        SG(request_info).cookie_data = sapi_module.read_cookies();
    }

    oxphp_filter_input_unpark(fiber);

    /* Restore superglobals. TRACK_VARS_ENV was never taken (see the save): the
     * worker's own array stands in that slot, and the fiber has nothing to put
     * there. */
    for (int i = 0; i < 6; i++) {
        if (i == TRACK_VARS_ENV) {
            continue;
        }
        ZVAL_COPY_VALUE(&PG(http_globals)[i], &fiber->php_state.http_globals[i]);
        ZVAL_UNDEF(&fiber->php_state.http_globals[i]);
    }

    /* Userland never reads PG(http_globals); it reads EG(symbol_table), whose
     * entries every new request's reset rebinds to that request's arrays. The
     * slot restore above therefore fixes nothing a script can see: without this
     * loop a request parked in a hooked sleep resumes reading the $_GET,
     * $_COOKIE and $_SERVER of whichever request the worker served meanwhile —
     * one client's parameters, cookies and headers read by another.
     *
     * Hand back the entries the save took rather than rebinding from the slots.
     * The slots are the wrong source: they hold the engine's pre-write copy of
     * each array, so restoring from them would also roll back every write the
     * request itself made before suspending, including when nothing else ran.
     * The table takes our reference over. Absent at suspend stays absent.
     *
     * _ENV is deliberately not in this set: it describes the process rather than
     * the request, so the table must keep what it already has. */
    for (size_t i = 0; i < OXPHP_SYMBOL_GLOBAL_COUNT; i++) {
        zval *standing = zend_hash_str_find(&EG(symbol_table),
                                            oxphp_symbol_global_names[i].name,
                                            oxphp_symbol_global_names[i].len);
        if (standing != NULL) {
            /* Written since the release by PHP that ran in between; given up,
             * not released, as the comment above this function says. */
            ZVAL_NULL(standing);
            zend_hash_str_del(&EG(symbol_table),
                              oxphp_symbol_global_names[i].name,
                              oxphp_symbol_global_names[i].len);
        }
        if (Z_ISUNDEF(fiber->php_state.symbol_globals[i])) {
            continue;
        }
        zend_hash_str_add_new(&EG(symbol_table),
                              oxphp_symbol_global_names[i].name,
                              oxphp_symbol_global_names[i].len,
                              &fiber->php_state.symbol_globals[i]);
        ZVAL_UNDEF(&fiber->php_state.symbol_globals[i]);
    }
    oxphp_request_autoglobal_resume(fiber->php_state.request_autoglobal_armed);

    /* Restore SAPI headers */
    zend_llist_clean(&SG(sapi_headers).headers);
    SG(sapi_headers).headers = fiber->php_state.sapi_headers;
    zend_llist_init(&fiber->php_state.sapi_headers, /* reinit saved slot */
                    sizeof(sapi_header_struct),
                    (void(*)(void*))sapi_free_header, 0);
    /* Whatever stands here belongs to a request that has either finished or
     * saved its own — the same assumption the header list above is restored
     * under. */
    if (SG(sapi_headers).mimetype) {
        efree(SG(sapi_headers).mimetype);
    }
    SG(sapi_headers).mimetype = fiber->php_state.sapi_mimetype;
    fiber->php_state.sapi_mimetype = NULL;
    SG(sapi_headers).send_default_content_type = fiber->php_state.send_default_content_type;
    SG(sapi_headers).http_response_code = fiber->php_state.http_response_code;
    SG(headers_sent) = fiber->php_state.headers_sent;
    PG(connection_status) = fiber->php_state.connection_status;

    /* And the body it had read, so php://input goes on reading this request's,
     * with the uploads that came out of it. What stands here is dropped rather
     * than released: it belongs to a request that has already ended — one still
     * running would have parked its own on the way out — and ending is what
     * closed the body and unlinked the temp files. Dropping the pointers is
     * exactly what a new request's init does with them.
     *
     * The one thing that cannot merely be dropped is the claim on a body: a
     * reference is held behind it, so a claim standing here is set aside for
     * the next release of what belongs to no request rather than overwritten.
     * None stands here as a rule — the request that ended gave its own back,
     * one still running parked its own, and one PHP made between slices was
     * released before this resume (oxphp_release_foreign_input) — but that
     * release stops after a bounded number of rounds. */
    oxphp_set_aside_body_res(&oxphp_owned_body_res);
    SG(request_info).request_body = fiber->php_state.request_body;
    oxphp_owned_body_res = fiber->php_state.request_body_res;
    oxphp_installed_fiber = fiber;
    fiber->php_state.request_body_res = NULL;
    SG(read_post_bytes) = fiber->php_state.read_post_bytes;
    SG(post_read) = fiber->php_state.post_read;
    SG(rfc1867_uploaded_files) = fiber->php_state.rfc1867_uploaded_files;
    fiber->php_state.request_body = NULL;
    fiber->php_state.read_post_bytes = 0;
    fiber->php_state.post_read = 0;
    fiber->php_state.rfc1867_uploaded_files = NULL;
    /* Another request can have closed this one's body while it was parked, and
     * PHP code reads what SG() names without opening php://input:
     * SoapServer::handle() rewinds it (ext/soap/soap.c, 8.4.28 / 8.5.13 /
     * 8.6.0). */
    oxphp_forget_closed_body();

    /* Give this request its output buffers back. The handlers that stood here
     * were released before the resume; the stack's own allocation is what is
     * left to give up.
     *
     * That the save takes the whole stack while the end of a request only ends
     * down to the level it started at says the same thing twice as long as a
     * request starts at level zero, which is what every path into one leaves:
     * the reset before a worker's first request flattens the stack, and no later
     * request opens a default buffer for the next one to stand on. */
    oxphp_output_stack_unpark(fiber);
    if (OG(output_start_filename)) {
        zend_string_release(OG(output_start_filename));
    }
    OG(output_start_filename) = fiber->php_state.output_start_filename;
    OG(output_start_lineno) = fiber->php_state.output_start_lineno;
    fiber->php_state.output_start_filename = NULL;
    fiber->php_state.output_start_lineno = 0;
    OG(flags) = (OG(flags) & ~OXPHP_OUTPUT_REQUEST_FLAGS) | fiber->php_state.output_flags;
    fiber->php_state.output_flags = 0;
    /* And what the URL rewriter among them appends — after the stack, so no
     * handler that reads what this gives up is left to run. */
    oxphp_url_rewriter_unpark(fiber);

    /* And its last error back, giving up whatever stands in its place on the
     * same terms as the two above. */
    if (PG(last_error_message)) {
        zend_string_release(PG(last_error_message));
    }
    if (PG(last_error_file)) {
        zend_string_release(PG(last_error_file));
    }
    PG(last_error_type) = fiber->php_state.last_error_type;
    PG(last_error_lineno) = fiber->php_state.last_error_lineno;
    PG(last_error_message) = fiber->php_state.last_error_message;
    PG(last_error_file) = fiber->php_state.last_error_file;
    fiber->php_state.last_error_type = 0;
    fiber->php_state.last_error_lineno = 0;
    fiber->php_state.last_error_message = NULL;
    fiber->php_state.last_error_file = NULL;
#if PHP_VERSION_ID >= 80500
    /* And the backtrace of its last fatal, into the slot let go of before the
     * resume. */
    ZVAL_COPY_VALUE(&EG(last_fatal_error_backtrace), &fiber->php_state.last_fatal_error_backtrace);
    ZVAL_UNDEF(&fiber->php_state.last_fatal_error_backtrace);
#endif
    oxphp_error_mode_unpark(fiber);
    oxphp_error_handler_take_back(fiber);

    /* And the shutdown functions it registered, and its tick functions. */
    BG(user_shutdown_function_names) = fiber->php_state.shutdown_functions;
    fiber->php_state.shutdown_functions = NULL;
    oxphp_tick_functions_put(&fiber->php_state.tick_functions);

    /* The bridge's per-request ctx fields are thread-global, reset by every new
     * multiplexed request's prep (oxphp_bridge_reset_request_ctx) and not part
     * of the Rust-side fiber ctx save. Re-install this fiber's values so the
     * streaming flush path, oxphp_finish_request(), ub_write, the next
     * suspend's capture and everything that asks this request when it started
     * all see THIS request's state, not whichever request touched the thread
     * ctx last. */
    oxphp_bridge_set_stream_mode(fiber->php_state.bridge_stream_mode);
    oxphp_bridge_set_headers_sent(fiber->php_state.bridge_headers_sent);
    oxphp_bridge_set_finished(fiber->php_state.bridge_finished);
    oxphp_bridge_set_finishing(fiber->php_state.bridge_finishing);
    oxphp_bridge_set_request_time(fiber->php_state.bridge_request_time);

    /* Re-install this fiber's parked exception capture into the thread-active
     * slot (consumes the container). NULL is a no-op. */
    oxphp_bridge_restore_unhandled(fiber->php_state.unhandled_exc);
    fiber->php_state.unhandled_exc = NULL;

    /* Re-install this fiber's request cancel cell so the interrupt handler and
     * suspend points read THIS fiber's reason, not whichever request set the
     * per-thread pointer last. Without this, cancellation under fiber
     * multiplexing targets the wrong request. */
    oxphp_bridge_set_cancel_ptr(fiber->request_cancel_ptr);

    /* And its working directory, file mode mask, locale, mbstring settings and
     * time zone. */
    oxphp_fiber_unpark_settings(fiber);

    /* And the class names it is autoloading, ahead of the ini directives,
     * whose handlers run PHP for it. */
    oxphp_fiber_unpark_autoloading(fiber);

    /* And its ini directives: the Rust ctx restored above is what a handler's
     * report is logged against. */
    oxphp_fiber_unpark_ini(fiber);

    /* And its header callback. */
    oxphp_header_callback_put(&fiber->php_state.header_callback);

    /* And the headers of its last fetch and its strtok() string, giving up what
     * stands: strings and an array of strings, which run no destructor, and
     * _nogc for the reason oxphp_reset_request_cells() gives. */
    zval_ptr_dtor_nogc(&BG(last_http_headers));
    ZVAL_COPY_VALUE(&BG(last_http_headers), &fiber->php_state.last_http_headers);
    ZVAL_UNDEF(&fiber->php_state.last_http_headers);
    if (BG(strtok_string)) {
        zend_string_release(BG(strtok_string));
    }
    BG(strtok_string) = fiber->php_state.strtok_string;
    BG(strtok_last) = fiber->php_state.strtok_last;
    BG(strtok_len) = fiber->php_state.strtok_len;
    fiber->php_state.strtok_string = NULL;
    fiber->php_state.strtok_last = NULL;
    fiber->php_state.strtok_len = 0;
    oxphp_fiber_unpark_zlib(fiber);

    oxphp_stream_errors_unpark(fiber);
}

/* ─── Shared per-request superglobal rebuild ───────────── */

/* Whether anything on this worker has ever materialized $_REQUEST. Latched
 * rather than re-asked, see oxphp_reset_request_body_globals(). */
static __thread bool oxphp_request_autoglobal_materialized = false;

/* Armed until $_REQUEST is built, which PHP does once, as it compiles or loads a script
 * that names it. So the flag is as much the request's as the array is. It stands armed
 * while no request is on the thread: OPcache notes with a file it caches whether loading
 * it has to build $_REQUEST by whether there is one then, for every worker.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_compile.c zend_is_auto_global();
 *       ext/opcache/ZendAccelerator.c zend_accel_get_auto_globals() */
static zend_auto_global *oxphp_request_autoglobal(void) {
    return zend_hash_find_ptr(CG(auto_globals), ZSTR_KNOWN(ZEND_STR_AUTOGLOBAL_REQUEST));
}

/* Ahead of whatever arms it again. The flag and not the array: a request can have
 * unset($_REQUEST) and leave the next one the code that names it. */
static void oxphp_latch_request_autoglobal(void) {
    if (!oxphp_request_autoglobal()->armed) {
        oxphp_request_autoglobal_materialized = true;
    }
}

/* Fire an auto-global's callback whether or not it is still armed.
 *
 * zend_activate_auto_globals() leaves the non-JIT ones disarmed — their
 * callbacks answer "don't rearm" — and the rebuild below fires two of them a
 * second time, once the body they describe has been read. Arming by hand rather
 * than calling the callback directly keeps the flag the compiler and OPcache
 * read in step with what has actually been built. */
static void oxphp_refire_auto_global(const char *name, size_t len) {
    zend_auto_global *ag = zend_hash_str_find_ptr(CG(auto_globals), name, len);
    if (ag == NULL) {
        return;
    }
    ag->armed = true;
    zend_is_auto_global_str(name, len);
}

/* `armed` is the flag the request parked with, its input being back on the thread. What
 * ran meanwhile can have been the first here to name $_REQUEST, in code this request may
 * go on to call: it is built for it at once then, as for a request that starts. */
static void oxphp_request_autoglobal_resume(bool armed) {
    oxphp_request_autoglobal()->armed = armed;
    if (armed && oxphp_request_autoglobal_materialized) {
        oxphp_refire_auto_global(ZEND_STRL("_REQUEST"));
    }
}

void oxphp_reset_request_context_globals(void) {
    /* zval_ptr_dtor_nogc skips the cycle collector — intentional: superglobals
     * are simple string arrays that never contain cyclic refs, and _nogc avoids
     * the cycle buffer insertion overhead on every request.
     *
     * TRACK_VARS_ENV is not one of them and is left standing. It describes the
     * process rather than the request — which is what the disarm below keeps it
     * as — and with the callback disarmed nothing rebuilds it, so destroying it
     * here would leave it undefined for the rest of the worker's life. The slot
     * has a reader: php_filter_get_storage() takes INPUT_ENV from it (the array
     * it would prefer is written by an input filter that nothing ever invokes
     * for ENV) and reports "no such variable" for anything that is not an array
     * there. Kept, filter_input(INPUT_ENV, …), filter_input_array(INPUT_ENV) and
     * filter_has_var(INPUT_ENV, …) go on answering out of the environment
     * snapshot $_ENV was first built from — the same answer they give in any
     * other SAPI, where a userland write to $_ENV separates the array by COW and
     * leaves this slot holding the engine's own copy either way. */
    for (int i = 0; i < 6; i++) {
        if (i == TRACK_VARS_ENV) {
            continue;
        }
        zval_ptr_dtor_nogc(&PG(http_globals)[i]);
        ZVAL_UNDEF(&PG(http_globals)[i]);
    }

    /* Fires the non-JIT callbacks (_GET, _POST, _COOKIE, _FILES): they rebuild
     * PG(http_globals) and zend_hash_update the new arrays into
     * EG(symbol_table). The JIT ones (_SERVER, _ENV, _REQUEST) it only re-arms.
     *
     * _POST and _FILES come out of this empty, and are meant to: the body has
     * not been read yet, and reading it is the next step rather than this one.
     * oxphp_reset_request_body_globals() fires those two again once there is
     * something to build them from. */
    oxphp_latch_request_autoglobal();
    zend_activate_auto_globals();

    /* _ENV is the one auto-global that must not come back: its callback destroys
     * the array and repopulates it from environ, discarding what a .env loader
     * wrote straight into $_ENV at a worker boot that never runs again. Not
     * forcing it below is not enough to keep it — activate has just re-armed it,
     * and any zend_is_auto_global() for _ENV from anywhere then fires the
     * callback: compiling a file that mentions $_ENV, OPcache pinging one it
     * loads from cache, filter_input() on INPUT_ENV. Disarm it instead, and only
     * once the array exists, because until then the arm is what creates it. */
    if (zend_hash_exists(&EG(symbol_table), ZSTR_KNOWN(ZEND_STR_AUTOGLOBAL_ENV))) {
        zend_auto_global *env_global =
            zend_hash_find_ptr(CG(auto_globals), ZSTR_KNOWN(ZEND_STR_AUTOGLOBAL_ENV));
        if (env_global != NULL) {
            env_global->armed = false;
        }
    }

    /* Firing the JIT auto-globals that describe the request is this function's
     * job: OPcache would otherwise do it when it loads a script referencing
     * them, but only while the bit is still clear in a mask it resets in its own
     * request startup — which worker mode runs once per worker, so that re-fire
     * happens exactly once in a worker's life. */
    zend_is_auto_global(ZSTR_KNOWN(ZEND_STR_AUTOGLOBAL_SERVER));

    /* And the request time with it, so that $_SERVER is complete before anything
     * reads it — the request's own body parse first of all, whose diagnostics
     * reach the application's set_error_handler. In every other SAPI
     * php_request_startup() puts these two there; worker mode runs that once per
     * worker, and register_server_variables() does not carry them. The guard is
     * for the boot request, which has no time of its own yet. */
    {
        double rt = oxphp_bridge_get_request_time();
        zval *server = &PG(http_globals)[TRACK_VARS_SERVER];
        if (Z_TYPE_P(server) == IS_ARRAY && rt > 0.0) {
            zval zt;
            ZVAL_LONG(&zt, (zend_long)rt);
            zend_hash_str_update(Z_ARRVAL_P(server), "REQUEST_TIME",
                                 sizeof("REQUEST_TIME") - 1, &zt);

            zval ztf;
            ZVAL_DOUBLE(&ztf, rt);
            zend_hash_str_update(Z_ARRVAL_P(server), "REQUEST_TIME_FLOAT",
                                 sizeof("REQUEST_TIME_FLOAT") - 1, &ztf);
        }
    }
}

/* The other half: the arrays a request's body produces. Split from the context
 * half above because the body is read between the two, and reading it is what
 * raises "POST Content-Length exceeds the limit", "Input variables exceeded",
 * "Maximum number of allowable file uploads exceeded" and every upload error —
 * php_error_docref() calls that reach the application's set_error_handler. Those
 * have to see the $_SERVER of the request being parsed, which is why the context
 * half runs first, and they have to run inside that request's fiber, which is
 * why both are called from there. */
void oxphp_reset_request_body_globals(void) {
    /* The four conditions are sapi_activate()'s own, verbatim, down to
     * enable_post_data_reading — the ini switch an application turns off exactly
     * when it wants the body left alone for php://input. */
    if (SG(server_context)
        && PG(enable_post_data_reading)
        && SG(request_info).content_type
        && SG(request_info).request_method
        && !strcmp(SG(request_info).request_method, "POST")) {

        /* Give back the empty $_FILES the context rebuild left standing, its
         * symbol-table entry included, so that the parse below fills an array
         * nobody else is holding — the state every other SAPI parses into, since
         * there the read happens before the auto-globals are built at all.
         * rfc1867 writes into PG(http_globals)[TRACK_VARS_FILES] in place and
         * separates nothing. The entry is bound again once the array is full. */
        zend_hash_str_del(&EG(symbol_table), "_FILES", sizeof("_FILES") - 1);
        zval_ptr_dtor_nogc(&PG(http_globals)[TRACK_VARS_FILES]);
        ZVAL_UNDEF(&PG(http_globals)[TRACK_VARS_FILES]);

        /* The part worker mode used to skip entirely. $_POST is built by the
         * auto-global callback below, but all that callback can do is ask the
         * SAPI to hand over the parsed body — and the SAPI has nothing to hand
         * over until a reader has been picked for the Content-Type and run.
         * Picking it is what sapi_read_post_data() does, and the only callers of
         * it are sapi_activate() — i.e. php_request_startup(), one per WORKER
         * here, not one per request — and userland request_parse_body(). So
         * without this call $_POST, $_FILES and the POST half of $_REQUEST were
         * empty for every request a worker ever served, silently: the callback
         * still ran, found no reader registered, and left the empty array it had
         * just created. */
        oxphp_body_parse parse;
        oxphp_body_parse_enter(&parse);
        sapi_read_post_data();

        /* And the claim on what it produced, taken here rather than left to the
         * read_post hook alone: this is the point at which the body is known to
         * exist and to be untouched, without depending on how many times php-src
         * happens to call the SAPI back while filling it. Idempotent, so the
         * usual case — the hook got there first — costs a pointer compare. */
        oxphp_adopt_request_body();

        /* And then the two arrays the body produces. _POST is where the parse of
         * a urlencoded body and of a multipart one both actually happen —
         * sapi_handle_post() runs from this callback rather than from the read
         * above, which only picks the reader and buffers — so this is the line
         * the body's own diagnostics are raised from. _FILES after it, because
         * rfc1867 fills the slot from inside the _POST callback and this is what
         * binds the name back to what it filled. */
        oxphp_refire_auto_global(ZEND_STRL("_POST"));
        oxphp_body_parse_leave(&parse);
        oxphp_refire_auto_global(ZEND_STRL("_FILES"));
    }

    /* _REQUEST last. php_auto_globals_create_request() merges
     * Z_ARRVAL(PG(http_globals)[GET/POST/COOKIE]) with no type check, so it has
     * to follow both halves of the rebuild: fired against the IS_UNDEF slots the
     * context half starts from it faults, and fired between the halves it would
     * carry an empty POST.
     *
     * Forced only once something has materialized it. Until then no loaded
     * script mentions it, so there is nothing to read and nothing to go stale;
     * the first script that does mention it materializes it correctly at compile
     * time. Every one after that: the script is loaded by then, so its name is
     * not seen again, and the OPcache mask that would otherwise re-fire the
     * callback never clears again in worker mode. */
    oxphp_latch_request_autoglobal();
    if (oxphp_request_autoglobal_materialized) {
        oxphp_refire_auto_global(ZEND_STRL("_REQUEST"));
    }
}

/* ─── Shared per-request body state ────────────────────── */

void oxphp_reset_request_post_state(void) {
    /* Give back what the request before this one left standing. post_entry and
     * content_type_dup travel as a pair — sapi_handle_post() consumes both or
     * neither — so the dup outlives its request whenever there was no entry to
     * consume it with, which is every Content-Type with no reader registered for
     * it: application/json first of all, and every other body an API takes.
     * (A variables_order without 'P' leaves it standing too, for the other
     * reason: the callback that would consume it never runs.) Every other SAPI
     * frees it at the end of the request (php-src main/SAPI.c,
     * sapi_deactivate_module); a worker's request has no such end of its own. */
    if (SG(request_info).content_type_dup) {
        efree(SG(request_info).content_type_dup);
        SG(request_info).content_type_dup = NULL;
    }
    SG(request_info).post_entry = NULL;
    SG(read_post_bytes) = 0;
    SG(post_read) = 0;
    SG(request_info).request_body = NULL;
    SG(rfc1867_uploaded_files) = NULL;
    /* And the claim on a body that goes with that pointer. The end of a request
     * gives it back, and what stands between requests is released before the
     * next one is admitted (oxphp_release_foreign_input), so as a rule nothing
     * is here. Set aside for the next such release rather than released here,
     * because releasing runs the body's filters and this runs inside the
     * request being started. */
    oxphp_set_aside_body_res(&oxphp_owned_body_res);

    /* The context request_parse_body() runs the parse under, reset the way
     * sapi_activate() resets it. That function restores both fields itself when
     * it returns, but any bailout inside the parse — a fatal error, say, or the
     * execution timeout — jumps straight past the line that would. The guard
     * around request_parse_body() puts them back on the bailout's way out; this
     * is the per-request reset sapi_activate() does, which a worker does not
     * run. Left standing, the flag turns every later oversized or malformed body
     * on that worker into a thrown RequestParseBodyException raised from this
     * reset, where no request is running to catch it, and the option cache
     * silently applies one request's post_max_size / max_file_uploads /
     * max_input_vars to every request after it. */
    oxphp_reset_request_parse_body_context();
}

/* ─── Shared per-request body teardown ─────────────────── */

void oxphp_release_request_post_state(void) {
    /* The end of a request, for the two things the body parse leaves behind.
     *
     * In every other SAPI both are released by machinery that runs once per
     * request: the uploaded-file hash by sapi_deactivate_destroy(), and the
     * buffered body by the destruction of the request's resource list. A worker
     * runs each of those once per WORKER, so without this the temp files of
     * every upload stay in upload_tmp_dir and every POST leaves its buffered
     * body — a whole copy of it — behind for the life of the worker.
     *
     * Called from the point a request is finalized, which is the only place the
     * fields in SG() are known to belong to the request being ended: a suspended
     * fiber has taken its own away (oxphp_fiber_save_php_state), and the reset
     * that starts the next request is already looking at someone else's. */
    if (SG(rfc1867_uploaded_files)) {
        destroy_uploaded_files_hash();
    }
    SG(request_info).request_body = NULL;
    oxphp_release_body(&oxphp_owned_body_res);
}

/* ─── Session state between requests ───────────────────── */

/* The session module keeps one set of state per thread: whether a session is
 * active, its id, the array behind it, the $_SESSION entry in the symbol table,
 * the save handler's open state, and which handler and serializer are in use.
 * Every other SAPI gives the request's part of it back at the end of the
 * request; a worker reaches that only when it is torn down, so between requests
 * it is this file's to give back instead.
 *
 * Ahead of a wait for the next request it can be released unconditionally, with
 * nothing else on the worker. The event loop runs requests side by side on the
 * one thread, and keeps each of them to its own session by moving the session
 * with its request: whatever a request's session has on the thread is taken off it
 * as the request parks and put back as it resumes, as its superglobals are
 * (oxphp_session_after_slice(), oxphp_session_restore()). Left on the thread it
 * would be the next request's. session_start() on a thread where a session is
 * active answers TRUE without reading the cookie or the store, and on one where
 * a closed session left its id, takes that id before it looks at any cookie —
 * either way the other request is handed the other client's id, sent back out
 * as its own, and everything in it.
 *
 * An open session moves whole: besides the id and the array, the module's
 * record that it is active and the save handler's open state — the files
 * handler's descriptor and the lock it holds, a userland handler's open flag —
 * and, pinned beside them, the handler and serializer it is open with. A request
 * run in the window finds no session on the thread, so nothing stops it from
 * configuring another handler (every session.* setting is refused only while a
 * session is active); the parked request still writes and closes its session
 * through the one that opened it.
 *
 * What does not move is the store. The files handler holds an exclusive lock on
 * an open session, and a second open of the same id on the same thread would
 * wait for that lock holding the thread — and with it the request that would
 * release the lock. So one request at a time has its session open on a worker.
 * While one is parked with it open (session_holder), the worker admits no new
 * request, and session_start() in a request already on it waits in line until
 * that session closes (oxphp_session_slot_wait_needed()). Everything else on the
 * worker runs as before, the request holding the session included.
 *
 * Those are the only two checks, so the rule holds only for sessions opened
 * past them. The session module also opens one by itself, to record upload
 * progress while a multipart body is parsed. The parse a request gets on
 * arrival is covered, since no request is admitted while a session is held;
 * request_parse_body() called later in a request is not, and opens the session
 * its body or cookie names even while another request holds the slot. With the
 * files handler, one with the holder's id then waits for the holder's lock on
 * the very thread the holder needs to release it.
 * SYNC: php-src/ext/session/session.c php_session_rfc1867_callback()
 *
 * Between two slices, then, the thread carries no request's session at all.
 * Anything standing there was opened by PHP run outside any request — a
 * destructor the scheduler drops, say — and is given back before another
 * request is admitted or resumed. */

/* Is there anything of a session standing on this thread?
 *
 * One question asked of every place the state lives, because each of them
 * alone outlives a request: session_write_close() marks the session none and
 * leaves the id installed, php_session_track_init() puts the array in the symbol
 * table under a reference of its own, session_destroy() empties the PS() slots
 * and leaves that entry behind, and session_regenerate_id() can fail with the
 * session marked none and the save handler still open.
 * SYNC: php-src/ext/session/session.c php_session_flush() /
 *       php_session_track_init() / php_rshutdown_session_globals() /
 *       PHP_FUNCTION(session_regenerate_id) */
static bool oxphp_session_state_present(void) {
    return PS(session_status) == php_session_active
           || PS(mod_data) != NULL
           || PS(mod_user_implemented)
           || PS(id) != NULL
           || !Z_ISUNDEF(PS(http_session_vars))
           || zend_hash_str_find_ind(&EG(symbol_table),
                                     "_SESSION", sizeof("_SESSION") - 1) != NULL;
}

/* For the places that swallow a bailout with a zend_try of their own and do not go
 * through the recovery: what the interrupted operation named on the fiber is not
 * meaningful past this point — see oxphp_fiber_forget_io_names. */
static void oxphp_forget_current_io_names(void) {
    if (oxphp_current_fiber != NULL) {
        oxphp_fiber_forget_io_names(oxphp_current_fiber);
    }
}

/* What each step of oxphp_session_release_request_state() puts back when it
 * bails out; the function's head says why each. */
static void oxphp_session_release_caught(zend_fiber *active_fiber,
                                         uint32_t switch_blocks,
                                         const oxphp_call_cells_mark *cells,
                                         volatile bool *hid_handler,
                                         volatile oxphp_bailout_site *held) {
    oxphp_forget_current_io_names();
    EG(active_fiber) = active_fiber;
    oxphp_switch_blocks_return_to(switch_blocks);
    oxphp_call_cells_return_to(cells);
    *hid_handler = oxphp_exception_handler_hide() || *hid_handler;
    if (held->frame == NULL) {
        held->context = oxphp_bailout_frame.context;
        held->frame = oxphp_bailout_frame.frame;
    }
}

void oxphp_session_release_request_state(void) {
    /* Put back in every arm below. A bailout forwarded out of a fiber the save
     * handler started clears the engine's current fiber (zend_fiber_switch_to,
     * PHP 8.4.27 / 8.5.12), and the steps after it run application code — the
     * handler's own, a destructor — which asks Fiber::getCurrent(). And a fatal
     * inside the session's encode, or inside an autoload, leaves the call
     * counted open, for the next step's serialize() or lookup to be taken for
     * one made inside it; see oxphp_call_cells_return_to(). One out of a
     * declare(ticks) function leaves switching blocked, and the next step's
     * Fiber would not start. */
    zend_fiber *active_fiber = EG(active_fiber);
    const uint32_t switch_blocks = oxphp_switch_blocks();
    oxphp_call_cells_mark cells;
    oxphp_call_cells_note(&cells);
    /* And the thread's exception handler hidden from the first bailout on, for
     * the steps after it: the bailout cleared the current frame, so a throw in
     * a destructor one of them runs would be handed to whatever handler the
     * thread holds — see oxphp_exception_handler_hide(). Shown again at the
     * end, so nothing between the first catch and there may bail out: the one
     * allocation the steps make outside a zend_try, the name of $_SESSION, is
     * made here, before any of them. */
    volatile bool hid_handler = false;
    /* And the frame that first bailout left from, for the recovery the caller
     * runs to give back what the save handler abandoned there. A throw with no
     * frame in a later step is reported uncaught with the handler hidden, and
     * the report records an empty frame over it. Kept only when there was one,
     * as the discard step of oxphp_recover() keeps its. */
    volatile oxphp_bailout_site held = {NULL, NULL};
    zend_string *session_var_name = ZSTR_INIT_LITERAL("_SESSION", 0);

    /* The write first, and always, the way every other SAPI ends a request:
     * php_session_flush(1) both saves the data and closes the save handler, and
     * closing the handler is what releases the store's lock on the session.
     * SYNC: php-src/ext/session/session.c PHP_RSHUTDOWN_FUNCTION(session) */
    if (PS(session_status) == php_session_active) {
        zend_try {
            php_session_flush(1);
        } zend_catch {
            oxphp_session_release_caught(active_fiber, switch_blocks, &cells, &hid_handler, &held);
        } zend_end_try();
    }
    /* Guarded, where upstream leaves it bare. Upstream reaches this after the
     * request's destructors have run, so the drop only frees memory; a worker
     * runs no such step per request, and a script that unset($_SESSION) leaves
     * this the last reference to what was in it, so the drop can run a
     * __destruct — and a bailout out of one must not jump past the caller's
     * lowering of oxphp_park_blocked.
     * SYNC: php-src/ext/session/session.c php_rshutdown_session_globals() */
    if (!Z_ISUNDEF(PS(http_session_vars))) {
        zend_try {
            zval_ptr_dtor(&PS(http_session_vars));
        } zend_catch {
            oxphp_session_release_caught(active_fiber, switch_blocks, &cells, &hid_handler, &held);
        } zend_end_try();
        ZVAL_UNDEF(&PS(http_session_vars));
    }

    /* A save handler can be open without the session being active: userland
     * reaches into the handler directly, and a handler that fails or bails part
     * way through a start leaves the module's status and its own open state
     * disagreeing. The write above closes the handler when there was a session
     * to write; this is the case where there was not. Closing twice is not one
     * of the risks — for the built-in handlers the close nulls mod_data, and for
     * a userland one it clears mod_user_implemented and the close itself returns
     * early on a second call.
     * SYNC: php-src/ext/session/session.c php_rshutdown_session_globals() —
     *       same guard, same reason upstream states for it. */
    if (PS(mod_data) || PS(mod_user_implemented)) {
        zend_try {
            PS(mod)->s_close(&PS(mod_data));
        } zend_catch {
            oxphp_session_release_caught(active_fiber, switch_blocks, &cells, &hid_handler, &held);
        } zend_end_try();
    }
    /* What the close leaves behind when it bails out, or when the handler
     * installed by then is not the one the session was opened with. Upstream
     * clears all of it but the last at the start of the next request, which a
     * worker does not run; the last is the userland handler's own record that it
     * is open, which nothing would close any more either. Left standing, the save
     * handler counts as open (see oxphp_session_is_open()), and every request
     * that parks after it is taken for one with its session open.
     * SYNC: php-src/ext/session/session.c php_rinit_session_globals();
     *       php-src/ext/session/mod_user.c PS_CLOSE_FUNC(user) */
    PS(mod_data) = NULL;
    PS(mod_user_is_open) = false;
    PS(in_save_handler) = false;
    PS(mod_user_implemented) = false;

    if (PS(id)) { zend_string_release(PS(id)); PS(id) = NULL; }
    if (PS(session_vars)) { zend_string_release(PS(session_vars)); PS(session_vars) = NULL; }
#if PHP_VERSION_ID < 80600
    if (PS(mod_user_class_name)) {
        zend_string_release(PS(mod_user_class_name));
        PS(mod_user_class_name) = NULL;
    }
#else
    /* PHP 8.6 dropped the handler's class-name string in favour of a flag
     * (ext/session/php_session.h). Reset it to the value a fresh request
     * would start with, the same way the class name was released here. */
    PS(mod_user_uses_object_methods_as_handlers) = false;
#endif

    /* The script and line the already-active notice names. Kept because the
     * module only replaces it when a later session_start() gets as far as
     * reading the store, so a worker that did not release it would answer a
     * request with the name of a request that ended long before it. */
    if (PS(session_started_filename)) {
        zend_string_release(PS(session_started_filename));
        PS(session_started_filename) = NULL;
        PS(session_started_lineno) = 0;
    }

    /* The write above moves the status only when there was an active session to
     * write, and a save handler that ran user code on its way out can have left
     * it anywhere, so the status is reset here rather than left where it landed.
     *
     * Every status but one. Upstream resets this unconditionally because the
     * request start that follows it re-decides the question: a build with no
     * usable save handler or serializer is put back into "disabled" there, and
     * that arm is what stops a start from reaching the decoder with no
     * serializer behind it. A worker runs that start once and this reset between
     * every request, so a plain reset here would answer the question once, in
     * the affirmative, for the life of the worker.
     * SYNC: php-src/ext/session/session.c php_rinit_session() */
    if (PS(session_status) != php_session_disabled) {
        PS(session_status) = php_session_none;
    }

    /* And the entry the module installs for $_SESSION, which none of the above
     * reaches: php_session_track_init() hands the symbol table a reference of its
     * own, and what gives that one back upstream is the destruction of the table,
     * which belongs to the worker rather than to the request. Left standing, a
     * request that never calls session_start() reads the previous request's array
     * under its own $_SESSION — and a request that does call it is handed that
     * array too, because the id above is what session_start() consults before it
     * looks at any cookie.
     *
     * Last, because the array it names is the one the write above serialises, and
     * this is the drop of its final reference. Under zend_try because that drop
     * runs the destructors of the objects a request left in the session, which
     * a worker has not destructed by then, and because the two statements after
     * it have to run whatever this one does.
     *
     * And hence zend_delete_global_variable() rather than the delete by key: the
     * two are the same hash delete, but on an INDIRECT bucket only this one
     * empties the slot BEFORE running the destructor. The other empties it
     * after, so a destructor that bails out would leave the slot naming a
     * reference part way through being freed, for the next request to read as
     * its $_SESSION. Whether this entry can be indirect at all is a property of
     * how the symbol table was built rather than of anything here, so the
     * question is left to the call that is right either way.
     *
     * The name is built at the top, outside every zend_try, and released after
     * this one, where a bailout lands, so neither outcome leaks it.
     *
     * What a save handler leaves in EG(exception) is reported by the fiber
     * loop when it is the caller, and cleared by the step that follows the
     * call in the other two; PG(last_error_*) is reset for each request as it
     * starts.
     * SYNC: php-src/Zend/zend_hash.c zend_hash_del_ind() vs zend_hash_str_del_ind() */
    zend_try {
        zend_delete_global_variable(session_var_name);
    } zend_catch {
        oxphp_session_release_caught(active_fiber, switch_blocks, &cells, &hid_handler, &held);
    } zend_end_try();
    zend_string_release(session_var_name);

    if (held.frame != NULL) {
        oxphp_bailout_frame.context = held.context;
        oxphp_bailout_frame.frame = held.frame;
    }
    oxphp_exception_handler_show(hid_handler);
}

/* Is a session open on this thread: active, or with its save handler open where
 * the module has already marked it none — a session_regenerate_id() that fails
 * part way leaves it so. Either way the store can be holding a lock for it, and
 * what releases the lock is the handler state on the thread.
 * SYNC: php-src/ext/session/session.c PHP_FUNCTION(session_regenerate_id) */
static bool oxphp_session_is_open(void) {
    return PS(session_status) == php_session_active
           || PS(mod_data) != NULL
           || PS(mod_user_implemented);
}

#define OXPHP_SESSION_USER_NAMES \
    (sizeof(((php_ps_globals *) 0)->mod_user_names) / sizeof(zval))

/* The handler a session is open with, as the module names it: the save handler,
 * the one SessionHandler and session_set_save_handler() hand down to, the
 * serializer, and a userland handler's callbacks with the class name its errors
 * cite. Every session.* setting refuses to change while a session is active,
 * but nothing refuses a request run while that session is parked, so this goes
 * with the session rather than staying with the thread.
 * SYNC: php-src/ext/session/session.c OnUpdateSaveHandler() /
 *       OnUpdateSerializer() / PHP_FUNCTION(session_set_save_handler);
 *       php-src/ext/session/mod_user_class.c */
typedef struct {
    const ps_module *mod;
    const ps_module *default_mod;
    const ps_serializer *serializer;
    zval names[OXPHP_SESSION_USER_NAMES];
#if PHP_VERSION_ID >= 80600
    bool uses_object_methods;
#else
    zend_string *class_name;
#endif
} oxphp_session_handler;

/* What an open session takes off the thread besides what oxphp_session_park()
 * moves: the module's record that it is open, the save handler's open state, and
 * the handler it is open with (`pin`). `ambient` is what the thread was
 * configured with when the request resumed, given back as it parks again.
 *
 * `pin` holds references of its own for as long as the record lives, on the
 * thread or off it: what the thread is compared against is only meaningful while
 * what it is compared with cannot be freed and its address handed to something
 * else. `ambient` is owned here only while the pin is on the thread, which
 * `on_thread` says. */
struct oxphp_session_lifted {
    php_session_status status;
    void *mod_data;
    bool mod_user_implemented;
    bool mod_user_is_open;
    bool in_save_handler;
    bool on_thread;
    oxphp_session_handler pin;
    oxphp_session_handler ambient;
};

static zval *oxphp_session_user_names(void) {
    return (zval *) &PS(mod_user_names);
}

/* Move the thread's handler into `h`, emptying the slots the thread owns. */
static void oxphp_session_handler_take(oxphp_session_handler *h) {
    zval *names = oxphp_session_user_names();
    h->mod = PS(mod);
    h->default_mod = PS(default_mod);
    h->serializer = PS(serializer);
    for (size_t i = 0; i < OXPHP_SESSION_USER_NAMES; i++) {
        ZVAL_COPY_VALUE(&h->names[i], &names[i]);
        ZVAL_UNDEF(&names[i]);
    }
#if PHP_VERSION_ID >= 80600
    h->uses_object_methods = PS(mod_user_uses_object_methods_as_handlers);
    PS(mod_user_uses_object_methods_as_handlers) = false;
#else
    h->class_name = PS(mod_user_class_name);
    PS(mod_user_class_name) = NULL;
#endif
}

/* Install `h` on a thread oxphp_session_handler_take() has emptied. The thread
 * owns what it is given from here on. */
static void oxphp_session_handler_put(const oxphp_session_handler *h) {
    zval *names = oxphp_session_user_names();
    PS(mod) = h->mod;
    PS(default_mod) = h->default_mod;
    PS(serializer) = h->serializer;
    for (size_t i = 0; i < OXPHP_SESSION_USER_NAMES; i++) {
        ZEND_ASSERT(Z_ISUNDEF(names[i]));
        ZVAL_COPY_VALUE(&names[i], &h->names[i]);
    }
#if PHP_VERSION_ID >= 80600
    PS(mod_user_uses_object_methods_as_handlers) = h->uses_object_methods;
#else
    ZEND_ASSERT(PS(mod_user_class_name) == NULL);
    PS(mod_user_class_name) = h->class_name;
#endif
}

/* Install `h` on a thread oxphp_session_handler_take() has emptied, with
 * references of the thread's own; `h` keeps its. */
static void oxphp_session_handler_put_copy(const oxphp_session_handler *h) {
    zval *names = oxphp_session_user_names();
    PS(mod) = h->mod;
    PS(default_mod) = h->default_mod;
    PS(serializer) = h->serializer;
    for (size_t i = 0; i < OXPHP_SESSION_USER_NAMES; i++) {
        ZEND_ASSERT(Z_ISUNDEF(names[i]));
        ZVAL_COPY(&names[i], &h->names[i]);
    }
#if PHP_VERSION_ID >= 80600
    PS(mod_user_uses_object_methods_as_handlers) = h->uses_object_methods;
#else
    ZEND_ASSERT(PS(mod_user_class_name) == NULL);
    PS(mod_user_class_name) = h->class_name ? zend_string_copy(h->class_name) : NULL;
#endif
}

/* The thread's handler, with references of its own. */
static void oxphp_session_handler_copy(oxphp_session_handler *h) {
    zval *names = oxphp_session_user_names();
    h->mod = PS(mod);
    h->default_mod = PS(default_mod);
    h->serializer = PS(serializer);
    for (size_t i = 0; i < OXPHP_SESSION_USER_NAMES; i++) {
        ZVAL_COPY(&h->names[i], &names[i]);
    }
#if PHP_VERSION_ID >= 80600
    h->uses_object_methods = PS(mod_user_uses_object_methods_as_handlers);
#else
    h->class_name = PS(mod_user_class_name) ? zend_string_copy(PS(mod_user_class_name)) : NULL;
#endif
}

/* Whether the thread still has `h` installed: nothing has configured another
 * handler since it was put there. By identity — session_set_save_handler()
 * builds new callbacks on every call — which holds only because `h` keeps
 * references of its own: the call frees the callbacks it replaces before it
 * builds the new ones, which can then land at the same addresses. The class
 * name is left out, because the end of a request releases it with the rest of
 * the session (see oxphp_session_release_request_state()).
 * SYNC: php-src/ext/session/session.c SESSION_SET_USER_HANDLER_OO() */
static bool oxphp_session_handler_unchanged(const oxphp_session_handler *h) {
    const zval *names = oxphp_session_user_names();
    if (PS(mod) != h->mod || PS(default_mod) != h->default_mod
        || PS(serializer) != h->serializer) {
        return false;
    }
    for (size_t i = 0; i < OXPHP_SESSION_USER_NAMES; i++) {
        if (Z_TYPE(names[i]) != Z_TYPE(h->names[i])
            || (Z_TYPE(names[i]) >= IS_STRING && Z_PTR(names[i]) != Z_PTR(h->names[i]))) {
            return false;
        }
    }
    return true;
}

/* Drop the references `h` holds. One can be the last on a userland handler
 * object, whose __destruct then runs here, on the scheduler outside any fiber —
 * so a bailout out of it is recovered as the scheduler recovers the others it
 * catches (see oxphp_stream_free_guarded()). Whose output and context
 * it runs with is whatever the caller has installed. */
static void oxphp_session_handler_release(oxphp_session_handler *h) {
    for (size_t i = 0; i < OXPHP_SESSION_USER_NAMES; i++) {
        if (Z_ISUNDEF(h->names[i])) {
            continue;
        }
        zval held;
        ZVAL_COPY_VALUE(&held, &h->names[i]);
        ZVAL_UNDEF(&h->names[i]);

        oxphp_vm_stack_mark mark;
        oxphp_vm_stack_save(&mark);
        zend_try {
            zval_ptr_dtor(&held);
        } zend_catch {
            oxphp_recover(&mark, true);
        } zend_end_try();
    }
#if PHP_VERSION_ID < 80600
    if (h->class_name) {
        zend_string_release(h->class_name);
        h->class_name = NULL;
    }
#endif
}

/* Take what a session left on the thread into `fiber`, which is parking: its id,
 * its array and the $_SESSION entry, whether the session is open or closed.
 *
 * Moved rather than copied, so the thread is left as a request that never had a
 * session finds it. The $_SESSION entry is the one piece held twice: the module
 * keeps the array behind a reference of its own, and the symbol table holds a
 * second reference to the same thing — so the entry is copied and then deleted,
 * and the delete runs no destructor, because the copy keeps it alive. The _ind
 * forms, because whether the entry is an INDIRECT slot is a property of how the
 * symbol table was built (see oxphp_session_release_request_state()). No user
 * code runs here.
 * SYNC: php-src/ext/session/session.c php_session_track_init() /
 *       php_rshutdown_session_globals() */
static void oxphp_session_park(oxphp_request_fiber *fiber) {
    ZEND_ASSERT(fiber->php_state.session.id == NULL
                && Z_ISUNDEF(fiber->php_state.session.vars)
                && Z_ISUNDEF(fiber->php_state.session.symbol));

    fiber->php_state.session.id = PS(id);
    PS(id) = NULL;
    ZVAL_COPY_VALUE(&fiber->php_state.session.vars, &PS(http_session_vars));
    ZVAL_UNDEF(&PS(http_session_vars));
    fiber->php_state.session.serialized = PS(session_vars);
    PS(session_vars) = NULL;
    fiber->php_state.session.started_filename = PS(session_started_filename);
    PS(session_started_filename) = NULL;
    fiber->php_state.session.started_lineno = PS(session_started_lineno);
    PS(session_started_lineno) = 0;

    zval *entry = zend_hash_str_find_ind(&EG(symbol_table), "_SESSION", sizeof("_SESSION") - 1);
    if (entry != NULL) {
        ZVAL_COPY(&fiber->php_state.session.symbol, entry);
        zend_hash_str_del_ind(&EG(symbol_table), "_SESSION", sizeof("_SESSION") - 1);
    }
}

/* Put back what oxphp_session_park() took, on a thread that holds no session —
 * the caller gives back anything standing first. A fiber that parked nothing
 * puts nothing back. */
static void oxphp_session_unpark(oxphp_request_fiber *fiber) {
    PS(id) = fiber->php_state.session.id;
    fiber->php_state.session.id = NULL;
    ZVAL_COPY_VALUE(&PS(http_session_vars), &fiber->php_state.session.vars);
    ZVAL_UNDEF(&fiber->php_state.session.vars);
    PS(session_vars) = fiber->php_state.session.serialized;
    fiber->php_state.session.serialized = NULL;
    PS(session_started_filename) = fiber->php_state.session.started_filename;
    fiber->php_state.session.started_filename = NULL;
    PS(session_started_lineno) = fiber->php_state.session.started_lineno;
    fiber->php_state.session.started_lineno = 0;

    if (!Z_ISUNDEF(fiber->php_state.session.symbol)) {
        zend_hash_str_update_ind(&EG(symbol_table), "_SESSION", sizeof("_SESSION") - 1,
                                 &fiber->php_state.session.symbol);
        ZVAL_UNDEF(&fiber->php_state.session.symbol);
    }
}

/* Take the open part of `fiber`'s session off the thread: the module's record
 * that it is open, the save handler's open state, and the handler. The handler
 * the first time is a copy, since the thread is configured with it either way.
 * After that the thread gets back what it had when the request resumed — unless
 * the request configured a handler of its own since, between closing its
 * session and opening it again: then that one stays on the thread, as
 * oxphp_session_settle() leaves it, and the pin is a copy of it. Put back
 * regardless, the thread would carry the neighbour's handler again, and the
 * request's next session, once this one closes, would open through it.
 *
 * The handler the session is open with is taken anew each time rather than
 * assumed to be the pin: every setting refuses to change while the session is
 * active, but not while its handler is open with the session marked none, as a
 * failed session_regenerate_id() leaves it. Only then does the pin the record
 * held go, and dropping it can run the destructor of a userland handler — the
 * one place user code runs here, last, with the thread clear of the request's
 * session, as oxphp_session_settle() runs it. */
static void oxphp_session_lift(oxphp_request_fiber *fiber) {
    struct oxphp_session_lifted *lifted = fiber->php_state.session.lifted;
    oxphp_session_handler replaced = {0};
    oxphp_session_handler dropped = {0};
    if (lifted == NULL) {
        lifted = ecalloc(1, sizeof(*lifted));
        oxphp_session_handler_copy(&lifted->pin);
        fiber->php_state.session.lifted = lifted;
    } else {
        ZEND_ASSERT(lifted->on_thread);
        replaced = lifted->pin;
        if (oxphp_session_handler_unchanged(&replaced)) {
            oxphp_session_handler_take(&lifted->pin);
            oxphp_session_handler_put(&lifted->ambient);
        } else {
            oxphp_session_handler_copy(&lifted->pin);
            dropped = lifted->ambient;
        }
        lifted->on_thread = false;
    }

    lifted->status = PS(session_status);
    lifted->mod_data = PS(mod_data);
    lifted->mod_user_implemented = PS(mod_user_implemented);
    lifted->mod_user_is_open = PS(mod_user_is_open);
    lifted->in_save_handler = PS(in_save_handler);
    PS(session_status) = php_session_none;
    PS(mod_data) = NULL;
    PS(mod_user_implemented) = false;
    PS(mod_user_is_open) = false;
    PS(in_save_handler) = false;

    oxphp_session_handler_release(&replaced);
    oxphp_session_handler_release(&dropped);
}

/* Put `fiber`'s session back on a thread that holds none: what it parked, and if
 * the session is open, the open part and the handler it is open with — the
 * thread's own configuration set aside until the request parks again. */
static void oxphp_session_restore(oxphp_request_fiber *fiber) {
    oxphp_session_unpark(fiber);

    struct oxphp_session_lifted *lifted = fiber->php_state.session.lifted;
    if (lifted == NULL || lifted->on_thread) {
        return;
    }
    oxphp_session_handler_take(&lifted->ambient);
    oxphp_session_handler_put_copy(&lifted->pin);
    lifted->on_thread = true;

    PS(session_status) = lifted->status;
    PS(mod_data) = lifted->mod_data;
    PS(mod_user_implemented) = lifted->mod_user_implemented;
    PS(mod_user_is_open) = lifted->mod_user_is_open;
    PS(in_save_handler) = lifted->in_save_handler;
}

/* `fiber`'s session has closed, or its request has ended: hand the thread back
 * the configuration it had while the session was parked, unless the request
 * configured a handler of its own since — then that one stays, as it would
 * have on any other request's thread. Called after the slice, with the
 * session's open part long since back on the thread. */
static void oxphp_session_settle(oxphp_request_fiber *fiber) {
    struct oxphp_session_lifted *lifted = fiber->php_state.session.lifted;
    if (lifted == NULL) {
        return;
    }
    fiber->php_state.session.lifted = NULL;
    ZEND_ASSERT(lifted->on_thread);

    oxphp_session_handler drop;
    if (oxphp_session_handler_unchanged(&lifted->pin)) {
        oxphp_session_handler_take(&drop);
        oxphp_session_handler_put(&lifted->ambient);
    } else {
        drop = lifted->ambient;
    }
    oxphp_session_handler pin = lifted->pin;
    efree(lifted);
    oxphp_session_handler_release(&drop);
    oxphp_session_handler_release(&pin);
}

/* Give back whatever session state stands on the thread, which no running
 * request owns. Before a request is admitted or a fiber's session is put back,
 * anything standing there was opened by PHP run outside any request: between
 * two slices the thread carries no request's session, each being taken off it
 * as its request parks. As a request ends or its fiber is torn down, it is that
 * request's: opened by its own end after it released its session, or left by
 * an unwind that did not get as far as releasing it — see
 * oxphp_session_after_slice() and oxphp_scheduler_destroy_active(). Either
 * way, before another request's state is installed: the release runs PHP,
 * which would write into it. A fatal in there is nobody's request to file and is
 * recovered from here, one PHP caught itself included; the cleared frame tells of
 * the other, as it does at the end of a request. */
void oxphp_session_release_orphan(void) {
    if (!oxphp_session_state_present()) {
        return;
    }
    oxphp_vm_stack_mark mark;
    oxphp_window_mark(&mark);
    oxphp_session_release_request_state();
    if (EG(current_execute_data) != mark.execute_data) {
        oxphp_recover_from_bailout(&mark);
    }
    oxphp_recover_from_reported_oom();
}

/* At the end of one of `fiber`'s slices, take its session off the thread. An
 * open one makes it the worker's session holder until it closes. A request that
 * has ended released its own on the way out, but its end runs PHP after that:
 * the destructors putting its ini back can run (assert.callback's, when it is
 * the last request out), and on 8.5 those of the arguments its last fatal's
 * backtrace held. Any of them can call session_start(), so whatever stands is
 * given back here, before oxphp_session_settle() hands the thread another
 * handler: given back after, it would be written and closed through that one,
 * a files session's lock lost for the life of the process, a userland one's
 * state read as the files handler's.
 *
 * Open includes a request parked in its own save handler — reading the store
 * over a hooked connection, say: the module marks a session active before it
 * opens the handler and reads, and marks it none only after the handler has
 * written and closed.
 * SYNC: php-src/ext/session/session.c php_session_initialize() /
 *       php_session_flush() / php_session_abort() */
static void oxphp_session_after_slice(oxphp_fiber_scheduler *sched, oxphp_request_fiber *fiber) {
    bool open = !fiber->completed && oxphp_session_is_open();
    if (fiber->completed) {
        oxphp_session_slot_wait_end(fiber);
        oxphp_session_release_orphan();
    } else if (oxphp_session_state_present()) {
        oxphp_session_park(fiber);
    }
    /* Last, with the thread already clear of the rest of this request's
     * session — but with its output and context still installed, so what these
     * run, the __destruct of a handler they let go of, writes where this
     * request writes. That is where it belongs: every
     * handler let go of here is one this request let go of, its own or the one
     * the thread had before this request configured one of its own. */
    if (open) {
        oxphp_session_lift(fiber);
        sched->session_holder = fiber;
        return;
    }
    if (sched->session_holder == fiber) {
        sched->session_holder = NULL;
    }
    oxphp_session_settle(fiber);
}

/* ─── The session slot ─────────────────────────────────── */

bool oxphp_session_slot_wait_needed(const oxphp_request_fiber *self) {
    /* Inside a request's slice the only session that can be open on the thread
     * is that request's own. */
    if (oxphp_session_is_open()) {
        return false;
    }
    const oxphp_fiber_scheduler *sched = self->owner_sched;
    if (sched->session_holder != NULL && sched->session_holder != self) {
        return true;
    }
    if (sched->session_waiters == (self->session_wait_seq != 0 ? 1u : 0u)) {
        return false;
    }
    for (const oxphp_request_fiber *f = sched->fibers_head; f != NULL; f = f->next) {
        if (f != self && f->session_wait_seq != 0
            && (self->session_wait_seq == 0 || f->session_wait_seq < self->session_wait_seq)) {
            return true;
        }
    }
    return false;
}

bool oxphp_session_slot_held_by_other(const oxphp_request_fiber *self) {
    const oxphp_request_fiber *holder = self->owner_sched->session_holder;
    return holder != NULL && holder != self;
}

void oxphp_session_slot_wait_begin(oxphp_request_fiber *self) {
    if (self->session_wait_seq == 0) {
        self->session_wait_seq = ++self->owner_sched->session_wait_next;
        self->owner_sched->session_waiters++;
    }
}

void oxphp_session_slot_wait_end(oxphp_request_fiber *self) {
    if (self->session_wait_seq != 0) {
        self->session_wait_seq = 0;
        self->owner_sched->session_waiters--;
    }
}

bool oxphp_session_slot_waits_for(const oxphp_request_fiber *waiter,
                                  const oxphp_request_fiber *holder) {
    return waiter->session_wait_seq != 0
           && waiter->owner_sched == holder->owner_sched
           && holder->owner_sched->session_holder == holder;
}

/* Wake the request first in line for the slot as soon as it is free, rather
 * than at its next poll. Each one woken either takes the slot or goes back to
 * waiting, so the walk is bounded by the line as it stood on entry. */
static bool oxphp_session_slot_hand_off(oxphp_fiber_scheduler *sched) {
    bool resumed = false;
    for (uint32_t turns = sched->session_waiters;
         turns > 0 && sched->session_holder == NULL && sched->session_waiters > 0;
         turns--) {
        oxphp_request_fiber *first = NULL;
        for (oxphp_request_fiber *f = sched->fibers_head; f != NULL; f = f->next) {
            if (f->session_wait_seq != 0
                && (first == NULL || f->session_wait_seq < first->session_wait_seq)) {
                first = f;
            }
        }
        if (first == NULL || first->suspend_reason != OXPHP_SUSPEND_SLEEP) {
            break;
        }
        oxphp_fiber_clear_suspend(first);
        oxphp_scheduler_resume_fiber(sched, first, NULL);
        if (first->completed) {
            oxphp_scheduler_finalize_fiber(sched, first);
        }
        resumed = true;
    }
    return resumed;
}

/* ─── Targeted per-fiber request init ──────────────────── */

void oxphp_fiber_init_request_state(void) {
    /* Unlike oxphp_soft_reset(), this does not tear down the output layer: it
     * resets only the per-request cells standing on the thread, which every
     * parked request has taken its own share of. Safe to call while other
     * fibers are suspended with their state saved.
     *
     * The request's input — its superglobals and its body — is not built here:
     * that runs inside the request's own fiber, because reading the body runs
     * the application's error handler. See oxphp_fiber_loop_handler(). */

    /* Clear SAPI headers for this new request. Through sapi_header_op rather
     * than zend_llist_clean: the server keeps the list the response is built
     * from, and only the engine's delete-all reaches that one too. headers_sent
     * is cleared first because sapi_header_op refuses to touch headers while it
     * is set, warning that they have already gone out. */
    SG(headers_sent) = 0;
    sapi_header_op(SAPI_HEADER_DELETE_ALL, NULL);
    /* sapi_send_headers() allocates this and hands it over to the request; only
     * sapi_deactivate_destroy() gives it back, and that runs once per worker
     * rather than once per request. Released here for the same reason the list
     * above is: what the engine hands a request is this reset's to return. A
     * request that sends no Content-Type of its own gets a fresh one every
     * time, so leaving it costs the worker one string per such request. */
    if (SG(sapi_headers).mimetype) {
        efree(SG(sapi_headers).mimetype);
        SG(sapi_headers).mimetype = NULL;
    }
    SG(sapi_headers).http_response_code = 200;
    SG(sapi_headers).send_default_content_type = 1;
    /* A header callback a destructor or save handler registered after the
     * release ahead of this one, with the headers of a parked request standing
     * unsent, is nobody's: dropped unrun, as a resume's install drops one, and
     * what it holds stays until the worker exits. */
#if PHP_VERSION_ID >= 80600
    SG(send_header_fcc) = empty_fcall_info_cache;
#else
    ZVAL_UNDEF(&SG(callback_func));
#endif

    /* Re-read cookies from the new request data */
    if (sapi_module.read_cookies) {
        SG(request_info).cookie_data = sapi_module.read_cookies();
    }

    /* What PHP the worker ran outside any request leaves in these cells is not
     * the arriving request's — the tick's discard of a pending exception, ahead
     * of oxphp_bridge_prepare_request(), is such PHP too. */
    oxphp_reset_request_cells();

    oxphp_error_state_clear();
}

/* Clear the error state the request before left on the thread, so that what
 * runs next does not read it as its own: the last error, which error_get_last()
 * hands a shutdown function deciding whether what it closes died; the connection
 * status; the error mode, which a fatal inside `new PDO()` or the like leaves
 * raised, never reaching the restore that ends its window; and from 8.6 what
 * stream_last_errors() reports, with the operations a bailout left open. PHP
 * clears these as a request starts or ends, neither of which a worker reaches
 * between requests.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 main/main.c php_request_startup(),
 *       php_request_shutdown(); Zend/zend_execute_API.c init_executor();
 *       8.6.1 main/streams/streams.c php_shutdown_stream_hashes() */
void oxphp_error_state_clear(void) {
    PG(connection_status) = PHP_CONNECTION_NORMAL;
    if (PG(last_error_message)) {
        zend_string_release(PG(last_error_message));
        PG(last_error_message) = NULL;
    }
    if (PG(last_error_file)) {
        zend_string_release(PG(last_error_file));
        PG(last_error_file) = NULL;
    }
    PG(last_error_type) = 0;
    PG(last_error_lineno) = 0;
    zend_replace_error_handling(EH_NORMAL, NULL, NULL);
#if PHP_VERSION_ID >= 80600
    php_stream_error_state_cleanup();
#endif
}

/* ─── Execution deadlines ──────────────────────────────── */

/* max_execution_time, per request, on a worker that runs several at once.
 *
 * The engine keeps one timer per thread and arms it for the whole of a request,
 * which a worker multiplexing requests on its thread does not have: a request
 * taken while another is parked would run on whatever is left of the other's
 * timer, and the timer firing would end whichever request happened to be running
 * and raise the timeout bit in that one's connection status. So every request
 * keeps its own deadline, counted in wall time from when it was taken — as the
 * engine's timer is, on the builds that have one per thread — and the thread's
 * timer is armed with what is left of it only for as long as that request runs:
 * from the switch into it until it parks or completes. Between slices the timer
 * is not armed, so it can only ever fire into the request it was armed for.
 *
 * A deadline that passes while its request is parked is delivered when the
 * request next runs, and ends it as soon as the call it was parked in returns:
 * the request comes back to its own state, with its own connection status, and
 * is ended there as the engine would have ended it. Delivering it earlier would
 * mean waking the request wherever it waits. The one resume that delivers
 * nothing is the server's own cancellation of a parked request (a recycle, a
 * drain past its deadline): that cancellation ends it, and the spent limit is
 * dropped rather than left pending through the cancellation's bailout.
 *
 * Only on builds with ZEND_MAX_EXECUTION_TIMERS — what configure picks by default
 * for a thread-safe build on Linux or FreeBSD — where the timer is the thread's
 * own. Elsewhere the worker keeps the one timer it has
 * always had, armed when the worker takes a request with nothing else running. */
#ifdef ZEND_MAX_EXECUTION_TIMERS

/* The request whose slice is running on this thread: the one the timer is armed
 * for, when it is armed. NULL between slices and outside the serve loop. */
static __thread oxphp_request_fiber *oxphp_timer_owner = NULL;

/* Raised by the engine's timeout handler, which runs in signal context, and
 * lowered whenever a deadline is armed. What tells a deadline the engine has
 * already answered from one whose signal never arrived — see
 * oxphp_exec_timer_leave(). */
static __thread volatile sig_atomic_t oxphp_timer_fired = 0;

static void (*oxphp_next_on_timeout)(int seconds) = NULL;

static void oxphp_on_timeout(int seconds) {
    oxphp_timer_fired = 1;
    if (oxphp_next_on_timeout) {
        oxphp_next_on_timeout(seconds);
    }
}

/* The clock the engine's timer counts on.
 *
 * SYNC: php-src Zend/zend_max_execution_timer.c ZEND_MAX_EXECUTION_TIMERS_CLOCK */
#ifdef __FreeBSD__
# define OXPHP_EXEC_TIMER_CLOCK CLOCK_MONOTONIC
#else
# define OXPHP_EXEC_TIMER_CLOCK CLOCK_BOOTTIME
#endif

static uint64_t oxphp_exec_now_ns(void) {
    struct timespec ts;
    clock_gettime(OXPHP_EXEC_TIMER_CLOCK, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* The deadline a limit of `seconds` sets from now. 0 for no deadline: the engine
 * arms nothing for a limit of zero or less, nor for one past 999999999 seconds,
 * which it disarms instead of passing to the kernel. */
static uint64_t oxphp_exec_deadline_after(zend_long seconds) {
    if (seconds <= 0 || seconds > 999999999) {
        return 0;
    }
    return oxphp_exec_now_ns() + (uint64_t)seconds * 1000000000ULL;
}

/* Arm the thread's timer to fire in `ns` nanoseconds, or disarm it for 0. `left`,
 * when given, receives what the timer had left before the call: zero when it was
 * not armed, or had already fired. Nanoseconds rather than the engine's whole
 * seconds, because what is left of a deadline is rarely a whole number of them.
 *
 * SYNC: php-src Zend/zend_max_execution_timer.c zend_max_execution_timer_settime() */
static void oxphp_exec_timer_set(uint64_t ns, struct itimerspec *left) {
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    if (left) {
        memset(left, 0, sizeof(*left));
    }
    /* Not created yet, or already deleted. */
    if (!EG(pid)) {
        return;
    }
    its.it_value.tv_sec = (time_t)(ns / 1000000000ULL);
    its.it_value.tv_nsec = (long)(ns % 1000000000ULL);
    /* The result is not checked, though the engine raises a fatal error on it.
     * timer_settime() fails only for a timer this thread does not have — not
     * created yet or already deleted, which the check above rules out, or
     * created in the parent of a forked child, where there is nothing to arm —
     * or for a nanosecond field out of range, which the division rules out. A
     * fatal error raised from here, between two requests' slices, would have no
     * request to end. */
    timer_settime(EG(max_execution_timer_timer), 0, &its, left);
}

/* A new request on `fiber`: its limit is the one every request starts with, and
 * its deadline counts from now. */
static void oxphp_exec_timer_begin(const oxphp_fiber_scheduler *sched,
                                   oxphp_request_fiber *fiber) {
    fiber->timeout_seconds = sched->timeout_baseline;
    fiber->exec_deadline_ns = oxphp_exec_deadline_after(sched->timeout_baseline);
    fiber->exec_timeout_due = false;
}

/* About to switch into `fiber`, with its state already installed. */
static void oxphp_exec_timer_enter(oxphp_request_fiber *fiber) {
    /* What the engine names in its fatal, and what it disarms on when the limit
     * is changed — this request's, not the last one to change it. */
    EG(timeout_seconds) = fiber->timeout_seconds;
    oxphp_timer_fired = 0;
    /* A timeout raised while no request was running is none of theirs: leave
     * hands a request's own back to it as due, so one still raised here came
     * from no deadline of this request. */
    zend_atomic_bool_store_ex(&EG(timed_out), false);

    if (fiber->exec_timeout_due || fiber->exec_deadline_ns != 0) {
        uint64_t now = oxphp_exec_now_ns();
        if (fiber->exec_timeout_due || now >= fiber->exec_deadline_ns) {
            fiber->exec_timeout_due = false;
            fiber->exec_deadline_ns = 0;
            if (fiber->drain_kill) {
                /* Resumed only to be cancelled: a recycle or a shutdown got
                 * there first, and the suspend point bails out of its wait
                 * before the request runs another opcode. Fired here, the
                 * timeout would still be pending after that bailout and end the
                 * request's first shutdown function instead, skipping the rest.
                 * The cancellation stands, the shutdown functions run, and with
                 * the limit spent they run without one. */
            } else {
                /* Out of time before it runs: fire now, as the engine's handler
                 * does, so the first thing the request does is end. The timeout
                 * bit lands in its own connection status, which is the one
                 * installed.
                 *
                 * SYNC: php-src Zend/zend_execute_API.c zend_timeout_handler(), ZTS */
                if (zend_on_timeout) {
                    zend_on_timeout(EG(timeout_seconds));
                }
                zend_atomic_bool_store_ex(&EG(timed_out), true);
                zend_atomic_bool_store_ex(&EG(vm_interrupt), true);
            }
        } else {
            oxphp_exec_timer_set(fiber->exec_deadline_ns - now, NULL);
        }
    }

    oxphp_timer_owner = fiber;
}

/* Back from `fiber`, which has parked or completed, before anything else runs. */
static void oxphp_exec_timer_leave(oxphp_request_fiber *fiber) {
    oxphp_timer_owner = NULL;

    const bool armed = fiber->exec_deadline_ns != 0;
    struct itimerspec left;
    memset(&left, 0, sizeof(left));
    if (armed) {
        oxphp_exec_timer_set(0, &left);
    }

    if (zend_atomic_bool_load_ex(&EG(timed_out))) {
        /* Ran out and parked before the engine got to answer it. Taken off the
         * thread, where the next request to run would answer it instead, and
         * delivered when this one runs again. vm_interrupt is left alone: other
         * reasons share it, and one raised for nothing costs a pass through
         * the interrupt handler. */
        zend_atomic_bool_store_ex(&EG(timed_out), false);
        fiber->exec_deadline_ns = 0;
        fiber->exec_timeout_due = true;
    } else if (!armed || left.it_value.tv_sec != 0 || left.it_value.tv_nsec != 0) {
        /* Nothing armed, or still counting: the deadline stands. */
    } else if (oxphp_timer_fired) {
        /* Fired and answered. */
        fiber->exec_deadline_ns = 0;
    } else {
        /* Fired while the timer was being disarmed, and the signal never came:
         * a kernel may drop the signal of a timer that is set again after the
         * signal was queued, so the engine never heard of it. (One that does
         * not drop it delivers it on the way out of timer_settime(), and the
         * engine's handler raises EG(timed_out) as well as the flag, so the
         * first branch catches it, not the one above.) Delivered when the
         * request runs again. */
        fiber->exec_deadline_ns = 0;
        fiber->exec_timeout_due = true;
    }
}

void oxphp_fiber_time_limit_changed(void) {
    oxphp_request_fiber *fiber = oxphp_timer_owner;
    if (fiber == NULL) {
        /* Changed outside every request — by a save handler or a destructor the
         * scheduler runs between them. Such code runs without a deadline, and
         * the engine has just armed the timer, which would otherwise fire into
         * whichever request runs next. */
        oxphp_exec_timer_set(0, NULL);
        return;
    }
    /* The engine has armed the timer for the new limit already; this keeps the
     * deadline it started, for the slices after this one. */
    fiber->timeout_seconds = EG(timeout_seconds);
    fiber->exec_deadline_ns = oxphp_exec_deadline_after(EG(timeout_seconds));
    oxphp_timer_fired = 0;
}

void oxphp_fiber_time_limit_put_back(void) {
    /* The engine has stopped the timer and armed nothing, as it does once a
     * request has ended. Here the request the timer counts for is still ending,
     * and what is left of that is its own: the rest of the pass can run a
     * destructor — assert.callback's callback dropped — and the report of an
     * exception one throws. So its limit and deadline go back on the timer,
     * whichever directive comes first in the set. A deadline already past is
     * dropped, as the engine dropped any timeout it had raised: left standing
     * with nothing armed, this request's next park would read the stopped timer
     * as one that fired. */
    oxphp_request_fiber *fiber = oxphp_timer_owner;
    if (fiber == NULL) {
        return;
    }
    EG(timeout_seconds) = fiber->timeout_seconds;
    const uint64_t now = oxphp_exec_now_ns();
    if (fiber->exec_deadline_ns > now) {
        oxphp_timer_fired = 0;
        oxphp_exec_timer_set(fiber->exec_deadline_ns - now, NULL);
    } else {
        fiber->exec_deadline_ns = 0;
    }
}

void oxphp_scheduler_own_execution_timer(oxphp_fiber_scheduler *sched) {
    sched->timeout_baseline = EG(timeout_seconds);
    oxphp_timer_owner = NULL;
    /* The timer the request startup armed for the boot script would fire into
     * whichever request is running when it runs out. Stopped directly, because
     * zend_unset_timeout() stops it only while the limit is not zero: with
     * max_input_time set, request startup arms the timer for that, and a
     * max_execution_time of zero then sets the limit to zero at the start of the
     * script without stopping it — a worker with no limit at all would still
     * have a request ended max_input_time after its boot. */
    oxphp_exec_timer_set(0, NULL);
    zend_atomic_bool_store_ex(&EG(timed_out), false);
}

void oxphp_scheduler_release_execution_timer(const oxphp_fiber_scheduler *sched) {
    /* What runs after the loop — the worker script's own code past the call
     * that served, or its shutdown when a fatal error has ended the loop — is a
     * script again, under the limit the requests started with, counted from
     * here. Stopped first rather than assumed stopped: the engine's call arms
     * the timer for a limit above zero but leaves it as it is for a zero one,
     * so a worker with no limit would otherwise keep whatever deadline was armed
     * when the loop ended. */
    oxphp_exec_timer_set(0, NULL);
    zend_set_timeout(sched->timeout_baseline, /* reset_signals */ 0);
}

static void oxphp_exec_timer_minit(void) {
    if (!oxphp_next_on_timeout) {
        oxphp_next_on_timeout = zend_on_timeout;
        zend_on_timeout = oxphp_on_timeout;
    }
}

#else /* !ZEND_MAX_EXECUTION_TIMERS */

static inline void oxphp_exec_timer_begin(const oxphp_fiber_scheduler *sched,
                                          oxphp_request_fiber *fiber) {
    (void)sched;
    (void)fiber;
}
static inline void oxphp_exec_timer_enter(oxphp_request_fiber *fiber) { (void)fiber; }
static inline void oxphp_exec_timer_leave(oxphp_request_fiber *fiber) { (void)fiber; }
void oxphp_fiber_time_limit_changed(void) {}
void oxphp_fiber_time_limit_put_back(void) {}
void oxphp_scheduler_own_execution_timer(oxphp_fiber_scheduler *sched) { (void)sched; }
void oxphp_scheduler_release_execution_timer(const oxphp_fiber_scheduler *sched) { (void)sched; }
static inline void oxphp_exec_timer_minit(void) {}

#endif /* ZEND_MAX_EXECUTION_TIMERS */

/* ─── Start / Resume / Finalize ────────────────────────── */

/* Hand a NEW request to `fiber` — either a fresh fiber whose coroutine starts at
 * its entry point, or a recycled one whose looping coroutine is parked at the
 * bottom of its loop waiting for the next request.
 *
 * Restores NOTHING from fiber->php_state, and holding that is why this is a
 * separate operation from resume: the snapshot describes a request that
 * SUSPENDED, while a fiber reaches the free list by COMPLETING one, so a
 * recycled fiber's copy belongs to nothing that is still running. Everything the
 * new request needs is already installed by the caller's per-request prep
 * (oxphp_soft_reset on the fast path, oxphp_bridge_prepare_request +
 * oxphp_fiber_init_request_state on the event-loop path), and the engine carries
 * the Zend side across the switch itself.
 *
 * Resuming a genuinely suspended fiber is oxphp_scheduler_resume_fiber(). */
void oxphp_scheduler_start_fiber(oxphp_fiber_scheduler *sched, oxphp_request_fiber *fiber) {
    /* Running out of memory in what the thread ran since the last slice is not
     * this request's — see oxphp_recover_from_reported_oom(). */
    oxphp_recover_from_reported_oom();

    /* Both paths into a request meet here, after anything the worker ran
     * between two requests that could have moved the thread or set a mask, a
     * locale, an mbstring setting or a time zone. */
    oxphp_settings_to_floor();

    if (!sched->first_started) {
        sched->first_started = true;
        if (oxphp_bridge_get_runtime_hooks()[0] != '\0') {
            sched->first_alone = fiber;
        }
    }

    sched->current = fiber;

    void *saved_stack_base = EG(stack_base);
    void *saved_stack_limit = EG(stack_limit);
    oxphp_fiber_install_stack_limits(fiber);

    oxphp_exec_timer_begin(sched, fiber);
    oxphp_exec_timer_enter(fiber);
    oxphp_fiber_enter(fiber, NULL);
    oxphp_exec_timer_leave(fiber);

    EG(stack_base) = saved_stack_base;
    EG(stack_limit) = saved_stack_limit;
    sched->current = NULL;
    oxphp_installed_fiber = fiber;

    /* Before the early return below, so a request that ends in its first slice
     * stops holding the worker as well. */
    oxphp_session_after_slice(sched, fiber);

    if (fiber->completed) {
        /* Handler completed without suspending */
        oxphp_url_rewriter_release();
        return;
    }

    /* Fiber suspended — snapshot its PHP state */
    oxphp_fiber_save_php_state(fiber);
}

/* Off the thread first; oxphp_serve_loop_free_shutdown_functions() says why. */
static void oxphp_fiber_release_shutdown_functions(void) {
    HashTable *shutdown_functions = BG(user_shutdown_function_names);
    if (shutdown_functions != NULL) {
        BG(user_shutdown_function_names) = NULL;
        zend_hash_destroy(shutdown_functions);
        FREE_HASHTABLE(shutdown_functions);
    }
}

/* Let go of what stands on the thread before the state of a request is put on
 * it, be it a new one or one a resume brings back. What stands belongs to no
 * request that is still running — one that parked took its own with it — but
 * ending a request does not always empty a slot: PHP the request runs after its
 * output buffers are ended, its session write and the destructors after it, can
 * open a buffer again.
 *
 * Every step can run a destructor. Run here, with nothing of that request
 * installed, what one writes or sends lands in no request's response; run during
 * the install, it would land in that request's, its headers sent ahead of its
 * own code. The shutdown list goes last, so it takes the registrations made by
 * the destructors the steps before it ran; what else they leave is the caller's
 * to look for, see oxphp_fiber_release_between_requests(). */
static void oxphp_fiber_release_what_stands(void) {
    oxphp_fiber_release_header_callback();
    oxphp_end_request_superglobals();
    oxphp_release_foreign_input();
    oxphp_output_handlers_release();
#if PHP_VERSION_ID >= 80500
    oxphp_fatal_backtrace_release();
#endif
    oxphp_tick_functions_release_unowned();
    oxphp_fiber_release_shutdown_functions();
}

/* Drops what stands in EG(exception) before the scheduler admits or resumes a
 * request, recovering from a fatal that a destructor the drop runs raises.
 * Unguarded, that fatal would end the serve loop and every request the worker
 * holds. The worker carries on instead, as it does after the fatal of a
 * deferred drain in the tick: the fatal is nobody's, and the recovery takes the
 * destructed flag it put on every live object back off them. Logged, because
 * nothing else would say it happened. */
static void oxphp_scheduler_drop_exception(void) {
    if (EXPECTED(EG(exception) == NULL)) {
        return;
    }
    oxphp_vm_stack_mark mark;
    oxphp_window_mark(&mark);
    if (!oxphp_serve_loop_drop_exception(&mark)) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "oxphp: worker %d: a fatal error ended the drop of an exception "
                 "thrown where no request or task was running to catch it",
                 oxphp_bridge_get_worker_id());
        if (sapi_module.log_message != NULL) {
            sapi_module.log_message(msg, OXPHP_LOG_SERVER);
        }
    }
    /* Ahead of the output of the request about to resume, whose own handler would
     * be taken for the one a fatal left running. */
    oxphp_recover_from_reported_oom();
}

/* How often a release is gone back to, after a fatal in a destructor it ran or for
 * what one left. */
#define OXPHP_RELEASE_ROUNDS 4

/* Run `release`, which lets go of what belongs to no request, on the scheduler's
 * own frame. A fatal in a destructor it runs is nobody's, and unguarded would end
 * the serve loop and every request the worker holds. The release takes each thing
 * off the thread before it lets go of it, so run again it goes on past that
 * one; bounded, since a destructor can leave another in its place. */
void oxphp_fiber_release_unowned(void (*release)(void)) {
    oxphp_vm_stack_mark mark;
    oxphp_window_mark(&mark);
    volatile bool done = false;
    for (volatile int round = 0; !done && round < OXPHP_RELEASE_ROUNDS; round++) {
        zend_try {
            release();
            done = true;
        } zend_catch {
            oxphp_recover_from_bailout(&mark);
        } zend_end_try();
        oxphp_recover_from_reported_oom();
    }
}

/* What stands ahead of a worker's first request, short of its superglobals and
 * its output buffers: those are the boot script's, which the first request takes
 * over. The script's shutdown functions and tick functions are off the thread or
 * kept apart by then (oxphp_scheduler_own_registrations()), so any that stand
 * were registered since, by PHP the worker ran with no request current. */
static void oxphp_fiber_release_beside_boot(void) {
    oxphp_fiber_release_header_callback();
    oxphp_release_foreign_input();
#if PHP_VERSION_ID >= 80500
    oxphp_fatal_backtrace_release();
#endif
    oxphp_tick_functions_release_unowned();
    oxphp_fiber_release_shutdown_functions();
}

static bool oxphp_request_symbols_stand(void) {
    for (size_t i = 0; i < OXPHP_SYMBOL_GLOBAL_COUNT; i++) {
        if (zend_hash_str_exists(&EG(symbol_table), oxphp_symbol_global_names[i].name,
                                 oxphp_symbol_global_names[i].len)) {
            return true;
        }
    }
    return false;
}

/* Does anything stand that the releases let go of? One of them can run a
 * destructor that leaves it where they have already been: an error of the fatal
 * class leaves a backtrace even when an error handler takes it over.
 * `boot_stands`: the boot script's superglobals and output buffers do, and are
 * not theirs. */
static bool oxphp_fiber_unowned_stands(bool boot_stands) {
    if (oxphp_session_state_present()) {
        return true;
    }
#if PHP_VERSION_ID >= 80600
    if (ZEND_FCC_INITIALIZED(SG(send_header_fcc))) {
        return true;
    }
#else
    if (!Z_ISUNDEF(SG(callback_func))) {
        return true;
    }
#endif
#if PHP_VERSION_ID >= 80500
    if (!Z_ISUNDEF(EG(last_fatal_error_backtrace))) {
        return true;
    }
#endif
    if (BG(user_shutdown_function_names) != NULL || oxphp_tick_functions_unowned_stand()) {
        return true;
    }
    if (boot_stands) {
        return false;
    }
    if (OG(active) != NULL) {
        return true;
    }
    return oxphp_request_symbols_stand();
}

/* Let go of what stands on the thread ahead of a request, a new one or one a
 * resume brings back, with no request's state on it: every request took its own
 * with it as it parked or let go of it as it ended, so whatever is left belongs to
 * nobody. Letting go of it runs PHP — save handlers, filters, destructors — so
 * this goes before the request's response is set up or put back: after that their
 * output would land in it, an oxphp_finish_request() from one would answer that
 * request, and a fatal in one would fail it. Again for what that PHP leaves in its
 * turn, which would reach the request the same way; bounded, since it can leave
 * something every time. */
void oxphp_fiber_release_between_requests(const oxphp_fiber_scheduler *sched) {
    const bool boot_stands = !sched->first_started;
    int round = 0;
    do {
        oxphp_session_release_orphan();
        oxphp_fiber_release_unowned(boot_stands ? oxphp_fiber_release_beside_boot
                                                : oxphp_fiber_release_what_stands);
        /* zend_call_function() returns on sight of a pending exception without
         * calling anything, so a new request's handler would never be reached,
         * and a fiber resumed with one standing takes it as thrown by the call it
         * parked in. */
        oxphp_scheduler_drop_exception();
    } while (oxphp_fiber_unowned_stands(boot_stands) && ++round < OXPHP_RELEASE_ROUNDS);
}

void oxphp_scheduler_resume_fiber(oxphp_fiber_scheduler *sched, oxphp_request_fiber *fiber, zval *value) {
    /* Before sched->current is set, so that what this runs writes into no
     * request. */
    oxphp_fiber_release_between_requests(sched);
    oxphp_session_restore(fiber);

    sched->current = fiber;

    /* Restore fiber's PHP state (superglobals, SAPI headers, Rust TLS) */
    oxphp_fiber_restore_php_state(fiber);
    /* Again, past the install, which can run a destructor of its own: one an
     * ini handler drops as it puts a directive back. The resumed request's
     * output is installed by now, so what the dropped exception's destructor
     * writes lands in its response; left standing, the exception would unwind
     * the request instead. */
    oxphp_scheduler_drop_exception();

    /* Past the last step above that can run user code with no request current —
     * the save handler a session lets go of, a destructor an ini handler drops
     * as it puts a directive back — and before this fiber is made current:
     * running out of memory in any of it, or in what the thread ran since the
     * last slice, is not this request's. See oxphp_recover_from_reported_oom(). */
    oxphp_recover_from_reported_oom();

    oxphp_current_fiber = fiber;

    void *saved_stack_base = EG(stack_base);
    void *saved_stack_limit = EG(stack_limit);
    oxphp_fiber_install_stack_limits(fiber);

    /* The hard drain's kick is one raise of the thread's interrupt, and PHP run
     * on the scheduler's frame — the releases above — passes it on there. Raised
     * again for every request resumed past the deadline, so none runs on with
     * nothing to end it, until its own unwind has been reached by one. */
    if (fiber->request_cancel_ptr != NULL
        && fiber->cancel_delivered != OXPHP_UNWOUND_HARD
        && oxphp_bridge_is_drain_hard()) {
        zend_atomic_bool_store_ex(&EG(vm_interrupt), true);
    }

    /* Past everything above that can recover from a fatal of its own, which
     * would lower it. */
    oxphp_swallowed_fatal_unpark(fiber);
    oxphp_exec_timer_enter(fiber);
    oxphp_fiber_enter(fiber, value);
    oxphp_exec_timer_leave(fiber);

    EG(stack_base) = saved_stack_base;
    EG(stack_limit) = saved_stack_limit;
    oxphp_current_fiber = NULL;
    sched->current = NULL;
    oxphp_installed_fiber = fiber;

    oxphp_session_after_slice(sched, fiber);

    if (!fiber->completed) {
        /* Suspended again — re-snapshot its PHP state */
        oxphp_fiber_save_php_state(fiber);
    } else {
        oxphp_url_rewriter_release();
    }
}

/* Drop the request's superglobals, the symbol-table entries included. What a
 * worker leaves standing is what the next request reads as its own until its
 * rebuild gets to each name, and what anything running in the gap reads too —
 * a destructor the deferred promise drain or a GC pass reaches. None of that
 * belongs to the request that has ended, and there is no reading of it that
 * would be right. The next request builds its own from nothing, inside its own
 * fiber.
 *
 * $_ENV keeps its entry — it describes the process rather than the request in
 * worker mode, a .env loader writes it at a boot that never runs again — which
 * is what the name list leaving it out is for. Its slot is skipped below for
 * the same reason, and the rebuild leaves it alone too: while the disarm holds
 * nothing would build it again, and ext/filter reads INPUT_ENV out of it.
 *
 * The slots are emptied rather than undefined. IS_UNDEF is not a resting state
 * for these: it only rewrites the type word, so the value goes on naming the
 * array just freed, and the engine reads two of these slots without asking the
 * type first — php_auto_globals_create_request() merges Z_ARRVAL of GET, POST
 * and COOKIE with no check at all. That callback is armed for the whole gap
 * between two requests, and PHP does run in that gap; anything there compiling a
 * file that names $_REQUEST fires it. The immutable empty array is
 * free — nothing to allocate, nothing to release, and every reader finds an
 * array with nothing in it, which is the truth between requests.
 *
 * Emptied before the array is let go of, because letting go of it runs the
 * destructors of what it holds: one that ends in a fatal leaves the slot empty
 * rather than naming an array half destroyed, its values already freed, for
 * whatever reads the slot before this runs again from finalize. The
 * symbol-table entries are safe the same way: the engine clears a bucket before
 * it destroys its value.
 * SYNC: php-src/Zend/zend_hash.c _zend_hash_del_el_ex(), zend_array_destroy() */
static void oxphp_end_request_superglobals(void) {
    for (size_t i = 0; i < OXPHP_SYMBOL_GLOBAL_COUNT; i++) {
        zend_hash_str_del(&EG(symbol_table),
                          oxphp_symbol_global_names[i].name,
                          oxphp_symbol_global_names[i].len);
    }
    /* Past the destructors the loop runs: one can load the first file that names
     * $_REQUEST. */
    oxphp_latch_request_autoglobal();
    oxphp_request_autoglobal()->armed = true;
    for (int i = 0; i < 6; i++) {
        if (i == TRACK_VARS_ENV) {
            continue;
        }
        zval held;
        ZVAL_COPY_VALUE(&held, &PG(http_globals)[i]);
        ZVAL_EMPTY_ARRAY(&PG(http_globals)[i]);
        zval_ptr_dtor_nogc(&held);
    }
}

static bool oxphp_request_superglobals_stand(void) {
    if (oxphp_request_symbols_stand()) {
        return true;
    }
    for (int i = 0; i < 6; i++) {
        if (i != TRACK_VARS_ENV && Z_TYPE(PG(http_globals)[i]) == IS_ARRAY
            && zend_hash_num_elements(Z_ARRVAL(PG(http_globals)[i])) > 0) {
            return true;
        }
    }
    return false;
}

/* The promises a request's end left to finalize. On the scheduler's own frame,
 * where a fatal in a destructor this runs would end the serve loop and every
 * request the worker holds. One pass: a bailout is held back until the cleanup
 * has gone through all of them. */
static void oxphp_finalize_promises(const oxphp_request_fiber *fiber) {
    oxphp_vm_stack_mark mark;
    oxphp_window_mark(&mark);
    zend_try {
        oxphp_bridge_cleanup_promises_for_fiber(fiber->fiber_id);
    } zend_catch {
        oxphp_recover_from_bailout(&mark);
    } zend_end_try();
    oxphp_recover_from_reported_oom();
    oxphp_scheduler_drop_exception();
}

void oxphp_scheduler_finalize_fiber(oxphp_fiber_scheduler *sched, oxphp_request_fiber *fiber) {
    /* Precondition: this fiber's coroutine is parked at the bottom of its
     * request loop. Finalize both sends the response and recycles the fiber, and
     * oxphp_scheduler_start_fiber hands the next request straight to that park
     * point installing nothing, so finalizing one that is suspended mid-request
     * would drop a new request onto a fiber whose own is still live. Every
     * caller reaches here under `if (fiber->completed)`, so this only pins a
     * guarantee the callers already give — and only in a debug build, since
     * ZEND_ASSERT is ZEND_ASSUME once ZEND_DEBUG is off. The FFI-driven recycle
     * in oxphp_async_sched_release has no such caller discipline and carries a
     * real runtime guard instead. */
    ZEND_ASSERT(fiber->completed);

    /* Track per-fiber handler failure in scheduler-level counter. Three
     * outcomes are neutral for it — neither incrementing nor resetting, because
     * they say nothing either way about whether this worker can still serve:
     *
     * A drain kill is an administrative unwind, not a handler defect (3+ of
     * them would error-exit the worker mid-drain, destroying still-live
     * ordinary requests). Set by the sweep below for suspended fibers and by
     * the interrupt handler for running ones.
     *
     * Any other cancellation is the same thing outside a drain: the server
     * ended the request — the client hung up, the deadline passed, a supervisor
     * gave up. A dependency gone slow turns every request into one of those,
     * and rotating the pool through it helps nobody.
     *
     * An uncaught exception is an application outcome: it unwound cleanly, the
     * request has its 500, and the engine is where it was. Counting it would
     * make a dependency failing on every request rotate the pool three requests
     * at a time, and would hand any client a way to do the same by posting a
     * body over max_input_vars to an application whose error handler throws —
     * that exception reaches the same arm, ahead of the handler call.
     *
     * What is left is what the breaker is for: a request that came apart
     * (bailout, OOM, a fiber that would not start) did not finish its own work,
     * and the server was not the one cutting it short — and a bailout leaves
     * engine state the next request on this worker inherits besides. */
    if (fiber->drain_kill || fiber->cancelled) {
        /* neutral */
    } else if (fiber->handler_failed) {
        /* Ahead of the throw: the two are not exclusive. An uncaught exception
         * raises handler_threw and then keeps running inside the same arm —
         * capturing the exception for the root span formats its trace in
         * userland, which can exhaust memory_limit and re-raise, arriving in
         * the zend_catch below as a bailout on a request that had already
         * thrown. That is a request that came apart, and reading the throw
         * first would file it as neutral for as long as the application kept
         * doing it. drain_kill stays ahead of both: the drain unwind IS a
         * bailout, so it reaches here with handler_failed up, and it has to
         * keep winning — and so does a cancellation, for the same reason. */
        sched->consecutive_errors++;
        /* The only account of this a worker retired here would otherwise leave
         * is the recycle counter going up: a bailout says nothing on its way
         * past, so three of them can rotate the pool with the log empty. Warn
         * level (php_log_err is warn on the Rust side), one line per counted
         * failure rather than one per trip, because the run-up is what says
         * whether the three were one fault or three. */
        char msg[192];
        /* Named, because a pool is many of these and the count is per worker:
         * without the id, three lines are indistinguishable from one worker
         * failing three times and three workers failing once each — and only the
         * first of those retires anything. Nothing else in the line carries the
         * worker, and the log format the server writes does not add it. */
        snprintf(msg, sizeof(msg),
                 "oxphp: worker %d request failed (%s) — %d in a row",
                 oxphp_bridge_get_worker_id(),
                 fiber->failure_source ? fiber->failure_source : "source not recorded",
                 sched->consecutive_errors);
        /* Straight to the SAPI's logger rather than through php_log_err(). That
         * one builds its line with emalloc when error_log names a file, and this
         * arm runs before the request's memory is released — an out-of-memory is
         * one of the failures counted here, so the line would trip the limit
         * again and bail out of a function that has not yet answered the request
         * nor torn the scheduler down. It also has to land where the operator is
         * told to look: with error_log set, php_log_err writes to that file and
         * the server log never sees it. */
        if (sapi_module.log_message != NULL) {
            sapi_module.log_message(msg, OXPHP_LOG_SERVER);
        }
    } else if (fiber->handler_threw) {
        /* neutral */
    } else {
        sched->consecutive_errors = 0;
    }
    /* Increment moved to request-start path (oxphp_scheduler_create_fiber
     * for the fast path; oxphp_scheduler_tick's new-request branch for
     * the event-loop path) so PHP-side requestCount() observes the
     * current request's index, not the previous count. */

    /* Cancel + drain async promises owned by THIS fiber before the response
     * is sent. Must be per-fiber: the thread-local promise maps are shared by
     * every fiber multiplexed on this worker thread, and a thread-wide drain
     * here would steal sibling fibers' live promises (their awaits would then
     * time out despite the tasks succeeding). The fiber's end has done this
     * already, inside the fiber and where a fatal is the request's (see
     * oxphp_fiber_late_release()); this is for a fiber that never reached its
     * end and for a promise a destructor there dispatched. */
    if (UNEXPECTED(oxphp_bridge_fiber_owns_promises(fiber->fiber_id))) {
        oxphp_finalize_promises(fiber);
    }

    /* Release what this request's body parses left behind — their uploaded-file
     * temp files and their buffered bodies — and the php://input streams it
     * opened, which go first: they read those bodies through a bare pointer.
     * Before the response rather than after only because everything else this
     * function does to end the request is grouped this way; nothing in the
     * response reads any of them. Each close can run a filter's onClose(), with
     * no request current. Until the parses are taken off the fiber, what one
     * opens is still this request's and joins the lists released here; after
     * that it belongs to no request and is released last. */
    oxphp_close_input_handles(&fiber->input_handles);
    oxphp_installed_fiber = NULL;
    oxphp_release_superseded_parses(&fiber->superseded_parses, oxphp_owned_body_res,
                                    SG(rfc1867_uploaded_files));
    oxphp_release_request_post_state();
    oxphp_release_foreign_input();

    /* Send the HTTP response via Rust (same as worker_send_callback) */
    oxphp_bridge_worker_send_response();

    /* Drop the fiber's Rust TLS slot (RESPONSE, EARLY_TX, REQUEST_DATA).
     * Must happen AFTER send_response since the response reads from RESPONSE TLS. */
    oxphp_bridge_fiber_drop_ctx(fiber->fiber_id);

    /* Its superglobals, which its fiber has dropped already unless it never
     * reached its end or a destructor that ran there put something back. And
     * what ext/filter keeps beside them, as large as the form the request was
     * sent: the serve loop reads the heap once no request is in flight, to
     * tell what they left in it. */
    if (UNEXPECTED(oxphp_request_superglobals_stand())) {
        oxphp_fiber_release_unowned(oxphp_end_request_superglobals);
        oxphp_scheduler_drop_exception();
    }
    oxphp_filter_input_release();
    oxphp_unload_failed(fiber);

    /* Do NOT release the fiber — its loop is parked at the bottom, keeping the C
     * and VM stacks alive for the next request. One whose loop is not, having
     * never run, is replaced as it is taken off the free list. */

    if (sched->first_alone == fiber) {
        sched->first_alone = NULL;
    }

    /* Remove from active list */
    if (fiber->prev) fiber->prev->next = fiber->next;
    else sched->fibers_head = fiber->next;
    if (fiber->next) fiber->next->prev = fiber->prev;
    else sched->fibers_tail = fiber->prev;
    sched->fiber_count--;

    /* Return to free list. Clearing the suspension on the way out is what makes
     * "a fiber outside a live wait holds no descriptor pointer" true of every
     * fiber rather than only of the ones that reach the reuse path. */
    oxphp_fiber_clear_suspend(fiber);
    fiber->next = sched->free_list;
    sched->free_list = fiber;
}

/* End every request still parked on this worker, before its scheduler is torn
 * down.
 *
 * A worker retires itself in the middle of serving — `Worker::scheduleExit()`,
 * the memory ceiling, the consecutive-error breaker — and the loop that serves
 * requests leaves the tick as soon as it sees that, with whatever else it was
 * multiplexing still parked. The teardown that follows does not finish those
 * requests: it unwinds them through the Fiber object's destructor, with no more
 * of the state a parked request holds than its session, its output buffers, its ini
 * and its settings, so their finally blocks, destructors and shutdown functions run against
 * whatever the worker thread has standing — another request's superglobals and
 * headers, and a response bound for nobody. Their clients get the server's generic
 * worker-error page, and nothing anywhere says why.
 *
 * Ended here instead, by the same route the drain sweep ends a straggler: each
 * one is resumed on its own state, bails uncatchably at the suspend point it
 * parked in, runs its own shutdown functions and answers its own client with its
 * own output and a cancellation reason that names the shutdown. The kill is what
 * a drain past its deadline already does; what is new is only that a worker
 * going away on its own account does it too, instead of leaving the requests to
 * a teardown that cannot.
 *
 * Bounded, because a shutdown function may park again on the way out: every pass
 * marks such a fiber again and forces it one suspend point further, and a
 * handler that parks in a loop stops holding the worker's exit open after the
 * cap. Whatever is still parked then is destroy's to unwind, as before. */
#define OXPHP_RETIRE_MAX_PASSES 4

void oxphp_scheduler_retire_fibers(oxphp_fiber_scheduler *sched) {
    for (int pass = 0; pass < OXPHP_RETIRE_MAX_PASSES; pass++) {
        bool unwound = false;
        oxphp_request_fiber *fiber = sched->fibers_head;
        while (fiber) {
            oxphp_request_fiber *next = fiber->next;
            if (!fiber->completed && fiber->suspend_reason != OXPHP_SUSPEND_NONE) {
                oxphp_bridge_set_cancel_reason_at(fiber->request_cancel_ptr,
                                                  OXPHP_CANCEL_SHUTDOWN);
                fiber->drain_kill = true;
                oxphp_fiber_clear_suspend(fiber);
                oxphp_scheduler_resume_fiber(sched, fiber, NULL);
                if (fiber->completed) {
                    oxphp_scheduler_finalize_fiber(sched, fiber);
                }
                unwound = true;
            }
            fiber = next;
        }
        if (!unwound) {
            break;
        }
    }
}

/* ─── Descriptor readiness for IO_WAIT-suspended fibers ──
 *
 * Reads whatever the scheduler's epoll instance has to report without waiting,
 * and hands back the fibers that may run again — either because a descriptor
 * they wait on is ready or because their deadline elapsed. The
 * caller resumes them with its own resume/finalize pair, which is the only
 * part that differs between the HTTP and async-task schedulers.
 *
 * Collected fibers stay marked IO_WAIT: the caller clears the mark one fiber
 * at a time, immediately before resuming that fiber. Clearing the whole batch
 * here would leave the rest of it neither parked nor resumed should a resume
 * ever fail to return, and the batch is the one place in the tick where the
 * list is read before the resumes rather than between them.
 *
 * Readiness is checked from the tick rather than driven by an event loop for
 * the same reason sleep timers are: the worker already runs a tick loop, and
 * a suspended fiber is only resumable from the thread that owns it. POLLHUP and
 * POLLERR count as ready for a waiter that asked for them — the delegated
 * caller has to observe EOF and socket errors itself, exactly as it would
 * without a hook — and are muted for one that did not; see
 * oxphp_io_entry_ready(). */

/* Stored in the timer's registration so a wake-up from it can be told apart
 * from a fiber's descriptor without a lookup. Its address is the whole value;
 * the fields are never read. */
static struct oxphp_io_owner oxphp_io_timer_marker;

/* Create this scheduler's epoll instance and its periodic timer on first use.
 * Returns false if either could not be made, which every caller reads as
 * "cannot park": the hooks then delegate and the server keeps working, blocking
 * the way it did before the hooks existed. */
static bool oxphp_io_ensure_epoll(oxphp_fiber_scheduler *sched) {
    if (sched->epfd >= 0) return true;

    int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) return false;

    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd < 0) {
        close(epfd);
        return false;
    }

    struct epoll_event ev = {
        .events = EPOLLIN,
        .data = { .ptr = &oxphp_io_timer_marker },
    };
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, tfd, &ev) < 0) {
        close(tfd);
        close(epfd);
        return false;
    }

    sched->epfd = epfd;
    sched->timer_fd = tfd;
    return true;
}

/* ── Which registration a descriptor currently belongs to ──
 *
 * epoll_ctl(EPOLL_CTL_DEL) names a descriptor, and nothing in the call ties the
 * removal to the registration that made it. That is a hole wherever a descriptor
 * number outlives the registration built on it: a fiber parks on fd 7; another
 * fiber closes that stream, which drops the registration inside the kernel with
 * no word to us; the number is handed to a fresh connection whose fiber parks and
 * registers it; and now the first fiber's unpark removes a registration that
 * belongs to someone else, leaving an uninvolved fiber to wait out its deadline
 * with no event that can ever arrive.
 *
 * This table is what a removal is checked against. It mirrors the instance's own
 * contents — one entry per registered descriptor, keyed by the descriptor — and
 * records the identity of the registration that made it, so a removal that is no
 * longer ours is recognised and skipped. The identity is the owner record handed
 * to epoll as the event data: one per (fiber, descriptor), living in the parked
 * fiber's own frame, so no two registrations alive at the same moment can share
 * one address.
 *
 * Open addressing with linear probing and no tombstones, because the traffic is
 * one insert and one erase per descriptor per wait, in bursts the width of a
 * stream_select(). Keyed on the descriptor because that is what epoll keys on,
 * and grown rather than indexed directly by descriptor number: a container is
 * free to hand out a descriptor limit in the millions, and an array of that width
 * per worker thread would dwarf what it protects. */

struct oxphp_io_reg {
    int fd;                          /* -1 marks a free slot; descriptors are never negative */
    struct oxphp_io_owner *owner;
};

static inline uint32_t oxphp_io_reg_hash(int fd) {
    /* Descriptor numbers are dense and small, which linear probing handles
     * badly on its own — consecutive keys pile into consecutive slots. The
     * multiply spreads them before the mask. */
    return (uint32_t) fd * 2654435761u;
}

/* Place a key in a table known to have room. Returns true when it took a free
 * slot, false when it overwrote the entry already held for that descriptor —
 * which is the stale case above, a registration the kernel dropped without us
 * hearing about it, now taken over by whoever registered the number next. */
static bool oxphp_io_reg_insert(struct oxphp_io_reg *slots, uint32_t mask, int fd,
                                struct oxphp_io_owner *owner) {
    uint32_t i = oxphp_io_reg_hash(fd) & mask;
    while (slots[i].fd != -1 && slots[i].fd != fd) {
        i = (i + 1) & mask;
    }
    bool fresh = slots[i].fd == -1;
    slots[i].fd = fd;
    slots[i].owner = owner;
    return fresh;
}

/* Make room for one more entry, allocating on first use and doubling at half
 * load. Half is the point where linear probing stops degrading; the table is
 * small enough (16 bytes an entry) that trading space for that is free. */
static bool oxphp_io_reg_reserve(oxphp_fiber_scheduler *sched) {
    uint32_t cap = sched->reg_slots != NULL ? sched->reg_mask + 1 : 0;
    if (cap != 0 && (sched->reg_count + 1) * 2 <= cap) return true;

    uint32_t new_cap = cap != 0 ? cap * 2 : 64;
    struct oxphp_io_reg *slots = malloc((size_t) new_cap * sizeof(*slots));
    if (slots == NULL) return false;
    for (uint32_t i = 0; i < new_cap; i++) {
        slots[i].fd = -1;
        slots[i].owner = NULL;
    }

    for (uint32_t i = 0; i < cap; i++) {
        if (sched->reg_slots[i].fd != -1) {
            oxphp_io_reg_insert(slots, new_cap - 1, sched->reg_slots[i].fd,
                                sched->reg_slots[i].owner);
        }
    }

    free(sched->reg_slots);
    sched->reg_slots = slots;
    sched->reg_mask = new_cap - 1;
    return true;
}

static bool oxphp_io_reg_put(oxphp_fiber_scheduler *sched, int fd,
                             struct oxphp_io_owner *owner) {
    if (!oxphp_io_reg_reserve(sched)) return false;
    if (oxphp_io_reg_insert(sched->reg_slots, sched->reg_mask, fd, owner)) {
        sched->reg_count++;
    }
    return true;
}

static struct oxphp_io_reg *oxphp_io_reg_find(oxphp_fiber_scheduler *sched, int fd) {
    if (sched->reg_slots == NULL) return NULL;

    uint32_t i = oxphp_io_reg_hash(fd) & sched->reg_mask;
    for (uint32_t probe = 0; probe <= sched->reg_mask; probe++) {
        struct oxphp_io_reg *slot = &sched->reg_slots[(i + probe) & sched->reg_mask];
        if (slot->fd == fd) return slot;
        /* A free slot ends the probe: nothing inserted after it could have
         * passed through, so the key is not in the table. This is what the
         * backward shift below preserves. */
        if (slot->fd == -1) return NULL;
    }
    return NULL;
}

static void oxphp_io_reg_erase(oxphp_fiber_scheduler *sched, struct oxphp_io_reg *slot) {
    /* Linear probing without tombstones: clearing a slot opens a hole that a
     * later key may have probed past, and a lookup would then stop at the hole
     * and miss it. Each such key is pulled back into the hole, which moves the
     * hole along, until a slot is reached that was already free. */
    uint32_t mask = sched->reg_mask;
    uint32_t hole = (uint32_t) (slot - sched->reg_slots);

    sched->reg_slots[hole].fd = -1;
    sched->reg_slots[hole].owner = NULL;
    sched->reg_count--;

    for (uint32_t i = (hole + 1) & mask; sched->reg_slots[i].fd != -1; i = (i + 1) & mask) {
        uint32_t home = oxphp_io_reg_hash(sched->reg_slots[i].fd) & mask;
        if (((i - home) & mask) < ((i - hole) & mask)) continue;
        sched->reg_slots[hole] = sched->reg_slots[i];
        sched->reg_slots[i].fd = -1;
        sched->reg_slots[i].owner = NULL;
        hole = i;
    }
}

/* Stop watching a descriptor — but only if the registration on it is still the
 * one this owner made. A mismatch, or no entry at all, means the number has
 * moved on to someone else since; removing it then is the hole this table
 * exists to close, and doing nothing is exactly right, because whatever we
 * registered is already gone. */
static void oxphp_io_drop_registration(oxphp_fiber_scheduler *sched, int fd,
                                       struct oxphp_io_owner *owner) {
    struct oxphp_io_reg *slot = oxphp_io_reg_find(sched, fd);
    if (slot == NULL || slot->owner != owner) return;

    epoll_ctl(sched->epfd, EPOLL_CTL_DEL, fd, NULL);
    oxphp_io_reg_erase(sched, slot);
}

/* Undo the registrations a park made before it had to give up. */
static void oxphp_io_park_rollback(oxphp_fiber_scheduler *sched, struct pollfd *fds,
                                   struct oxphp_io_owner *owners, uint32_t upto) {
    for (uint32_t j = 0; j < upto; j++) {
        if (fds[j].fd < 0) continue;
        oxphp_io_drop_registration(sched, fds[j].fd, &owners[j]);
    }
}

/* Register every descriptor a fiber is about to wait on. Any refusal means the
 * fiber must not park at all:
 *
 *   - EPERM is a descriptor epoll declines to watch, a regular file being the
 *     common one. Those are always ready as far as a wait is concerned, so the
 *     caller has to go on to its delegate rather than wait for an event that
 *     cannot arrive.
 *   - EEXIST is another fiber already waiting on this descriptor. An epoll
 *     instance holds one registration per descriptor, so there is no way to
 *     route the wake-up to both, and the second waiter blocks its own thread
 *     rather than quietly taking readiness meant for the first. Two fibers
 *     reading one *stream* no longer reach here at all — the claim below keeps
 *     them apart, and this is what remains: the same descriptor arrived at by two
 *     routes, such as a dup() or one stream read while another selects on it.
 *   - a table that cannot grow. Registering without recording who registered it
 *     would leave the removal unverifiable, which is the one thing the table is
 *     for, so the park is declined instead of being left untracked.
 *
 * A refusal partway through rolls back what was already registered, so a
 * declined park leaves the instance exactly as it found it.
 *
 * Entries whose descriptor is negated are skipped: those were muted by an
 * earlier wait in the same call (see oxphp_io_collect_ready), and re-registering
 * one would put back the condition that muted it. A set where every entry is
 * muted registers nothing and simply waits out its deadline. */
bool oxphp_io_park(oxphp_request_fiber *fiber, struct pollfd *fds,
                   struct oxphp_io_owner *owners, uint32_t nfds) {
    oxphp_fiber_scheduler *sched = fiber->owner_sched;
    if (sched == NULL || !oxphp_io_ensure_epoll(sched)) return false;

    for (uint32_t i = 0; i < nfds; i++) {
        if (fds[i].fd < 0) continue;

        struct epoll_event ev = {
            .events = 0,
            .data = { .ptr = &owners[i] },
        };
        if (fds[i].events & POLLIN)  ev.events |= EPOLLIN;
        if (fds[i].events & POLLOUT) ev.events |= EPOLLOUT;
        if (fds[i].events & POLLPRI) ev.events |= EPOLLPRI;

        if (epoll_ctl(sched->epfd, EPOLL_CTL_ADD, fds[i].fd, &ev) < 0) {
            oxphp_io_park_rollback(sched, fds, owners, i);
            return false;
        }
        if (!oxphp_io_reg_put(sched, fds[i].fd, &owners[i])) {
            epoll_ctl(sched->epfd, EPOLL_CTL_DEL, fds[i].fd, NULL);
            oxphp_io_park_rollback(sched, fds, owners, i);
            return false;
        }
    }
    return true;
}

/* Stop watching a fiber's descriptors. Muted entries hold their descriptor
 * negated; it is recovered so the lookup can be made, and the lookup then
 * declines the removal of its own accord — muting already took the registration
 * out, so the table no longer names this owner for that descriptor. */
void oxphp_io_unpark(oxphp_request_fiber *fiber) {
    oxphp_fiber_scheduler *sched = fiber->owner_sched;
    if (sched == NULL || sched->epfd < 0) return;

    for (uint32_t i = 0; i < fiber->suspend_data.io.nfds; i++) {
        int fd = fiber->suspend_data.io.fds[i].fd;
        oxphp_io_drop_registration(sched, fd < 0 ? -1 - fd : fd,
                                   &fiber->suspend_data.io.owners[i]);
    }
}

void oxphp_fiber_wake_io(oxphp_request_fiber *fiber) {
    if (fiber == NULL || fiber->suspend_reason != OXPHP_SUSPEND_IO_WAIT) return;
    if (fiber->suspend_data.io.fds == NULL) return;

    /* The pair the interest mask always lets through, so a waiter that asked only
     * about out-of-band data is released too — the same marking the readiness
     * pass writes when it has to release every waiter at once. Muted entries
     * (fd < 0) are left alone: their readiness has already been settled. */
    for (uint32_t i = 0; i < fiber->suspend_data.io.nfds; i++) {
        if (fiber->suspend_data.io.fds[i].fd < 0) continue;
        fiber->suspend_data.io.fds[i].revents = POLLERR | POLLNVAL;
    }
}

void oxphp_fiber_expire_io(oxphp_request_fiber *fiber) {
    if (fiber == NULL || fiber->suspend_reason != OXPHP_SUSPEND_IO_WAIT) return;
    /* 0 means no deadline; 1 is past for oxphp_io_collect_ready() and for the task
     * driver's oxphp_async_sched_next_deadline_ns() alike. */
    fiber->suspend_data.io.deadline_ns = 1;
}

/* ─── Which fiber a connection belongs to ─────────────────
 *
 * A client protocol on a socket is a sequence of exchanges — write a command,
 * read the answer — and the connection carries no marker for where one ends.
 * Once a hooked read parks a fiber halfway through one, the worker runs another
 * fiber on the same PHP context, and an application that opened its database or
 * cache client when the worker booted hands both fibers the same connection. The
 * second fiber's command then lands in the middle of the first one's exchange.
 * Clients answer that differently and neither answer is usable: mysqlnd tracks
 * its connection state and refuses the command outright, while phpredis has no
 * such check, so both commands reach the server and each fiber reads the other's
 * reply — one request's data returned to another, with no error raised.
 *
 * So a fiber claims a connection before using it, and a fiber that meets a
 * connection another one has claimed waits for it to be given up instead of
 * joining in. The claim is dropped when the owning fiber's request or task ends,
 * not when its read returns: the exchange boundary cannot be seen from here, and
 * the end of the request is the first moment certainly past it. Holding it that
 * long over-serializes — a fiber that queried once keeps the connection until its
 * request is done — and the cost of that is the hook's benefit on a shared
 * connection, nothing else. Such a connection then carries the throughput it had
 * before the hook existed, which is the intended trade: the gain stays where
 * connections are not shared, and correctness does not depend on which of those
 * an application does.
 *
 * The key is a `void *` because a connection is named at two levels and both need
 * claiming. The socket ops name a `php_stream`, which is what keeps the bytes on
 * the wire in order. The database clients need one level up: from the moment a
 * query is sent until its result has been read, mysqlnd refuses another command
 * from its own connection state before any I/O, so no stream-level guard is
 * reached there — for those, the hooked client entry
 * points claim whatever names the connection there (the driver's own connection
 * handle where it can be reached, the client object otherwise). Keyed on the
 * stream rather than the descriptor for the same reason a claim is not keyed on
 * the client object where the handle is available: a descriptor number, like a
 * PHP object, names a connection for less time than the connection lasts.
 *
 * No key outlives what it names by construction, so all of them rely on the entry
 * going away in time. A closed stream erases its entry (the close op is hooked for
 * that alone). A connection has no equally cheap hook, so one closed mid-request
 * can leave an entry that a later connection at the same address inherits, and
 * that connection is then guarded as if the fiber the entry names held it: a call
 * on it waits out the bound for that fiber, and then goes ahead unguarded or is
 * refused, as any call that gave up its wait. Every entry is gone by the end of
 * the request holding it, or of the one whose own transaction or unclaimed call it
 * records (oxphp_claim_set_own_txn(), oxphp_claim_mark_unclaimed()).
 *
 * Open addressing with linear probing and no tombstones, exactly as
 * oxphp_io_reg_* above: the same traffic shape, and one idiom to read rather
 * than two. Thread-local rather than per scheduler because fibers only ever
 * multiplex within a thread, so one table covers the request fibers and the task
 * fibers on it without either scheduler having to know about the other. */

struct oxphp_claim {
    void *key;                       /* NULL marks a free slot */
    oxphp_request_fiber *owner;
    oxphp_request_fiber *own_txn;    /* see oxphp_claim_set_own_txn() */
    oxphp_request_fiber *unclaimed;  /* see oxphp_claim_mark_unclaimed() */
    uint64_t txn_seq;                /* see oxphp_claim_txn_seq() */
    uint64_t status_reset;           /* see oxphp_claim_set_status_reset() */
};

static __thread struct oxphp_claim *oxphp_claim_slots = NULL;
/* Where txn_seq values come from: one count per thread, so that an entry made
 * again for a key never repeats a value an earlier entry for it had. */
static __thread uint64_t oxphp_claim_txn_clock = 0;
static __thread uint32_t oxphp_claim_mask = 0;
static __thread uint32_t oxphp_claim_count = 0;

static inline uint32_t oxphp_claim_hash(const void *key) {
    /* Heap addresses are allocator-aligned, so their low bits say almost
     * nothing; dropping them before the multiply is what keeps a run of
     * consecutive allocations from probing as a run. */
    return (uint32_t) ((((uintptr_t) key) >> 4) * 2654435761u);
}

/* Place a key in a table known to have room. Returns true when it took a free
 * slot, false when it overwrote the entry already held for that stream. */
static bool oxphp_claim_insert(struct oxphp_claim *slots, uint32_t mask,
                               const struct oxphp_claim *entry) {
    uint32_t i = oxphp_claim_hash(entry->key) & mask;
    while (slots[i].key != NULL && slots[i].key != entry->key) {
        i = (i + 1) & mask;
    }
    bool fresh = slots[i].key == NULL;
    slots[i] = *entry;
    return fresh;
}

/* Make room for one more entry, allocating on first use and doubling at half
 * load — the point where linear probing stops degrading. */
static bool oxphp_claim_reserve(void) {
    uint32_t cap = oxphp_claim_slots != NULL ? oxphp_claim_mask + 1 : 0;
    if (cap != 0 && (oxphp_claim_count + 1) * 2 <= cap) return true;

    uint32_t new_cap = cap != 0 ? cap * 2 : 16;
    struct oxphp_claim *slots = malloc((size_t) new_cap * sizeof(*slots));
    if (slots == NULL) return false;
    for (uint32_t i = 0; i < new_cap; i++) {
        slots[i] = (struct oxphp_claim) {0};
    }

    for (uint32_t i = 0; i < cap; i++) {
        if (oxphp_claim_slots[i].key != NULL) {
            oxphp_claim_insert(slots, new_cap - 1, &oxphp_claim_slots[i]);
        }
    }

    free(oxphp_claim_slots);
    oxphp_claim_slots = slots;
    oxphp_claim_mask = new_cap - 1;
    return true;
}

static struct oxphp_claim *oxphp_claim_find(void *key) {
    if (oxphp_claim_slots == NULL) return NULL;

    uint32_t i = oxphp_claim_hash(key) & oxphp_claim_mask;
    for (uint32_t probe = 0; probe <= oxphp_claim_mask; probe++) {
        struct oxphp_claim *slot = &oxphp_claim_slots[(i + probe) & oxphp_claim_mask];
        if (slot->key == key) return slot;
        /* A free slot ends the probe: nothing inserted after it could have
         * passed through, so the key is not in the table. */
        if (slot->key == NULL) return NULL;
    }
    return NULL;
}

/* Clear one slot, pulling back the keys that probed past it — the same backward
 * shift oxphp_io_reg_erase does, and for the same reason: a hole left in place
 * would end a probe that should have carried on through it. */
static void oxphp_claim_erase(struct oxphp_claim *slot) {
    uint32_t mask = oxphp_claim_mask;
    uint32_t hole = (uint32_t) (slot - oxphp_claim_slots);

    oxphp_claim_slots[hole] = (struct oxphp_claim) {0};
    oxphp_claim_count--;

    for (uint32_t i = (hole + 1) & mask; oxphp_claim_slots[i].key != NULL;
         i = (i + 1) & mask) {
        uint32_t home = oxphp_claim_hash(oxphp_claim_slots[i].key) & mask;
        if (((i - home) & mask) < ((i - hole) & mask)) continue;
        oxphp_claim_slots[hole] = oxphp_claim_slots[i];
        oxphp_claim_slots[i] = (struct oxphp_claim) {0};
        hole = i;
    }
}

oxphp_request_fiber *oxphp_claim_owner(void *key) {
    struct oxphp_claim *slot = oxphp_claim_find(key);
    return slot != NULL ? slot->owner : NULL;
}

bool oxphp_claim_acquire(void *key, oxphp_request_fiber *owner) {
    struct oxphp_claim *slot = oxphp_claim_find(key);
    if (slot != NULL) {
        /* Already recorded: either this fiber's own claim being renewed, or one
         * the previous owner released and left the entry of. The caller has
         * established which — this is not the place that decides. */
        slot->owner = owner;
        return true;
    }

    if (!oxphp_claim_reserve()) return false;
    const struct oxphp_claim entry = {.key = key, .owner = owner, .txn_seq = ++oxphp_claim_txn_clock};
    if (oxphp_claim_insert(oxphp_claim_slots, oxphp_claim_mask, &entry)) {
        oxphp_claim_count++;
    }
    return true;
}

oxphp_request_fiber *oxphp_claim_own_txn(void *key) {
    struct oxphp_claim *slot = oxphp_claim_find(key);
    return slot != NULL ? slot->own_txn : NULL;
}

void oxphp_claim_set_own_txn(void *key, oxphp_request_fiber *fiber) {
    struct oxphp_claim *slot = oxphp_claim_find(key);
    if (slot == NULL) return;
    slot->own_txn = fiber;
    slot->txn_seq = ++oxphp_claim_txn_clock;
}

bool oxphp_claim_mark_unclaimed(void *key, oxphp_request_fiber *fiber) {
    struct oxphp_claim *slot = oxphp_claim_find(key);
    if (slot == NULL || slot->unclaimed == fiber) return false;
    if (slot->unclaimed != NULL) {
        slot->txn_seq = ++oxphp_claim_txn_clock;
        return false;
    }
    slot->unclaimed = fiber;
    return true;
}

void oxphp_claim_unmark_unclaimed(void *key, oxphp_request_fiber *fiber) {
    struct oxphp_claim *slot = oxphp_claim_find(key);
    if (slot != NULL && slot->unclaimed == fiber) slot->unclaimed = NULL;
}

oxphp_request_fiber *oxphp_claim_blocker(void *key, const oxphp_request_fiber *self) {
    const struct oxphp_claim *slot = oxphp_claim_find(key);
    if (slot == NULL) return NULL;
    if (slot->owner != NULL && slot->owner != self) return slot->owner;
    if (slot->own_txn != NULL && slot->own_txn != self) return slot->own_txn;
    if (slot->unclaimed != NULL && slot->unclaimed != self) return slot->unclaimed;
    return NULL;
}

void oxphp_claim_set_status_reset(void *key, uint64_t at) {
    struct oxphp_claim *slot = oxphp_claim_find(key);
    if (slot != NULL) slot->status_reset = at;
}

uint64_t oxphp_claim_status_reset(void *key) {
    const struct oxphp_claim *slot = oxphp_claim_find(key);
    return slot != NULL ? slot->status_reset : 0;
}

uint64_t oxphp_claim_txn_seq(void *key) {
    const struct oxphp_claim *slot = oxphp_claim_find(key);
    return slot != NULL ? slot->txn_seq : 0;
}

void oxphp_claim_touch(void *key) {
    struct oxphp_claim *slot = oxphp_claim_find(key);
    if (slot != NULL) slot->txn_seq = ++oxphp_claim_txn_clock;
}

void oxphp_claim_forget(void *key) {
    struct oxphp_claim *slot = oxphp_claim_find(key);
    if (slot != NULL) oxphp_claim_erase(slot);
}

bool oxphp_claim_tagged_held_by_other(oxphp_request_fiber *self) {
    if (oxphp_claim_slots == NULL || oxphp_claim_count == 0) return false;

    for (uint32_t i = 0; i <= oxphp_claim_mask; i++) {
        const struct oxphp_claim *slot = &oxphp_claim_slots[i];
        if (((uintptr_t) slot->key & 1) != 0 && slot->owner != NULL && slot->owner != self) {
            return true;
        }
    }
    return false;
}

/* ─── The order cURL calls get a shared handle in ───────────────
 *
 * A waiting fiber polls only while the holder is suspended, and a loop of
 * curl_multi_exec() and curl_multi_select() suspends only inside a call holding the
 * multi handle; so a curl_multi_select() or curl_exec() that finds its handles free
 * still lets in an earlier waiting call on one of them. Any other call does so only
 * once it has waited (oxphp_curl_guarded() says why). Only one that could have all
 * of its handles, or the loop stalls behind a waiter held up elsewhere; only an
 * earlier one, or two waiters step aside for each other. Connection claims need
 * none of this: they are held to the end of the request. */
static __thread oxphp_request_fiber *oxphp_curl_waiters = NULL;
static __thread uint64_t oxphp_curl_tickets = 0;

void oxphp_curl_wait_enter(oxphp_request_fiber *self, void *const *keys, uint32_t take,
                           uint32_t total) {
    self->curl_wait.keys = keys;
    self->curl_wait.take = take;
    self->curl_wait.total = total;
    if (self->curl_wait.ticket != 0) return;

    self->curl_wait.ticket = ++oxphp_curl_tickets;
    self->curl_wait.next = oxphp_curl_waiters;
    oxphp_curl_waiters = self;
}

void oxphp_curl_wait_leave(oxphp_request_fiber *self) {
    if (self->curl_wait.ticket == 0) return;

    for (oxphp_request_fiber **link = &oxphp_curl_waiters; *link != NULL;
         link = &(*link)->curl_wait.next) {
        if (*link == self) {
            *link = self->curl_wait.next;
            break;
        }
    }
    self->curl_wait = (oxphp_curl_wait) {0};
}

static bool oxphp_curl_wait_could_go(const oxphp_request_fiber *waiter) {
    for (uint32_t i = 0; i < waiter->curl_wait.total; i++) {
        const oxphp_request_fiber *owner = oxphp_claim_owner(waiter->curl_wait.keys[i]);
        if (owner != NULL && owner != waiter) return false;
    }
    return true;
}

bool oxphp_curl_turn_is_anothers(const oxphp_request_fiber *self, void *const *keys,
                                 uint32_t take) {
    uint64_t mine = self->curl_wait.ticket != 0 ? self->curl_wait.ticket : UINT64_MAX;
    for (const oxphp_request_fiber *waiter = oxphp_curl_waiters; waiter != NULL;
         waiter = waiter->curl_wait.next) {
        if (waiter->curl_wait.ticket >= mine) continue;

        bool shared = false;
        for (uint32_t i = 0; i < take && !shared; i++) {
            for (uint32_t j = 0; j < waiter->curl_wait.take && !shared; j++) {
                shared = keys[i] == waiter->curl_wait.keys[j];
            }
        }
        if (shared && oxphp_curl_wait_could_go(waiter)) return true;
    }
    return false;
}

void oxphp_curl_waiters_saw_activity(const void *multi, zend_long count) {
    for (oxphp_request_fiber *waiter = oxphp_curl_waiters; waiter != NULL;
         waiter = waiter->curl_wait.next) {
        for (uint32_t i = 0; i < waiter->curl_wait.take; i++) {
            if (waiter->curl_wait.keys[i] == multi) {
                waiter->curl_wait.activity = count;
                break;
            }
        }
    }
}

/* Socket writes waiting for the fiber parked on their stream, for the close hook to
 * find: each holds the stream across its wait, as the parked fiber does. */
static __thread oxphp_request_fiber *oxphp_stream_waiters = NULL;

void oxphp_stream_wait_enter(oxphp_request_fiber *self) {
    if (self->stream_waiting) return;
    self->stream_waiting = true;
    self->stream_wait_next = oxphp_stream_waiters;
    oxphp_stream_waiters = self;
}

void oxphp_stream_wait_leave(oxphp_request_fiber *self) {
    if (!self->stream_waiting) return;

    for (oxphp_request_fiber **link = &oxphp_stream_waiters; *link != NULL;
         link = &(*link)->stream_wait_next) {
        if (*link == self) {
            *link = self->stream_wait_next;
            break;
        }
    }
    self->stream_wait_next = NULL;
    self->stream_waiting = false;
}

void oxphp_stream_waiters_mark_closed(const struct _php_stream *stream) {
    for (oxphp_request_fiber *waiter = oxphp_stream_waiters; waiter != NULL;
         waiter = waiter->stream_wait_next) {
        for (oxphp_io_op *op = &waiter->io_op; op != NULL; op = op->outer) {
            if (op->stream == stream) op->stream_closed = true;
        }
    }
}

void oxphp_stream_waiters_abandon(void) {
    oxphp_stream_waiters = NULL;
}

/* What an operation on a stream or a connect leaves on the fiber while it runs: the
 * group in `io_op` — the stream it is inside, whether that stream was freed under
 * it, whether it is a TLS loop, whether a connect is going on — the cURL call in
 * `curl_op`, its place among the calls waiting for a cURL handle and among the
 * socket writes waiting for a stream, the database calls in `db_call_conn` and
 * `db_calls`, and the count of holds on the thread. Each is put back by the frame
 * that set it, and a bailout walks past those frames without running them — so
 * every place that recovers from one has to do it, or the shutdown functions and
 * destructors that follow see an operation that is over, the name of a stream that
 * may be freed by then included.
 * The recovery does it for all of them; the two arms of the loop do it again before
 * anything else, because what they run next is userland. `net_park_off` is not
 * among them: it says what has happened to the fiber and not what it is in the
 * middle of. */
static void oxphp_fiber_forget_io_names(oxphp_request_fiber *fiber) {
    fiber->io_op = (oxphp_io_op) {0};
    fiber->curl_op = (oxphp_curl_op) {0};
    /* Its keys point into the frame the bailout left: out of the list before any
     * other fiber runs and reads them. */
    oxphp_curl_wait_leave(fiber);
    /* A close walks a waiting write's io_op chain, which was just cut. */
    oxphp_stream_wait_leave(fiber);
    fiber->db_call_conn = NULL;
    fiber->db_call_count = 0;
    fiber->db_calls_unrecorded = 0;
    fiber->net_park_hold = 0;
}

/* Give up every stream this fiber holds. Called where a request or task ends,
 * which is the release point the claim is defined against. */
static void oxphp_claim_release_fiber(oxphp_request_fiber *fiber) {
    /* The stream it was last parked inside an operation on goes with them, and
     * ahead of the early return below, because a fiber can be parked on a stream
     * without holding a claim on anything. An unwind out of the wait leaves the
     * pointer behind — the frame that set it is walked past, not run — and the end
     * of the request is the first moment it is certainly meaningless. */
    oxphp_fiber_forget_io_names(fiber);
    fiber->net_park_off = false;

    if (oxphp_claim_slots == NULL || oxphp_claim_count == 0) return;

    uint32_t i = 0;
    while (i <= oxphp_claim_mask) {
        struct oxphp_claim *slot = &oxphp_claim_slots[i];
        if (slot->key != NULL) {
            /* The struct goes back to the free list and comes out for another
             * request, which a record left here would take for its own. */
            if (slot->own_txn == fiber) slot->own_txn = NULL;
            if (slot->owner == fiber) slot->owner = NULL;
            if (slot->unclaimed == fiber) slot->unclaimed = NULL;
            /* An entry recording another fiber's own transaction, or its call out
             * without the claim, stays, unheld, so that whoever takes the key next
             * still waits for it. The erase pulls a later key back into this slot,
             * so the slot has to be looked at again rather than stepped over. Each
             * pass through here removes one entry, so this terminates. */
            if (slot->owner == NULL && slot->own_txn == NULL && slot->unclaimed == NULL) {
                oxphp_claim_erase(slot);
                continue;
            }
        }
        i++;
    }
}

/* Drop the table once it holds nothing. Called from scheduler teardown, which is
 * where a thread stops having fibers — and a worker thread does come and go
 * under dynamic scaling, so the table must not simply be left behind. Guarded on
 * being empty because the table is thread-local while teardown is per scheduler:
 * a thread carrying both would otherwise have one scheduler's exit take the
 * other's claims with it. */
static void oxphp_claim_reset_if_empty(void) {
    if (oxphp_claim_count != 0) return;

    free(oxphp_claim_slots);
    oxphp_claim_slots = NULL;
    oxphp_claim_mask = 0;
}

/* Whether this scheduler has anything parked on a descriptor at all. */
static bool oxphp_io_any_parked(const oxphp_fiber_scheduler *sched) {
    for (const oxphp_request_fiber *fiber = sched->fibers_head; fiber;
         fiber = fiber->next) {
        if (!fiber->completed && fiber->suspend_reason == OXPHP_SUSPEND_IO_WAIT) {
            return true;
        }
    }
    return false;
}

/* Wait up to `ns` nanoseconds for one of the descriptors this scheduler has
 * fibers parked on, and report whether there was anything to wait for.
 *
 * This exists so an idle worker sleeps *on the sockets* instead of sleeping a
 * fixed interval and noticing readiness on the following tick. With a blind
 * backoff every socket round trip pays up to a full interval of latency, which
 * on a chatty protocol is the dominant cost of the hook; waiting on the
 * descriptors ends the pause the moment the peer answers.
 *
 * `ns` is the caller's own idle interval and is spent here rather than in a
 * sleep, so nothing waits longer for having called this instead of sleeping.
 * How long that is belongs to the caller: the worker-mode loop passes a fixed
 * 100 µs, while the async-task driver passes an interval that widens while it
 * has nothing to do — and shortens itself to any deadline it is holding, this
 * scheduler's socket deadlines among them, so a wait armed here never runs
 * past one. */
bool oxphp_scheduler_io_backoff(oxphp_fiber_scheduler *sched, int64_t ns) {
    /* Zero is rejected alongside negative: it would arm nothing, and a wait with
     * nothing to bound it blocks until a socket happens to fire — the worker
     * would stop accepting requests and stop examining deadlines for as long as
     * that took. No caller passes zero today; the guard is what keeps that from
     * becoming a silent hang if one ever does. */
    if (ns <= 0 || sched->epfd < 0) return false;

    /* Nothing parked means there is nothing to wait on and the caller must sleep
     * its own interval. Waiting on the timer alone would put a syscall where a
     * sleep belongs and, worse, would report a wait to a caller that is meant to
     * hear it did not happen. */
    if (!oxphp_io_any_parked(sched)) return false;

    /* Anything the timer left behind goes before the next wait is armed, or that
     * expiry would answer the wait at once. Read first and arm second, never the
     * other way round: arming starts the interval from now, so after it there is
     * nothing stale to consume — whereas a read placed after the arm could eat
     * the very expiry the wait is waiting for and block for good. */
    uint64_t ticks;
    ssize_t drained = read(sched->timer_fd, &ticks, sizeof(ticks));
    (void) drained;

    /* The timer is what bounds the wait, which lets epoll_wait() block outright
     * rather than take the millisecond timeout it offers — a resolution that
     * would round the worker's 100µs interval either to nothing or to ten times
     * itself.
     *
     * One-shot, re-armed on every call, so the pause is the interval the caller
     * asked for rather than whatever is left of a free-running period. A
     * periodic timer keeps expiring while the worker is busy elsewhere, and
     * those expiries cut the next pause short — on average to half the interval,
     * and to nothing at all once one turn of the caller's loop costs more than
     * one period, which is the busy case this is meant to damp. */
    struct itimerspec its = {
        .it_interval = { .tv_sec = 0, .tv_nsec = 0 },
        .it_value    = { .tv_sec = (time_t)(ns / 1000000000),
                         .tv_nsec = (long)(ns % 1000000000) },
    };
    if (timerfd_settime(sched->timer_fd, 0, &its, NULL) < 0) return false;

    /* One slot: this waits, it does not resolve. Readiness and deadlines are
     * decided by oxphp_io_collect_ready(), and the registrations are
     * level-triggered, so whatever fired is still there for it to find.
     *
     * A signal cuts the pause short; unlike php_sock_stream_wait_for_data this
     * does not retry on EINTR, because there is nothing to preserve — the caller
     * loops, and an early return costs it one extra turn round that loop, not a
     * spin: a profiler sampling at 100 Hz skips one pause per 10 ms.
     *
     * Any other failure is reported as "did not wait" so the caller sleeps its
     * own interval instead. Claiming to have waited when the call failed would
     * turn a persistent error into a busy loop at full CPU with nothing in the
     * log to explain it. */
    struct epoll_event ev;
    if (epoll_wait(sched->epfd, &ev, 1, -1) < 0 && errno != EINTR) {
        return false;
    }
    return true;
}

/* Whether an entry reports something its waiter asked for.
 *
 * A hangup, a socket error and an invalid descriptor are reported whether or not
 * they were asked for — epoll and poll agree on that, and those three are the
 * only conditions either adds; everything else appears solely because the caller
 * asked for it. An invalid descriptor always ends a wait:
 * the descriptor is unusable and the delegated caller has to find that out for
 * itself. The other two end it only when the waiter said they would act on
 * them, because that is the rule PHP's own multiplexed wait follows — it maps a
 * hangup onto the read set alone and a socket error onto the read and write
 * sets, never onto the exception set. A waiter released on a bit its delegate
 * then declines to report would call the delegate, be told nothing happened,
 * and park again, which for a hangup is a busy loop with no end. */
static inline bool oxphp_io_entry_ready(const struct pollfd *pfd) {
    return (pfd->revents & (pfd->events | POLLNVAL)) != 0;
}

/* Stop watching one entry for the rest of its suspension, after it reported
 * something and none of it was wanted. What is reported uninvited is POLLERR or
 * POLLHUP, and neither ever clears — the descriptor is finished. Left in place
 * it would answer every wait instantly and the idle backoff would stop sleeping
 * at all, at full CPU, for as long as the waiter holds on. Nothing is lost:
 * whatever the waiter did ask for could only arrive on a descriptor still
 * capable of delivering it.
 *
 * The descriptor is negated rather than overwritten so it stays recoverable from
 * the entry — deregistering needs it, and so does anyone reading the set. */
static void oxphp_io_mute_entry(oxphp_fiber_scheduler *sched, struct pollfd *entry,
                                struct oxphp_io_owner *owner) {
    oxphp_io_drop_registration(sched, entry->fd, owner);
    entry->fd = -1 - entry->fd;
}

static uint32_t oxphp_io_collect_ready(oxphp_fiber_scheduler *sched,
                                       oxphp_request_fiber **out, uint32_t max) {
    /* No instance means nothing has ever parked here, which may skip the
     * readiness half but never the deadline pass: a fiber whose timeout has
     * already elapsed must be released whether or not anyone watched its
     * descriptor. Only the readiness half is conditional. */
    if (sched->epfd >= 0) {
        /* Several fibers can be ready at once and one fiber can hold more
         * descriptors than this, so the batch can overflow. Nothing is lost: the
         * registrations are level-triggered, so whatever did not fit is reported
         * again on the next tick. */
        struct epoll_event evs[OXPHP_MAX_FIBERS];
        int n = epoll_wait(sched->epfd, evs, OXPHP_MAX_FIBERS, 0);

        if (n < 0 && errno != EINTR) {
            /* A descriptor that has been closed or was never valid is reported
             * per registration, so this is the whole-call failure (EFAULT,
             * EINVAL): nothing was examined and every waiter would otherwise
             * stay parked forever. Release them all rather than strand them, by
             * marking each entry with conditions the interest mask always lets
             * through — POLLNVAL alongside POLLERR, or a waiter that asked only
             * about out-of-band data would be left behind.
             *
             * Be clear about what that costs: each released fiber goes on to its
             * delegate, which waits on its own descriptor again, usually
             * succeeds, and blocks the worker thread for the socket's full
             * timeout — the very thing the hook exists to avoid. The hook
             * degrades to native behaviour, which is survivable, but it is
             * silent otherwise, so say it once. Once for the process, not once
             * per worker: every thread that hooks sockets would otherwise repeat
             * the same line, and the failure is a property of the platform, not
             * of the thread that noticed it. The exchange is what makes "once"
             * true when two workers notice together. */
            static atomic_bool reported = false;
            if (!atomic_exchange(&reported, true)) {
                oxphp_log_server("oxphp: waiting on parked socket descriptors failed; hooked "
                                 "reads fall back to blocking the worker thread until it recovers");
            }
            for (oxphp_request_fiber *fiber = sched->fibers_head; fiber;
                 fiber = fiber->next) {
                if (fiber->completed || fiber->suspend_reason != OXPHP_SUSPEND_IO_WAIT) {
                    continue;
                }
                for (uint32_t i = 0; i < fiber->suspend_data.io.nfds; i++) {
                    fiber->suspend_data.io.fds[i].revents = POLLERR | POLLNVAL;
                }
            }
        }

        /* Scatter readiness back into each fiber's own array: that is where the
         * suspended code reads it, and a fiber waiting on several descriptors
         * needs to know which of them fired, not merely that one did. The
         * registration carries the fiber and the index because the event itself
         * does not carry the descriptor. The timer's own registration is skipped
         * — the idle backoff is what consumes that one. */
        for (int i = 0; i < n; i++) {
            if (evs[i].data.ptr == &oxphp_io_timer_marker) continue;

            struct oxphp_io_owner *owner = (struct oxphp_io_owner *) evs[i].data.ptr;
            oxphp_request_fiber *fiber = owner->fiber;
            if (fiber->suspend_reason != OXPHP_SUSPEND_IO_WAIT) continue;

            struct pollfd *entry = &fiber->suspend_data.io.fds[owner->idx];
            /* Already muted, and only reachable if the removal did not take.
             * Negating twice would restore the descriptor and un-mute it. */
            if (entry->fd < 0) continue;

            short revents = 0;
            if (evs[i].events & EPOLLIN)  revents |= POLLIN;
            if (evs[i].events & EPOLLOUT) revents |= POLLOUT;
            if (evs[i].events & EPOLLPRI) revents |= POLLPRI;
            if (evs[i].events & EPOLLERR) revents |= POLLERR;
            if (evs[i].events & EPOLLHUP) revents |= POLLHUP;
            entry->revents = revents;

            if (revents != 0 && !oxphp_io_entry_ready(entry)) {
                oxphp_io_mute_entry(sched, entry, owner);
            }
        }
    }

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;

    uint32_t ready = 0;
    for (oxphp_request_fiber *fiber = sched->fibers_head; fiber && ready < max;
         fiber = fiber->next) {
        if (fiber->completed || fiber->suspend_reason != OXPHP_SUSPEND_IO_WAIT) {
            continue;
        }
        bool any = false;
        for (uint32_t i = 0; i < fiber->suspend_data.io.nfds; i++) {
            if (oxphp_io_entry_ready(&fiber->suspend_data.io.fds[i])) {
                any = true;
                break;
            }
        }
        bool expired = !any
                       && fiber->suspend_data.io.deadline_ns != 0
                       && now_ns >= fiber->suspend_data.io.deadline_ns;
        if (!any && !expired) continue;

        fiber->suspend_data.io.expired = expired;
        out[ready++] = fiber;
    }
    return ready;
}

/* ─── Event Loop Tick ──────────────────────────────────── */

/* How long a worker's first request keeps the worker to itself once it has begun
 * to wait: long enough for what building an application asks of a nearby cache or
 * database. The requests held back are spending their QUEUE_WAIT_TIMEOUT_MS budget
 * (1000 ms by default, from their arrival), and on a pool with no other worker free
 * one that runs out is refused with a 529, so this has to stay well short of it.
 * Work the first request did before waiting has already used some up: past about
 * 750 ms of it, a first request still running when the budget ends costs the next
 * one a 529. The window is not shortened for that, because a build that waits
 * briefly after such work ends within the budget and would be overlapped. */
#define OXPHP_FIRST_REQUEST_ALONE_NS (250ULL * 1000000ULL)

/* The serve loop's WORKER_MAX_MEMORY_MIB check, for the intake between two of
 * its turns. */
static bool oxphp_worker_past_max_memory(void) {
    uint64_t cap = oxphp_bridge_get_max_memory_bytes();
    return cap > 0 && zend_memory_usage(0) > cap;
}

int oxphp_scheduler_tick(oxphp_fiber_scheduler *sched) {
    int work_done = 0;

    /* 0. The session slot, to the request first in line for it, the moment it
     * is free. Its own poll gets there too, a quarter of a second later at
     * worst. Ahead of the admissions below, which it can stop. */
    if (sched->session_holder == NULL && sched->session_waiters > 0
        && oxphp_session_slot_hand_off(sched)) {
        work_done = 1;
    }

    /* The tick runs only once the handler has given the thread back, so the
     * first look at this request is the moment it began to wait. */
    if (sched->first_alone != NULL) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;

        if (sched->first_alone_until_ns == 0) {
            sched->first_alone_until_ns = now_ns + OXPHP_FIRST_REQUEST_ALONE_NS;
        } else if (now_ns >= sched->first_alone_until_ns) {
            sched->first_alone = NULL;
        }
    }

    /* 1. Check for new requests (non-blocking). None while a session is parked
     * open on the worker, including one opened by a request admitted in this
     * loop, nor beside a worker's first request while it runs alone: the queue
     * is shared, so what is not taken here waits for another worker or for this
     * one to take requests again. Nor once the worker is to retire, which a
     * request admitted in this loop can decide: its exit scheduled, the worker
     * past WORKER_MAX_MEMORY_MIB, or memory_limit it could not put back. */
    while (sched->fiber_count < OXPHP_MAX_FIBERS && sched->session_holder == NULL
           && sched->first_alone == NULL && !sched->retiring
           && !oxphp_bridge_is_exit_scheduled() && !oxphp_worker_past_max_memory()
           && !oxphp_fiber_heap_limit_lost()) {
        int rc = oxphp_bridge_worker_try_recv();
        if (rc == -1) return -1; /* shutdown */
        if (rc == 1) break;     /* empty */

        /* Got a request — prepare TLS and create fiber.
         *
         * IMPORTANT: Do NOT call oxphp_soft_reset() here! It resets global
         * PHP thread state (SG headers, PG superglobals, output buffers)
         * which would clobber suspended fibers' saved state.
         *
         * Instead, prepare_request handles Rust TLS setup, and
         * oxphp_fiber_init_request_state() does a targeted per-fiber init
         * (fresh superglobals, clean SAPI headers) without tearing down the
         * output layer. */
        oxphp_fiber_release_between_requests(sched);

        oxphp_bridge_prepare_request();

        oxphp_fiber_init_request_state();

        /* Increment counter at request START (mirror of fast path in
         * oxphp_sapi.c). Keeps sched->total_requests_done as a mirror of
         * bridge state, used by exit-condition checks downstream. */
        sched->total_requests_done = oxphp_bridge_increment_requests_done();

        /* Create or reuse fiber (captures the request's cancel cell) */
        oxphp_request_fiber *fiber = oxphp_scheduler_create_fiber(
            sched, sched->shared_fci, sched->shared_fcc);

        /* Say what the worker is carrying before running the handler, the way
         * the fast path does. The serve loop publishes the census once per
         * turn, and a turn spans this whole tick — so between here and the
         * loop's next reading stands the handler below, for as long as it
         * takes. A scrape landing in that window would otherwise read the
         * count from before this request was admitted, and where the loop
         * entered the tick only to poll deferred drains that is a nought
         * reported by a worker executing a request. */
        oxphp_bridge_report_request_fibers(sched->fiber_count);

        /* Fresh or recycled, a new request is always a start, never a resume. */
        oxphp_scheduler_start_fiber(sched, fiber);

        /* Check if it completed immediately (no suspend) */
        if (fiber->completed) {
            oxphp_scheduler_finalize_fiber(sched, fiber);
        }

        work_done = 1;
    }

    /* 2. Check completed async awaits (or expired per-call await deadlines). */
    {
        /* Snapshot the clock once per tick, not per fiber. */
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;

        oxphp_request_fiber *fiber = sched->fibers_head;
        while (fiber) {
            oxphp_request_fiber *next = fiber->next; /* save — finalize may unlink */

            if (fiber->suspend_reason == OXPHP_SUSPEND_AWAIT) {
                /* Resume when the awaited promise is ready or the fiber was
                 * cancelled; otherwise unwind the await once its per-call
                 * deadline elapses. Mirrors the task scheduler so a worker-mode
                 * request fiber honours await($p, timeout) instead of blocking
                 * until the promise settles — a ready result / cancellation
                 * takes precedence over the deadline. */
                bool ready = fiber->cancel_requested
                             || oxphp_bridge_await_poll(fiber->suspend_data.promise_id);
                bool deadline = !ready && fiber->await_deadline_ns != 0
                                && now_ns >= fiber->await_deadline_ns;
                if (deadline) {
                    fiber->timed_out = true;
                }
                if (ready || deadline) {
                    oxphp_fiber_clear_suspend(fiber);
                    oxphp_scheduler_resume_fiber(sched, fiber, NULL);

                    if (fiber->completed) {
                        oxphp_scheduler_finalize_fiber(sched, fiber);
                    }
                    work_done = 1;
                }
            }
            /* TODO: AWAIT_ALL, AWAIT_ANY — similar pattern */

            fiber = next;
        }
    }

    /* 2b. Drain sweep, two phases. Soft phase (is_draining, or the worker
     * retiring): unwind only fibers whose request holds an OPEN stream — their
     * response never finishes on its own, and the client is built to reconnect.
     * A streaming request inside or past oxphp_finish_request() is not open: its
     * response is being completed or is complete, and its remaining background
     * work is ordinary. An ordinary request suspended in a short await/sleep is
     * left alone; it resumes normally and has what is left of the drain window,
     * or of the worker's retire grace, to finish with a real response. So is a
     * stream already unwound for a cancellation, this sweep's or any other:
     * what parks then is its shutdown functions, which end on their own.
     * Hard phase (is_drain_hard, latched at the drain deadline): unwind EVERY
     * suspended fiber — the broadcast vm_interrupt kick only reaches running
     * code, so this sweep is the only thing that can end a suspended straggler.
     * For each victim: mark drain_kill and resume; the suspend point sees the
     * mark and bails uncatchably via zend_error_noreturn — a user try/catch
     * cannot swallow it, and registered shutdown functions still run. Covers
     * SLEEP and every AWAIT variant, and every fiber on the worker — not just
     * the one a single per-thread vm_interrupt would reach. The CAS on the
     * cell is observability only (response cancel_reason, metrics); the kill
     * must not depend on it — the cell can already hold ClientAbort/Timeout,
     * and a resume that fell through would block forever in await_dispatch on
     * an unsettled promise. */
    if (oxphp_bridge_is_draining() || sched->retiring) {
        bool drain_hard = oxphp_bridge_is_drain_hard();
        oxphp_request_fiber *fiber = sched->fibers_head;
        while (fiber) {
            oxphp_request_fiber *next = fiber->next;
            bool stream_to_end = fiber->php_state.bridge_stream_mode
                            && !fiber->php_state.bridge_finishing
                            && fiber->cancel_delivered == OXPHP_UNWOUND_NONE;
            if (!fiber->completed && fiber->suspend_reason != OXPHP_SUSPEND_NONE
                && (drain_hard || stream_to_end)) {
                oxphp_bridge_set_cancel_reason_at(fiber->request_cancel_ptr,
                                                  OXPHP_CANCEL_SHUTDOWN);
                fiber->drain_kill = true;
                oxphp_fiber_clear_suspend(fiber);
                oxphp_scheduler_resume_fiber(sched, fiber, NULL);
                if (fiber->completed) {
                    oxphp_scheduler_finalize_fiber(sched, fiber);
                }
                work_done = 1;
            }
            fiber = next;
        }
    }

    /* 3. Check expired timers */
    {
        uint64_t ready_ids[32];
        uint32_t count = oxphp_bridge_timer_poll(ready_ids, 32);
        for (uint32_t i = 0; i < count; i++) {
            oxphp_request_fiber *fiber = sched->fibers_head;
            while (fiber) {
                oxphp_request_fiber *next = fiber->next;
                if (fiber->suspend_reason == OXPHP_SUSPEND_SLEEP
                    && fiber->suspend_data.timer_id == ready_ids[i]) {
                    oxphp_fiber_clear_suspend(fiber);
                    oxphp_scheduler_resume_fiber(sched, fiber, NULL);
                    if (fiber->completed) {
                        oxphp_scheduler_finalize_fiber(sched, fiber);
                    }
                    work_done = 1;
                    break;
                }
                fiber = next;
            }
        }
    }

    /* 3b. Resume fibers whose descriptor became ready (or whose read/write
     * deadline elapsed). Hooked socket I/O parks a request fiber here instead
     * of blocking the worker thread inside a wait of its own. */
    {
        oxphp_request_fiber *ready[OXPHP_MAX_FIBERS];
        uint32_t count = oxphp_io_collect_ready(sched, ready, OXPHP_MAX_FIBERS);
        for (uint32_t i = 0; i < count; i++) {
            /* Re-check each entry instead of trusting the batch. Every other
             * pass re-reads the list between resumes because a resume runs PHP
             * and a finalize unlinks fibers; nothing today makes one fiber's
             * resume finalize another, and this is what keeps that assumption
             * from being load-bearing here alone. */
            if (ready[i]->completed
                || ready[i]->suspend_reason != OXPHP_SUSPEND_IO_WAIT) {
                continue;
            }
            oxphp_fiber_clear_suspend(ready[i]);
            oxphp_scheduler_resume_fiber(sched, ready[i], NULL);
            if (ready[i]->completed) {
                oxphp_scheduler_finalize_fiber(sched, ready[i]);
            }
            work_done = 1;
        }
    }

    /* 4. Drain orphaned promises of finished fibers, non-blocking. A request's
     * end moves its still-running fire-and-forget promises here instead of
     * block_on'ing on the worker thread; this poll releases each one's frozen
     * captures once its task settles (or its budget expires).
     *
     * A fatal there is nobody's: the request that dispatched the task has had
     * its answer. The window recovers from it and the worker carries on, as it
     * does after a request's fatal, and the breaker is left alone, since it
     * counts requests. Logged, because nothing else would say it happened. */
    if (!oxphp_serve_loop_poll_deferred_drains()) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "oxphp: worker %d: a fatal error or an out-of-memory error ended "
                 "the release of an async task a finished request left running",
                 oxphp_bridge_get_worker_id());
        if (sapi_module.log_message != NULL) {
            sapi_module.log_message(msg, OXPHP_LOG_SERVER);
        }
    }

    return work_done;
}

/* ─── Async-task scheduler ─────────────────────────────────────
 *
 * Drives oxphp_async tasks through scheduler fibers so one async worker
 * thread can hold many tasks in-flight, each suspending at its await /
 * sleep / channel boundary. The Rust driver loop (src/executor/
 * async_pool.rs) calls spawn → tick → poll_completed → release through
 * the bridge forwarders registered at MINIT.
 *
 * Reuses the HTTP fiber struct (oxphp_request_fiber + its task_* fields).
 * Unlike HTTP request fibers, task fibers carry no per-request superglobal /
 * SAPI-header / Rust-TLS state, so their switch wrappers
 * (oxphp_task_start_fiber(), oxphp_task_resume_fiber()) move less: concurrent
 * suspended tasks are otherwise kept apart by the Zend VM state
 * zend_fiber_switch_context carries per switching frame, which is the same
 * thing that keeps userland Fibers apart.
 * Superglobals stay shared on the worker
 * (background tasks are read-only w.r.t. them — same as the previous
 * synchronous model, which never reset superglobals between tasks).
 *
 * Lifecycle: spawn reconstructs the closure into the fiber's owned
 * task_fci/task_fcc and runs it to its first suspend or completion.
 * Completed fibers stay in the active list (flagged `completed`) until
 * the Rust driver drains them: poll_completed returns pointers into the
 * fiber's task_retval / task_exc_*, the driver serialises them, then
 * release tears the fiber down and recycles it. tick only advances
 * suspended fibers whose await/sleep is ready. */

/* Per-thread task scheduler. Async worker threads run exactly one; HTTP
 * worker threads never touch it. Lazily initialised on first spawn. */
static __thread oxphp_fiber_scheduler oxphp_task_sched;
static __thread bool oxphp_task_sched_inited = false;

static void oxphp_task_start_fiber(oxphp_fiber_scheduler *sched, oxphp_request_fiber *fiber);
static void oxphp_task_resume_fiber(oxphp_fiber_scheduler *sched,
                                    oxphp_request_fiber *fiber, zval *value);

/* A task that came back from its slice suspended takes its output buffers, directory,
 * mask, locale, mbstring settings and time zone with it. One that finished has put
 * all but its directory back already, and leaves that for the next task's start
 * to undo: the fiber goes on to that task, and what was parked on it would be
 * handed to that task's first resume. */
static void oxphp_task_park_thread_state(oxphp_request_fiber *fiber) {
    if (!fiber->completed) {
        oxphp_swallowed_fatal_park(fiber);
        oxphp_output_stack_park(fiber);
        oxphp_fiber_park_settings(fiber);
    }
}

/* The end of a pool thread's request has PHP end the Fiber of a task still waiting, by
 * resuming it, ahead of oxphp_async_sched_shutdown(). Its output buffers are on the thread
 * for that: one that waits in an output handler goes back into the code that takes the
 * handler off the stack and frees it. So are its settings, which its finally blocks and
 * destructors write files and format under. A bailout out of it leaves both there, for
 * the request's end. */
static void oxphp_fiber_dtor_obj(zend_object *object) {
    oxphp_request_fiber *task = NULL;
    if (oxphp_task_sched_inited && oxphp_fiber_is_ours((zend_fiber *) object)) {
        task = oxphp_task_sched.fibers_head;
        while (task != NULL && (task->completed || &task->zf->std != object)) {
            task = task->next;
        }
    }
    if (task != NULL) {
        oxphp_output_stack_unpark(task);
        oxphp_fiber_unpark_settings(task);
    }
    oxphp_next_fiber_handlers->dtor_obj(object);
    if (task != NULL) {
        oxphp_settings_to_floor();
        oxphp_output_stack_park(task);
    }
}

static inline oxphp_fiber_scheduler *oxphp_task_sched_get(void) {
    if (!oxphp_task_sched_inited) {
        oxphp_scheduler_init(&oxphp_task_sched);
        oxphp_scheduler_own_putenv(&oxphp_task_sched);
        oxphp_cwd_own();
        oxphp_umask_own();
        oxphp_regional_floor_take();
        oxphp_task_sched_inited = true;
    }
    return &oxphp_task_sched;
}

/* Capture a pending PHP exception (EG(exception)) into malloc'd strings on
 * the fiber, then clear it, so the result can be propagated to the awaiter
 * after the task fiber unwinds. */
static void task_capture_exception(oxphp_request_fiber *fiber) {
    /* A task ended for suspending itself already has an outcome recorded. */
    oxphp_task_exc_free(fiber);

    zend_object *ex = EG(exception);
    zend_class_entry *ce = ex->ce;
    fiber->task_exc_class = oxphp_task_exc_class_or_fallback(strdup(ZSTR_VAL(ce->name)));

    zval rv;
    zval *msg_zv = zend_read_property(ce, ex, "message", sizeof("message") - 1, 1, &rv);
    if (msg_zv && Z_TYPE_P(msg_zv) == IS_STRING) {
        fiber->task_exc_message = strdup(Z_STRVAL_P(msg_zv));
    } else {
        fiber->task_exc_message = strdup("(unknown)");
    }
    zend_clear_exception();
}

/* Capture a fatal error (zend_bailout) into malloc'd strings on the fiber,
 * parsing the message the Rust error callback stashed via
 * oxphp_bridge_capture_fatal before the bailout. */
static void task_capture_fatal(oxphp_request_fiber *fiber) {
    /* As in task_capture_exception(). */
    oxphp_task_exc_free(fiber);

    char *fatal_msg = oxphp_bridge_pop_fatal();
    if (fatal_msg && strncmp(fatal_msg, "Uncaught ", 9) == 0) {
        const char *class_start = fatal_msg + 9;
        const char *colon = strchr(class_start, ':');
        if (colon && colon > class_start) {
            fiber->task_exc_class = oxphp_task_exc_class_or_fallback(
                strndup(class_start, (size_t)(colon - class_start)));
            const char *msg_start = colon + 2;
            const char *in_pos = strstr(msg_start, " in ");
            if (in_pos) {
                fiber->task_exc_message = strndup(msg_start, (size_t)(in_pos - msg_start));
            } else {
                fiber->task_exc_message = strdup(msg_start);
            }
        } else {
            fiber->task_exc_class = oxphp_task_exc_class_or_fallback(strdup("Error"));
            fiber->task_exc_message = strdup(fatal_msg);
        }
        free(fatal_msg);
    } else if (fatal_msg) {
        fiber->task_exc_class = oxphp_task_exc_class_or_fallback(strdup("Error"));
        fiber->task_exc_message = fatal_msg; /* transfer ownership */
    } else {
        fiber->task_exc_class = oxphp_task_exc_class_or_fallback(strdup("Error"));
        fiber->task_exc_message = strdup("Fatal error in async closure");
    }
}

static void oxphp_task_last_error_release(void) {
    if (PG(last_error_message)) {
        zend_string_release(PG(last_error_message));
        PG(last_error_message) = NULL;
    }
    if (PG(last_error_file)) {
        zend_string_release(PG(last_error_file));
        PG(last_error_file) = NULL;
    }
    PG(last_error_type) = 0;
    PG(last_error_lineno) = 0;
}

/* A task's last error is its own, taken off the thread at the end of each of
 * its slices by the move step 1b of oxphp_fiber_save_php_state() makes for a
 * request, so that no task's stands there between its slices. For code that is
 * not in OPcache's shared memory, the message and file it names can be in the
 * memory of the request that dispatched the task, which can end once the
 * task's result is sent; a copy another task took of it in the meantime would
 * outlive that memory. A finished task's goes with its payload, before that
 * send. */
static void oxphp_task_last_error_park(oxphp_request_fiber *fiber) {
    fiber->php_state.last_error_type = PG(last_error_type);
    fiber->php_state.last_error_lineno = PG(last_error_lineno);
    fiber->php_state.last_error_message = PG(last_error_message);
    fiber->php_state.last_error_file = PG(last_error_file);
    PG(last_error_type) = 0;
    PG(last_error_lineno) = 0;
    PG(last_error_message) = NULL;
    PG(last_error_file) = NULL;
}

/* And back for its next slice, giving up whatever a step outside every slice
 * left there instead of letting the task read it as its own. */
static void oxphp_task_last_error_unpark(oxphp_request_fiber *fiber) {
    oxphp_task_last_error_release();
    PG(last_error_type) = fiber->php_state.last_error_type;
    PG(last_error_lineno) = fiber->php_state.last_error_lineno;
    PG(last_error_message) = fiber->php_state.last_error_message;
    PG(last_error_file) = fiber->php_state.last_error_file;
    fiber->php_state.last_error_type = 0;
    fiber->php_state.last_error_lineno = 0;
    fiber->php_state.last_error_message = NULL;
    fiber->php_state.last_error_file = NULL;
}

/* Switch into a task fiber to run a NEW task — a fresh fiber whose loop begins
 * at its entry, or a recycled one parked at the bottom of that loop.
 * Task-side mirror of oxphp_scheduler_start_fiber; a task carries no HTTP
 * request state, so the C-stack bounds are all it installs, and its last error
 * and the class names it is autoloading all it takes back out. A new task
 * starts with no last error, and in the normal error mode as a request does: the
 * driver runs PHP between tasks too, in the destructors of what it frees, and
 * what that leaves standing is not the task's — a fatal there inside `new PDO()`,
 * caught by the driver's window, leaves that call's mode. A resume needs no
 * reset: it puts the task's own mode back. */
static void oxphp_task_start_fiber(oxphp_fiber_scheduler *sched, oxphp_request_fiber *fiber) {
    /* As oxphp_scheduler_start_fiber() does, for the task's sake. */
    oxphp_recover_from_reported_oom();
    oxphp_settings_to_floor();

    sched->current = fiber;

    void *saved_stack_base = EG(stack_base);
    void *saved_stack_limit = EG(stack_limit);
    oxphp_fiber_install_stack_limits(fiber);

    oxphp_task_last_error_release();
    zend_replace_error_handling(EH_NORMAL, NULL, NULL);
#if PHP_VERSION_ID >= 80600
    php_stream_error_state_cleanup();
#endif
    oxphp_fiber_enter(fiber, NULL);
    oxphp_task_park_thread_state(fiber);
    oxphp_task_last_error_park(fiber);
    oxphp_error_mode_park(fiber);
    oxphp_error_handler_park(fiber);
    oxphp_stream_errors_park(fiber);
    oxphp_fiber_park_autoloading(fiber);

    EG(stack_base) = saved_stack_base;
    EG(stack_limit) = saved_stack_limit;
    sched->current = NULL;
}

/* Resume a suspended task fiber. Task-side mirror of
 * oxphp_scheduler_resume_fiber, with no request state to re-install: it moves
 * the C-stack bounds, and the task's last error and the class names it is
 * autoloading in for the slice and back out after it. */
static void oxphp_task_resume_fiber(oxphp_fiber_scheduler *sched,
                                    oxphp_request_fiber *fiber, zval *value) {
    /* As oxphp_scheduler_start_fiber() does, for the task's sake. */
    oxphp_recover_from_reported_oom();

    sched->current = fiber;
    oxphp_current_fiber = fiber;

    void *saved_stack_base = EG(stack_base);
    void *saved_stack_limit = EG(stack_limit);
    oxphp_fiber_install_stack_limits(fiber);

    oxphp_task_last_error_unpark(fiber);
    oxphp_error_mode_unpark(fiber);
    oxphp_error_handler_take_back(fiber);
    oxphp_stream_errors_unpark(fiber);
    oxphp_fiber_unpark_autoloading(fiber);
    oxphp_fiber_unpark_settings(fiber);
    oxphp_swallowed_fatal_unpark(fiber);
    oxphp_output_stack_unpark(fiber);
    oxphp_fiber_enter(fiber, value);
    oxphp_task_park_thread_state(fiber);
    oxphp_task_last_error_park(fiber);
    oxphp_error_mode_park(fiber);
    oxphp_error_handler_park(fiber);
    oxphp_stream_errors_park(fiber);
    oxphp_fiber_park_autoloading(fiber);

    EG(stack_base) = saved_stack_base;
    EG(stack_limit) = saved_stack_limit;
    oxphp_current_fiber = NULL;
    sched->current = NULL;
}

int64_t oxphp_async_sched_spawn(void *op_array, void *static_vars,
                                int bind_this, uint32_t argc, void *args,
                                void *cancel_cell, int code_in_request_memory,
                                const void *task_trace) {
    oxphp_fiber_scheduler *sched = oxphp_task_sched_get();

    if (sched->fiber_count >= OXPHP_MAX_FIBERS) {
        return -1; /* at per-worker capacity */
    }

    oxphp_request_fiber *fiber = oxphp_fiber_take_free(sched);
    if (fiber == NULL) {
        fiber = ecalloc(1, sizeof(oxphp_request_fiber));
        oxphp_fibers_created++;
        oxphp_fiber_make_object(fiber);
    }

    fiber->fiber_id = oxphp_next_fiber_id++;
    fiber->owner_sched = sched;
    fiber->task_mode = true;
    fiber->cancel_requested = false;
    fiber->timed_out = false;
    fiber->await_deadline_ns = 0;
    fiber->cancel_cell = (_Atomic(uint8_t) *)cancel_cell;
    fiber->task_trace = task_trace;
    fiber->request_cancel_ptr = NULL; /* task fibers carry no HTTP request cell */
    oxphp_fiber_clear_suspend(fiber);
    oxphp_fiber_reset_outcome(fiber);
    fiber->consecutive_errors = 0;
    fiber->task_args = NULL;
    fiber->task_argc = 0;
    fiber->task_exc_class = NULL;
    fiber->task_exc_message = NULL;
    fiber->task_code_in_request_memory = code_in_request_memory != 0;
    ZVAL_UNDEF(&fiber->task_retval);
    ZVAL_UNDEF(&fiber->task_closure);
    fiber->task_static_vars = NULL;

    /* Link into the active list */
    fiber->prev = sched->fibers_tail;
    fiber->next = NULL;
    if (sched->fibers_tail) {
        sched->fibers_tail->next = fiber;
    } else {
        sched->fibers_head = fiber;
    }
    sched->fibers_tail = fiber;
    sched->fiber_count++;

    /* A bound task gets a BorrowedProxy created here, on the task's thread.
     * The dispatching request's object lives in that request's memory, which
     * is torn down when the request ends — and the task can outlive it. The
     * closure takes its own reference to the proxy, so ours is dropped right
     * after reconstruction. */
    zval this_proxy;
    zval *this_zv = NULL;
    if (bind_this) {
        oxphp_create_borrow_proxy(&this_proxy);
        this_zv = &this_proxy;
    }

    /* Reconstruct the closure into the fiber's owned task_fci/task_fcc.
     * On the same thread as the call, so MAP_PTR fixups apply correctly. */
    char *exc_class = NULL;
    char *exc_message = NULL;
#if PHP_VERSION_ID >= 80600
    oxphp_closure_this *closure_this = this_zv ? Z_OBJ_P(this_zv) : NULL;
#else
    oxphp_closure_this *closure_this = this_zv;
#endif
    int rc = oxphp_reconstruct_async_closure(
            (zend_op_array *)op_array, (HashTable *)static_vars, closure_this,
            &fiber->task_closure, &fiber->task_fci, &fiber->task_fcc,
            &fiber->task_static_vars, &exc_class, &exc_message);
    if (this_zv) {
        /* Without registering a possible root, which on the driver could start
         * a collection there (oxphp_fiber_drop_switch_value()), and the proxy
         * needs none: only the closure can hold it yet, so it closes no cycle.
         * Where the reconstruction failed first, this frees it. */
        zval_ptr_dtor_nogc(this_zv);
    }
    if (rc != 0) {
        /* Reconstruction failed — surface as a completed-with-exception
         * fiber so the driver gets a normal error result via poll. The
         * fiber is never entered; its context (if newly created) stays
         * valid and free_list-safe. */
        fiber->task_exc_class = oxphp_task_exc_class_or_fallback(exc_class);
        fiber->task_exc_message = exc_message;
        fiber->completed = true;
        return (int64_t)fiber->fiber_id;
    }

    /* args are borrowed from the Rust driver (freed by it after release) */
    fiber->task_args = (zval *)args;
    fiber->task_argc = argc;

    /* Run to the first suspend or to completion. A recycled fiber is started,
     * never resumed: a resume is what a suspended task gets. */
    oxphp_task_start_fiber(sched, fiber);

    return (int64_t)fiber->fiber_id;
}

bool oxphp_async_sched_io_backoff(int64_t ns) {
    if (!oxphp_task_sched_inited) return false;
    return oxphp_scheduler_io_backoff(&oxphp_task_sched, ns);
}

uint64_t oxphp_async_sched_next_deadline_ns(void) {
    if (!oxphp_task_sched_inited) {
        return 0;
    }
    oxphp_fiber_scheduler *sched = &oxphp_task_sched;

    uint64_t earliest = 0;
    for (oxphp_request_fiber *fiber = sched->fibers_head; fiber; fiber = fiber->next) {
        if (fiber->completed) {
            continue;
        }
        uint64_t deadline = 0;
        if (fiber->suspend_reason == OXPHP_SUSPEND_AWAIT) {
            deadline = fiber->await_deadline_ns; /* per-call await timeout */
        } else if (fiber->suspend_reason == OXPHP_SUSPEND_IO_WAIT) {
            deadline = fiber->suspend_data.io.deadline_ns; /* socket read/write */
        }
        if (deadline != 0 && (earliest == 0 || deadline < earliest)) {
            earliest = deadline;
        }
    }
    if (earliest == 0) {
        return 0;
    }

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    /* Already elapsed reports 1 rather than 0: zero is how the caller is told
     * there is no deadline at all, and the difference decides whether it waits
     * out its backoff or comes straight back for the tick that acts on it. */
    return earliest > now_ns ? earliest - now_ns : 1;
}

/* What the async worker's driver has the engine do between tasks runs from
 * Rust, with no PHP frame and no zend_try above it. It can run userland — a
 * destructor, the finally blocks of a generator — and a fatal in it, or an
 * exception the engine turns into one because no frame is there to catch it,
 * bails out, which with no catch to land in exits the process. So each step
 * runs under a catch of its own and is recovered from as the fiber loop
 * recovers from a task's fatal, and an exception left standing is dropped when
 * the window closes. The engine's own report of the failure is
 * all that is left of it: the copy kept for a task's awaiter is dropped, since
 * no task is left to hand it to, and the next task to bail out with no report
 * of its own would be handed it as its cause. */
#define OXPHP_TASK_WINDOW_STEP(mark, step)        \
    zend_try {                                    \
        step;                                     \
    } zend_catch {                                \
        oxphp_recover_from_bailout(mark);         \
        free(oxphp_bridge_pop_fatal());           \
    } zend_end_try()

/* The close drops what the steps left standing: an exception, the last error,
 * on 8.5 the backtrace of the last fatal, and a file mode mask. That backtrace
 * can also be a sleeping task's, since tasks share it, which loses it here as it
 * would to any error raised meanwhile. No task is left to own what a step
 * raised, and the result of the task whose release raised it can be sent next,
 * to the request whose memory it may name (see oxphp_task_last_error_park). The
 * backtrace goes first and under a catch, since releasing it runs destructors;
 * the exception after it, since its destructor can raise an error. */
static void oxphp_task_window_close(oxphp_vm_stack_mark *mark) {
#if PHP_VERSION_ID >= 80500
    OXPHP_TASK_WINDOW_STEP(mark, oxphp_fatal_backtrace_release());
#endif
    oxphp_serve_loop_drop_exception(mark);
    oxphp_task_last_error_release();
    oxphp_recover_from_reported_oom();
    oxphp_umask_end();
}

/* Release the promises of tasks that tasks on this thread dispatched and did
 * not await (see oxphp_task_end_orphans_guarded): once such a task has stopped,
 * or, with its code in OPcache shared memory, once the drain budget has run out.
 * The bridge raises a bailout the release held back, hence the window. */
static void oxphp_task_poll_drains_guarded(void) {
    if (!oxphp_bridge_has_deferred_drains()) {
        return;
    }
    oxphp_vm_stack_mark mark;
    oxphp_window_mark(&mark);
    OXPHP_TASK_WINDOW_STEP(&mark, oxphp_bridge_poll_deferred_drains());
    oxphp_task_window_close(&mark);
}

int oxphp_async_sched_tick(void) {
    if (!oxphp_task_sched_inited) {
        return 0;
    }
    oxphp_fiber_scheduler *sched = &oxphp_task_sched;

    /* Set by every resume a readiness decided: an awaited promise that
     * settled, an await deadline that elapsed, a sleep timer that fired, a
     * descriptor that became readable or one whose read/write deadline ran
     * out. The driver reads it as "this tick did
     * work" and restarts its idle backoff from the floor, so a fiber woken by
     * another thread is not followed by a wait that has nothing to wait for.
     *
     * A resume that only cancellation asked for is deliberately not counted.
     * The driver re-issues the cancellation on every iteration for as long as
     * the awaiter's flag is set, so a task that catches the unwind and parks
     * again would report progress forever and hold the driver at its floor. */
    int resumed = 0;

    /* Resume fibers whose awaited promise is ready */
    {
        oxphp_request_fiber *fiber = sched->fibers_head;
        while (fiber) {
            oxphp_request_fiber *next = fiber->next;
            if (!fiber->completed && fiber->suspend_reason == OXPHP_SUSPEND_AWAIT) {
                /* Resume when the awaited promise is ready, or when the task
                 * was cancelled — the suspend point unwinds on cancellation
                 * regardless of whether a result has arrived. A ready result or
                 * a cancellation takes precedence over the deadline so a promise
                 * that settles on the same tick still delivers its value.
                 * Cancellation is read first so a cancelled fiber does not
                 * consume a result the poll would hand it. */
                bool ready = !fiber->cancel_requested
                             && oxphp_bridge_await_poll(fiber->suspend_data.promise_id);
                if (fiber->cancel_requested || ready) {
                    oxphp_fiber_clear_suspend(fiber);
                    oxphp_task_resume_fiber(sched, fiber, NULL);
                    if (ready) {
                        resumed = 1;
                    }
                } else if (fiber->await_deadline_ns != 0) {
                    /* Per-call await timeout: unwind the await once the deadline
                     * elapses so the cooperative fiber path honours the timeout
                     * instead of blocking until the promise settles. */
                    struct timespec ts;
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL
                                      + (uint64_t)ts.tv_nsec;
                    if (now_ns >= fiber->await_deadline_ns) {
                        fiber->timed_out = true;
                        oxphp_fiber_clear_suspend(fiber);
                        oxphp_task_resume_fiber(sched, fiber, NULL);
                        resumed = 1;
                    }
                }
            }
            fiber = next;
        }
    }

    /* Force-resume sleeping or descriptor-waiting fibers that were cancelled
     * (awaiter gave up) — the suspend point unwinds on cancellation instead of
     * waiting out the timer or the peer. Mirrors the await branch above;
     * without it a task parked in oxphp_sleep()/oxphp_usleep() or in a hooked
     * socket read would run its full duration before unwinding. */
    {
        oxphp_request_fiber *fiber = sched->fibers_head;
        while (fiber) {
            oxphp_request_fiber *next = fiber->next;
            if (!fiber->completed
                && (fiber->suspend_reason == OXPHP_SUSPEND_SLEEP
                    || fiber->suspend_reason == OXPHP_SUSPEND_IO_WAIT)
                && fiber->cancel_requested) {
                oxphp_fiber_clear_suspend(fiber);
                oxphp_task_resume_fiber(sched, fiber, NULL);
            }
            fiber = next;
        }
    }

    /* Resume fibers whose sleep timer expired */
    {
        uint64_t ready_ids[32];
        uint32_t count = oxphp_bridge_timer_poll(ready_ids, 32);
        for (uint32_t i = 0; i < count; i++) {
            oxphp_request_fiber *fiber = sched->fibers_head;
            while (fiber) {
                oxphp_request_fiber *next = fiber->next;
                if (!fiber->completed && fiber->suspend_reason == OXPHP_SUSPEND_SLEEP
                    && fiber->suspend_data.timer_id == ready_ids[i]) {
                    oxphp_fiber_clear_suspend(fiber);
                    oxphp_task_resume_fiber(sched, fiber, NULL);
                    resumed = 1;
                    break;
                }
                fiber = next;
            }
        }
    }

    /* Resume fibers whose descriptor became ready (or whose read/write
     * deadline elapsed) — the task-side mirror of the HTTP scheduler's
     * readiness pass, so hooked socket I/O multiplexes async tasks too. */
    {
        oxphp_request_fiber *ready[OXPHP_MAX_FIBERS];
        uint32_t count = oxphp_io_collect_ready(sched, ready, OXPHP_MAX_FIBERS);
        for (uint32_t i = 0; i < count; i++) {
            /* Same per-entry re-check as the HTTP scheduler's readiness pass:
             * the list is read once before the resumes, so each entry is
             * confirmed still parked before it is woken. */
            if (ready[i]->completed
                || ready[i]->suspend_reason != OXPHP_SUSPEND_IO_WAIT) {
                continue;
            }
            oxphp_fiber_clear_suspend(ready[i]);
            oxphp_task_resume_fiber(sched, ready[i], NULL);
            resumed = 1;
        }
    }

    oxphp_task_poll_drains_guarded();

    return resumed;
}

int64_t oxphp_async_sched_poll_completed(void **out_retval,
                                         const char **out_exc_class,
                                         const char **out_exc_message) {
    if (out_retval != NULL) {
        *out_retval = NULL;
    }
    if (out_exc_class != NULL) {
        *out_exc_class = NULL;
    }
    if (out_exc_message != NULL) {
        *out_exc_message = NULL;
    }
    if (!oxphp_task_sched_inited) {
        return -1;
    }
    oxphp_fiber_scheduler *sched = &oxphp_task_sched;

    for (oxphp_request_fiber *fiber = sched->fibers_head; fiber; fiber = fiber->next) {
        if (fiber->completed) {
            if (out_retval != NULL) {
                *out_retval = &fiber->task_retval;
            }
            if (out_exc_class != NULL) {
                *out_exc_class = fiber->task_exc_class;
            }
            if (out_exc_message != NULL) {
                *out_exc_message = fiber->task_exc_message;
            }
            return (int64_t)fiber->fiber_id;
        }
    }
    return -1;
}

/* Releases the closure a finished task ran, what it returned and the copies of
 * the error handler its calls of it kept, each in a step of the driver's window
 * (see OXPHP_TASK_WINDOW_STEP). The driver has serialized the result by then.
 * Each is off the fiber before it goes, so that nothing a bailout interrupts is
 * released again — the copies one at a time, by the release itself, which the
 * steps repeat until none is left: what the window leaves, the teardown after it
 * releases under no catch. */
static void oxphp_task_release_payload_guarded(oxphp_request_fiber *fiber) {
    zval closure, retval;
    ZVAL_COPY_VALUE(&closure, &fiber->task_closure);
    ZVAL_COPY_VALUE(&retval, &fiber->task_retval);
    HashTable *statics = fiber->task_static_vars;
    ZVAL_UNDEF(&fiber->task_closure);
    ZVAL_UNDEF(&fiber->task_retval);
    fiber->task_static_vars = NULL;

    oxphp_vm_stack_mark mark;
    oxphp_window_mark(&mark);
    OXPHP_TASK_WINDOW_STEP(&mark, zval_ptr_dtor(&closure));
    OXPHP_TASK_WINDOW_STEP(&mark, zval_ptr_dtor(&retval));
    /* Once even with no copy kept: the mark of a call gone unrecorded can outlast
     * the copies, and the next task on this fiber would lend nothing. */
    do {
        OXPHP_TASK_WINDOW_STEP(&mark, oxphp_error_handler_calls_release(fiber));
    } while (fiber->error_handler_calls.count > 0);
    /* Last: the closure reads the table, and so can a value the task returned
     * that holds the closure, such as a generator. */
    if (statics) {
        OXPHP_TASK_WINDOW_STEP(&mark, zend_array_destroy(statics));
    }
    oxphp_task_window_close(&mark);
}

/* Cancels the tasks a finished task dispatched and did not await, as the end of
 * a request cancels those of the request: their promises are owned by its
 * fiber_id. They are drained on this thread by oxphp_task_poll_drains_guarded,
 * and the driver holds the finished task's result while one whose code is in
 * request memory still runs (src/executor/async_pool.rs). The bridge raises a
 * bailout the cleanup held back, hence the window. */
static void oxphp_task_end_orphans_guarded(oxphp_request_fiber *fiber) {
    oxphp_vm_stack_mark mark;
    oxphp_window_mark(&mark);
    OXPHP_TASK_WINDOW_STEP(&mark,
        oxphp_bridge_cleanup_promises_for_fiber(fiber->fiber_id));
    oxphp_task_window_close(&mark);
}

/* Tear down a finished task fiber and hand it to the reuse pool. The caller has
 * established fiber->completed; the driver has already drained its retval. */
static void oxphp_task_recycle_fiber(oxphp_fiber_scheduler *sched,
                                     oxphp_request_fiber *fiber) {
    oxphp_task_release_payload_guarded(fiber);
    oxphp_fiber_free_task_payload(fiber);
    fiber->task_args = NULL;
    fiber->task_argc = 0;
    oxphp_unload_failed(fiber);

    /* Unlink from the active list */
    if (fiber->prev) {
        fiber->prev->next = fiber->next;
    } else {
        sched->fibers_head = fiber->next;
    }
    if (fiber->next) {
        fiber->next->prev = fiber->prev;
    } else {
        sched->fibers_tail = fiber->prev;
    }
    sched->fiber_count--;

    /* Recycle: the parked loop keeps the fiber's stacks alive for reuse, so the
     * Fiber object is kept too; one whose loop is not, having never run, is
     * replaced as it is taken off the free list. Clear the suspension first, so
     * no fiber sits on the free list still describing a descriptor wait. */
    oxphp_fiber_clear_suspend(fiber);
    fiber->next = sched->free_list;
    sched->free_list = fiber;
}

void oxphp_async_sched_release(int64_t fiber_id) {
    if (!oxphp_task_sched_inited) {
        return;
    }
    oxphp_fiber_scheduler *sched = &oxphp_task_sched;

    oxphp_request_fiber *fiber = sched->fibers_head;
    while (fiber && (int64_t)fiber->fiber_id != fiber_id) {
        fiber = fiber->next;
    }
    if (!fiber) {
        return;
    }

    /* Guard against a future caller, not against a state the current one can
     * reach: the driver releases only what poll_completed has just handed back
     * (src/executor/async_pool.rs), so the coroutine is parked at the bottom of
     * its loop by construction. It stays a runtime check because the contract
     * crosses an FFI boundary, and because releasing a still-suspended fiber
     * would later resume it into a foreign closure and free the payload its own
     * task is running on. ZEND_ASSERT cannot stand in: in a release build it is
     * ZEND_ASSUME, which would license the compiler to delete this branch. */
    if (!fiber->completed) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "oxphp: async task fiber %llu is still suspended — not recycling it",
                 (unsigned long long)fiber->fiber_id);
        oxphp_log_server(msg);
        return;
    }

    oxphp_task_end_orphans_guarded(fiber);
    oxphp_task_recycle_fiber(sched, fiber);

    /* With the last of what the task held gone, memory_limit that still cannot
     * be put back in force is held by something that outlives it, every task
     * the thread runs next fails as soon as it needs a new chunk, and only a
     * fresh thread starts without that: the pool replaces this one. */
    if (!oxphp_fiber_heap_back_under_limit() && !oxphp_bridge_is_exit_scheduled()) {
        oxphp_log_server("oxphp: async worker retiring: more than memory_limit is still "
                         "in use after an error reported past the limit, so the limit "
                         "cannot be put back in force");
        oxphp_bridge_schedule_exit();
    }
}

int oxphp_async_sched_cancel(int64_t fiber_id) {
    if (!oxphp_task_sched_inited) {
        return 0;
    }
    oxphp_fiber_scheduler *sched = &oxphp_task_sched;

    for (oxphp_request_fiber *fiber = sched->fibers_head; fiber; fiber = fiber->next) {
        if ((int64_t)fiber->fiber_id == fiber_id) {
            fiber->cancel_requested = true;
            return 1;
        }
    }
    return 0;
}

void oxphp_async_sched_shutdown(void) {
    /* Tear down this thread's lazily-created task scheduler. The async worker
     * reaches this once via its single php_request_shutdown at thread exit
     * (through the extension RSHUTDOWN), while the executor heap is still live
     * for the zval dtors. Frees every active and free-list fiber's mmap'd C
     * stack and task payload. A no-op on threads that never spawned a task
     * (HTTP workers, bare CLI), and idempotent — `inited` is cleared so a
     * second shutdown finds nothing. */
    if (!oxphp_task_sched_inited) {
        return;
    }
    oxphp_scheduler_destroy(&oxphp_task_sched);
    oxphp_scheduler_release_putenv(&oxphp_task_sched);
    oxphp_cwd_release();
    oxphp_umask_end();
    oxphp_regional_floor_leave();
    oxphp_task_sched_inited = false;
}
