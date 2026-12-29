#include "php_oxphp_sapi.h"
#include "SAPI.h"
#include "oxphp_bridge.h"
#include "oxphp_fiber.h"
#include "Zend/zend_API.h"
#include "Zend/zend_closures.h"
#include "Zend/zend_exceptions.h"
#include "Zend/zend_observer.h"
#include "Zend/zend_extensions.h"
#include "Zend/zend_attributes.h"
#include "Zend/zend_interfaces.h"
#include "Zend/zend_enum.h"
#include "Zend/zend_weakrefs.h"
#include "main/php_output.h"
#include "main/php_main.h"
#include "main/php_ini.h"
#include "ext/standard/basic_functions.h"
#include "ext/standard/head.h"
#include "ext/standard/php_filestat.h"
#include "ext/json/php_json.h"
#include "ext/json/php_json_parser.h"
#include "ext/spl/spl_exceptions.h"
#include "ext/session/php_session.h"
#include "main/php_network.h"
#include "main/php_variables.h"
#include "main/php_memory_streams.h"
/* PDO's own header, so that a claim can name the connection rather than the PHP
 * object holding it: PDO::ATTR_PERSISTENT reuses one pdo_dbh_t for every object
 * built from the same DSN, and an object address is recycled by the allocator
 * while a connection is not. Guarded because PDO is an optional extension whose
 * headers a build may not have — without them the object is the only identity
 * available, and the gap is reported at startup. */
#if defined(__has_include)
#  if __has_include("ext/pdo/php_pdo_driver.h")
#    include "ext/pdo/php_pdo_driver.h"
#    define OXPHP_HAVE_PDO_HEADERS 1
#  endif
#endif
/* mysqlnd's, so that a mysqli or pdo_mysql connection can be asked whether a
 * transaction is open on it. The connection is reached through the converter each
 * client registers with mysqlnd rather than through the client's own structures,
 * so neither client's headers are needed. Guarded as PDO's are. */
#if defined(__has_include)
#  if __has_include("ext/mysqlnd/mysqlnd.h") && __has_include("ext/mysqlnd/mysqlnd_reverse_api.h")
#    include "ext/mysqlnd/mysqlnd.h"
#    include "ext/mysqlnd/mysqlnd_reverse_api.h"
#    define OXPHP_HAVE_MYSQLND_HEADERS 1
#  endif
#endif
#include <inttypes.h>
#include <langinfo.h>
#include <limits.h>
#include <locale.h>
#include <stdlib.h>
#include <strings.h>
#include <stdatomic.h>
#include <time.h>
#include <poll.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/mman.h>

/* HTTP Request class */
static zend_class_entry *oxphp_http_request_ce = NULL;

/* HTTP Object API exception classes */
static zend_class_entry *oxphp_no_active_request_ce = NULL;
static zend_class_entry *oxphp_async_context_exc_ce = NULL;
static zend_class_entry *oxphp_worker_idle_exc_ce = NULL;
static zend_class_entry *oxphp_invalid_serve_ctx_exc_ce = NULL;

/* OxPHP\Server\Worker class */
static zend_class_entry *oxphp_worker_ce = NULL;
static zend_object_handlers oxphp_worker_object_handlers;

/* The instance Worker::current() hands out on this thread, UNDEF until the first
 * call of a request. The object lives in the request's heap and object store, so
 * it lasts exactly as long as the thread's PHP request: in worker mode and on an
 * async pool thread that is the whole thread, in traditional mode one HTTP
 * request. RSHUTDOWN releases it while the store is still alive; post-deactivate,
 * once PHP has shut the request's executor down, forgets whatever is left
 * without touching it, and the heap reset that ends the request frees it. That
 * covers a bailout that skipped the release, and a call made after our
 * RSHUTDOWN: PHP runs RSHUTDOWN in the reverse of the order modules started, so
 * a module that starts before this one — the session extension built into PHP,
 * as in the published images — shuts down after it, and its RSHUTDOWN writes a
 * session through a user save handler when one was registered without a
 * shutdown function. Forgetting in RINIT instead would come too late: such a
 * module also starts each request before this one, and session.auto_start
 * wakes objects up from the session there. */
static __thread zval oxphp_worker_singleton;

/* Per-thread re-entry sentinel for Worker::serve(). */
static __thread bool oxphp_serve_in_progress = false;

/* Whether the serve loop running or last run on this thread has left: after
 * settling the reason it left with, or by a long jump that sets none. Until
 * then Worker::exitReason() reads an exit asked for and not yet taken from
 * the two below. */
static __thread bool oxphp_serve_loop_left = false;

/* The exit_reason the serve loop on this thread is to leave with once the
 * requests in flight have finished (1 scheduled, 2 max memory), 0 until it
 * begins retiring. Kept once the loop has left, until a serve loop starts
 * again: Worker::isExitScheduled() reads it. */
static __thread uint8_t oxphp_serve_loop_retire_for = 0;

/* HTTP Object API supporting classes */
static zend_class_entry *oxphp_http_session_ce = NULL;
static zend_class_entry *oxphp_http_attributes_ce = NULL;
static zend_class_entry *oxphp_http_uploaded_file_ce = NULL;
static zend_class_entry *oxphp_http_trace_context_ce = NULL;

/* Decorator system class entries */
static zend_class_entry *oxphp_decorator_interface_ce = NULL;
static zend_class_entry *oxphp_decorator_context_ce = NULL;
static zend_class_entry *oxphp_decorator_rejected_ce = NULL;
static zend_class_entry *oxphp_decorator_stack_overflow_ce = NULL;

/* HTTP Interface class entries */
static zend_class_entry *oxphp_http_request_iface_ce = NULL;
static zend_class_entry *oxphp_http_session_iface_ce = NULL;
static zend_class_entry *oxphp_http_uploaded_file_iface_ce = NULL;
static zend_class_entry *oxphp_http_attributes_iface_ce = NULL;
static zend_class_entry *oxphp_http_trace_context_iface_ce = NULL;

/* Custom object handlers to block cloning */
static zend_object_handlers oxphp_http_request_handlers;
static zend_object_handlers oxphp_http_session_handlers;
static zend_object_handlers oxphp_http_uploaded_file_handlers;
static zend_object_handlers oxphp_http_attributes_handlers;
static zend_object_handlers oxphp_decorator_context_handlers;

/* A Context knows the call it was made for by its stack and its number there:
 * the frame's address alone is taken by the next call made at the same depth. */
typedef struct {
    uint64_t stack_id;
    uint64_t call;
    zend_object std;
} oxphp_dec_ctx_object;

static inline oxphp_dec_ctx_object *oxphp_dec_ctx_from(zend_object *obj)
{
    return (oxphp_dec_ctx_object *)((char *)obj - offsetof(oxphp_dec_ctx_object, std));
}

static zend_object *oxphp_dec_ctx_create(zend_class_entry *ce)
{
    oxphp_dec_ctx_object *ctx = zend_object_alloc(sizeof(oxphp_dec_ctx_object), ce);
    ctx->stack_id = 0;
    ctx->call = 0;
    zend_object_std_init(&ctx->std, ce);
    object_properties_init(&ctx->std, ce);
    return &ctx->std;
}

/* Decorator instance cache (TLS).
 * HashTable keyed by (fn_id, attr_index), fn_id being the registry's id for a
 * function's code and scope: every copy of a function that shares its run-time
 * cache shares its decorator instances. Emptied in RSHUTDOWN, while the object
 * store is alive, and forgotten in post-deactivate: its arData is in the
 * request heap, and a decorated call can come before this module's RINIT (an
 * object an auto-started session wakes up) or after its RSHUTDOWN (a session
 * save handler). */
static __thread HashTable decorator_instance_cache_ht;
static __thread int decorator_instance_cache_initialized = 0;

/* Counts the ids the registry has forgotten, on every thread: code one thread
 * frees can have instances in the cache of another (an oxphp_async() task runs
 * a closure whose code the dispatching request owns). A thread that finds the
 * count moved drops its instances of forgotten ids the next time it creates
 * one, not when the code is freed: that happens inside the engine's own
 * teardown, a garbage collection among others, where a decorator's destructor
 * must not run. The registry never hands an id out again, so until then those
 * instances are only unreachable. */
static uint32_t oxphp_dec_forgotten = 0;
static __thread uint32_t oxphp_dec_forgotten_seen = 0;

static inline zend_ulong oxphp_dec_cache_key(uintptr_t fn_id, uint32_t attr_index) {
    /* attr_index takes the low byte (cap 255 decorators per function). */
    return ((zend_ulong)fn_id << 8) | (attr_index & 0xFFu);
}

static inline void oxphp_dec_cache_ensure_init(void) {
    if (!decorator_instance_cache_initialized) {
        zend_hash_init(&decorator_instance_cache_ht, 16, NULL, ZVAL_PTR_DTOR, 0);
        decorator_instance_cache_initialized = 1;
    }
}

/* Called by the registry for each id it forgets, after it has. */
static void oxphp_dec_retire(uintptr_t fn_id)
{
    (void)fn_id;
    __atomic_fetch_add(&oxphp_dec_forgotten, 1, __ATOMIC_RELEASE);
}

/* ── Decorated calls in flight ──
 * One record per decorated call, from its begin to its end, on a stack of the
 * fiber context the call runs on: a call suspended inside a Fiber ends after
 * calls begun on another stack, and its end has to find its own record, not the
 * newest one on the thread.
 *
 * Records are written in chunks that never move, because begin and end hold a
 * record across calls into PHP that can begin more decorated calls. */
#define OXPHP_DEC_FRAMES_MAX 256
#define OXPHP_DEC_CHUNK 8

typedef struct {
    zend_execute_data *execute_data;
    /* Which stack and which of its calls; see oxphp_dec_ctx_object. */
    uint64_t stack_id;
    uint64_t call;
    uintptr_t fn_id;
    const char *target;
    const char *class_name;
    uint64_t object_id;
    uint64_t timestamp_ns;
    /* PHP decorators [0, php_done) are dealt with: before() ran, or the class was
     * not found and its bit in php_skipped is set. */
    uint32_t php_done;
    uint64_t php_skipped[2];
    /* Rust decorators whose on_begin ran, and what each of them returned for its
     * on_end. */
    uint32_t rust_begun;
    uint64_t rust_tokens[OXPHP_DECORATOR_RUST_MAX];
    /* The call's exception while its after() calls run; see
     * oxphp_decorator_dispatch_after(). */
    zend_object *set_aside;
} oxphp_dec_frame;

typedef struct oxphp_dec_stack {
    uint32_t depth;
    /* Unique in the process, unlike the stack's address. */
    uint64_t id;
    uint64_t calls;
    oxphp_dec_frame *chunks[OXPHP_DEC_FRAMES_MAX / OXPHP_DEC_CHUNK];
    /* Every stack of the thread, for the request's shutdown to end the calls a
     * context never will. */
    struct oxphp_dec_stack *prev, *next;
} oxphp_dec_stack;

/* Each context's stack lives in the context, in this slot, the main context's
 * included. Thread-local storage of this extension is dynamic (PHP loads it
 * with dlopen()) and each read goes through libc's resolver, too slow for every
 * decorated call; the slot is one load away from EG(). */
static int oxphp_dec_fiber_slot = -1;
/* Where no slot was left (ZEND_MAX_RESERVED_RESOURCES, 8.4.28, 8.5.13): each
 * context's stack by its address, slower but still one per context. */
static __thread HashTable *oxphp_dec_stacks_by_context;
/* Head of the list the stacks are on. The main context's is freed from here:
 * the engine frees that context in the executor's shutdown and tells no
 * observer (zend_fiber_shutdown(), 8.4.28, 8.5.13). */
static __thread oxphp_dec_stack *oxphp_dec_stacks;

/* Built without a static TSRM cache, this extension reads each EG() through a
 * call into libphp (tsrm_get_ls_cache(), 8.4.28, 8.5.13), which the compiler
 * cannot merge. Begin and end run on every decorated call, so they take the
 * globals once. */
#ifdef ZTS
# define OXPHP_DEC_EG() TSRMG_FAST_BULK(executor_globals_offset, zend_executor_globals *)
#else
# define OXPHP_DEC_EG() (&executor_globals)
#endif

static zend_always_inline oxphp_dec_stack *oxphp_dec_stack_of(zend_fiber_context *context)
{
    if (EXPECTED(oxphp_dec_fiber_slot >= 0)) {
        return context->reserved[oxphp_dec_fiber_slot];
    }
    return oxphp_dec_stacks_by_context
        ? zend_hash_index_find_ptr(oxphp_dec_stacks_by_context, (zend_ulong)(uintptr_t)context)
        : NULL;
}

/* NULL without an executor, which runs no decorated call. */
static oxphp_dec_stack *oxphp_dec_stack_current(zend_executor_globals *eg, bool create)
{
    zend_fiber_context *context = eg->current_fiber_context;
    if (UNEXPECTED(context == NULL)) {
        return NULL;
    }
    oxphp_dec_stack *stack = oxphp_dec_stack_of(context);
    if (stack == NULL && create) {
        static uint64_t stacks_made = 0;
        stack = ecalloc(1, sizeof(*stack));
        stack->id = __atomic_add_fetch(&stacks_made, 1, __ATOMIC_RELAXED);
        if (EXPECTED(oxphp_dec_fiber_slot >= 0)) {
            context->reserved[oxphp_dec_fiber_slot] = stack;
        } else {
            if (oxphp_dec_stacks_by_context == NULL) {
                ALLOC_HASHTABLE(oxphp_dec_stacks_by_context);
                zend_hash_init(oxphp_dec_stacks_by_context, 8, NULL, NULL, 0);
            }
            zend_hash_index_add_new_ptr(oxphp_dec_stacks_by_context,
                                        (zend_ulong)(uintptr_t)context, stack);
        }
        stack->next = oxphp_dec_stacks;
        if (stack->next != NULL) {
            stack->next->prev = stack;
        }
        oxphp_dec_stacks = stack;
    }
    return stack;
}

static inline oxphp_dec_frame *oxphp_dec_frame_at(oxphp_dec_stack *stack, uint32_t index)
{
    return &stack->chunks[index / OXPHP_DEC_CHUNK][index % OXPHP_DEC_CHUNK];
}

static oxphp_dec_frame *oxphp_dec_push(oxphp_dec_stack *stack)
{
    ZEND_ASSERT(stack->depth < OXPHP_DEC_FRAMES_MAX);
    oxphp_dec_frame **chunk = &stack->chunks[stack->depth / OXPHP_DEC_CHUNK];
    if (*chunk == NULL) {
        *chunk = emalloc(sizeof(oxphp_dec_frame) * OXPHP_DEC_CHUNK);
    }
    return &(*chunk)[stack->depth++ % OXPHP_DEC_CHUNK];
}

static void oxphp_dec_stack_free(oxphp_dec_stack *stack)
{
    if (stack->prev != NULL) {
        stack->prev->next = stack->next;
    } else {
        oxphp_dec_stacks = stack->next;
    }
    if (stack->next != NULL) {
        stack->next->prev = stack->prev;
    }
    for (uint32_t i = 0; i < OXPHP_DEC_FRAMES_MAX / OXPHP_DEC_CHUNK; i++) {
        if (stack->chunks[i] != NULL) {
            efree(stack->chunks[i]);
        }
    }
    efree(stack);
}

static void oxphp_dec_drop_above(oxphp_dec_stack *stack, uint32_t depth);

/* The engine does not promise to zero the memory a context is made in. */
static void oxphp_dec_fiber_init(zend_fiber_context *context)
{
    context->reserved[oxphp_dec_fiber_slot] = NULL;
}

/* Records still here are of calls the context will never end. */
static void oxphp_dec_fiber_destroy(zend_fiber_context *context)
{
    oxphp_dec_stack *stack = oxphp_dec_stack_of(context);
    if (stack == NULL) {
        return;
    }
    if (EXPECTED(oxphp_dec_fiber_slot >= 0)) {
        context->reserved[oxphp_dec_fiber_slot] = NULL;
    } else {
        zend_hash_index_del(oxphp_dec_stacks_by_context, (zend_ulong)(uintptr_t)context);
    }
    oxphp_dec_drop_above(stack, 0);
    oxphp_dec_stack_free(stack);
}

/* Ends the call for the Rust decorators that began it. `success` is 0 for a call
 * that threw, with its exception in `ex`, and for one the engine dropped, with
 * none. */
static void oxphp_dec_end_rust(oxphp_dec_frame *rec, uint64_t elapsed_ns, int success,
                               zend_object *ex)
{
    oxphp_decorator_end_fn_t end_fn = oxphp_bridge_get_decorator_end();
    if (!end_fn || rec->rust_begun == 0) {
        return;
    }
    const char *exc_class = NULL;
    char *exc_msg = NULL, *exc_trace = NULL;
    size_t exc_class_len = 0, exc_msg_len = 0, exc_trace_len = 0;
    if (!success && ex) {
        oxphp_exception_capture(ex, &exc_class, &exc_class_len,
                                &exc_msg, &exc_msg_len, &exc_trace, &exc_trace_len);
    }
    end_fn(rec->fn_id, elapsed_ns, success, exc_class, exc_class_len,
           exc_msg, exc_msg_len, exc_trace, exc_trace_len,
           rec->rust_tokens, rec->rust_begun);
    free(exc_msg);   /* free(NULL) is safe */
    free(exc_trace);
}

static uint64_t oxphp_dec_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Exceptions that a bailout out of after() left set aside in a record. A record
 * can be dropped where no destructor may run: ahead of a recovery's release of
 * the frames, or after the executor's shutdown. So they wait here: the recovery
 * of a worker releases them, a request that ends leaves them to the end of its
 * heap. The list is outside the request heap, which can be past its limit when a
 * record is dropped. */
static __thread zend_object **oxphp_dec_orphans;
static __thread uint32_t oxphp_dec_orphan_count;
static __thread uint32_t oxphp_dec_orphan_cap;

static void oxphp_dec_orphan(oxphp_dec_frame *rec)
{
    if (rec->set_aside == NULL) {
        return;
    }
    if (oxphp_dec_orphan_count == oxphp_dec_orphan_cap) {
        oxphp_dec_orphan_cap = oxphp_dec_orphan_cap ? oxphp_dec_orphan_cap * 2 : 4;
        oxphp_dec_orphans = perealloc(oxphp_dec_orphans,
            sizeof(*oxphp_dec_orphans) * oxphp_dec_orphan_cap, 1);
    }
    oxphp_dec_orphans[oxphp_dec_orphan_count++] = rec->set_aside;
    rec->set_aside = NULL;
}

void oxphp_decorator_release_orphans(void)
{
    while (oxphp_dec_orphan_count > 0) {
        zend_object *ex = oxphp_dec_orphans[--oxphp_dec_orphan_count];
        OBJ_RELEASE(ex);
    }
}

/* Drops the records above `depth` in `stack`, newest first: their calls failed,
 * and no PHP code runs for them. Every end calls this, and almost always with
 * nothing to drop: the clock is read only then. */
static void oxphp_dec_drop_above(oxphp_dec_stack *stack, uint32_t depth)
{
    if (stack->depth <= depth) {
        return;
    }
    uint64_t now_ns = oxphp_dec_now_ns();
    while (stack->depth > depth) {
        oxphp_dec_frame *rec = oxphp_dec_frame_at(stack, stack->depth - 1);
        stack->depth--;
        oxphp_dec_end_rust(rec, now_ns - rec->timestamp_ns, 0, NULL);
        oxphp_dec_orphan(rec);
    }
}

/* Ends, as failed, the calls still recorded on the thread's stacks at the end of
 * a request: those of a Fiber a fatal error left suspended, which the engine
 * then never destroys (the destructors it skipped would have), and those a
 * fatal in a shutdown function or a destructor abandoned. */
static void oxphp_dec_stacks_end(void)
{
    for (oxphp_dec_stack *stack = oxphp_dec_stacks; stack != NULL; stack = stack->next) {
        oxphp_dec_drop_above(stack, 0);
    }
}

/* For a request or a recovery that a bailout came to. A call of the worker's
 * script around oxphp_worker() can still return after the recovery; its record
 * is gone by then, and it ends with no after(). */
void oxphp_decorator_frames_abandon(void)
{
    oxphp_dec_stack *stack = oxphp_dec_stack_current(OXPHP_DEC_EG(), false);
    if (stack != NULL) {
        oxphp_dec_drop_above(stack, 0);
    }
}

/* The same for the calls on the frames from `frame` down to `bottom` only. */
void oxphp_decorator_frames_abandon_to(const zend_execute_data *frame, const zend_execute_data *bottom)
{
    oxphp_dec_stack *stack = oxphp_dec_stack_current(OXPHP_DEC_EG(), false);
    while (stack != NULL && stack->depth > 0) {
        const zend_execute_data *open = oxphp_dec_frame_at(stack, stack->depth - 1)->execute_data;
        const zend_execute_data *ex = frame;
        while (ex != bottom && ex != open) {
            ex = ex->prev_execute_data;
        }
        if (ex == bottom) {
            return;
        }
        oxphp_dec_drop_above(stack, stack->depth - 1);
    }
}

/* Profiler observer init — defined in ext/bridge/oxphp_bridge.c.
 * Registered at MINIT when the profiler is on. */
extern zend_observer_fcall_handlers
oxphp_profiler_observer_init(zend_execute_data *execute_data);

/* ═══════════════════════════════════════════════════════════════
 *  OxPHP\Http\Request — ZEND_METHOD implementations
 * ═══════════════════════════════════════════════════════════════ */

/* A Request object and the request it was created in, as oxphp_req_seq() gave
 * it then. Set once, and the only request the object reads for. */
typedef struct {
    uint64_t    request_seq;
    zend_object std;
} oxphp_http_request_obj;

static zend_always_inline oxphp_http_request_obj *oxphp_http_request_from(zend_object *obj) {
    return (oxphp_http_request_obj *)((char *)obj - offsetof(oxphp_http_request_obj, std));
}

/* create_object rather than the factory, so `new Request()` is stamped too. */
static zend_object *oxphp_http_request_create(zend_class_entry *ce) {
    oxphp_http_request_obj *intern = zend_object_alloc(sizeof(oxphp_http_request_obj), ce);
    intern->request_seq = oxphp_req_seq();
    zend_object_std_init(&intern->std, ce);
    object_properties_init(&intern->std, ce);
    return &intern->std;
}

/* The exception for a thread that is serving no request. */
static void oxphp_throw_no_request(void) {
    if (oxphp_bridge_is_async_worker()) {
        zend_throw_exception(oxphp_async_context_exc_ce,
            "Cannot access HTTP request from async worker context", 0);
    } else if (oxphp_bridge_is_worker_mode()) {
        zend_throw_exception(oxphp_worker_idle_exc_ce,
            "Cannot access HTTP request: worker is idle (waiting for next request)", 0);
    } else {
        zend_throw_exception(oxphp_no_active_request_ce,
            "Cannot access HTTP request: no active request context", 0);
    }
}

/* Whether `obj` was created in the request the thread is serving; throws when
 * not. The accessors read whichever request that is, and the caches on the
 * object the request they were filled in, so a kept object would hand one
 * client's request to code serving another. */
static bool oxphp_http_request_is_current(zend_object *obj) {
    uint64_t current = oxphp_req_seq();
    if (current == 0) {
        oxphp_throw_no_request();
        return false;
    }
    if (oxphp_http_request_from(obj)->request_seq != current) {
        zend_throw_exception(oxphp_no_active_request_ce,
            "Cannot access HTTP request: this Request object belongs to another request", 0);
        return false;
    }
    return true;
}

#define OXPHP_HTTP_REQUEST_GUARD() do { \
        if (!oxphp_http_request_is_current(Z_OBJ_P(ZEND_THIS))) { \
            RETURN_THROWS(); \
        } \
    } while (0)

/* ─── URI methods ─────────────────────────────────────────── */

/* {{{ OxPHP\Http\Request::method(): string */
ZEND_METHOD(OxPHP_Http_Request, method) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *val = oxphp_req_method(&len);
    if (val && len > 0) {
        RETURN_STRINGL(val, len);
    }
    RETURN_EMPTY_STRING();
}
/* }}} */

/* {{{ OxPHP\Http\Request::path(): string */
ZEND_METHOD(OxPHP_Http_Request, path) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *val = oxphp_req_path(&len);
    if (val && len > 0) {
        RETURN_STRINGL(val, len);
    }
    RETURN_STRING("/");
}
/* }}} */

/* {{{ OxPHP\Http\Request::fullUri(): string */
ZEND_METHOD(OxPHP_Http_Request, fullUri) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *val = oxphp_req_full_uri(&len);
    if (val && len > 0) {
        RETURN_STRINGL(val, len);
    }
    RETURN_EMPTY_STRING();
}
/* }}} */

/* {{{ OxPHP\Http\Request::scheme(): string */
ZEND_METHOD(OxPHP_Http_Request, scheme) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *val = oxphp_req_scheme(&len);
    if (val && len > 0) {
        RETURN_STRINGL(val, len);
    }
    RETURN_STRING("http");
}
/* }}} */

/* {{{ OxPHP\Http\Request::host(): string */
ZEND_METHOD(OxPHP_Http_Request, host) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *val = oxphp_req_host(&len);
    if (val && len > 0) {
        RETURN_STRINGL(val, len);
    }
    RETURN_EMPTY_STRING();
}
/* }}} */

/* {{{ OxPHP\Http\Request::port(): int */
ZEND_METHOD(OxPHP_Http_Request, port) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    RETURN_LONG((zend_long)oxphp_req_port());
}
/* }}} */

/* {{{ OxPHP\Http\Request::queryString(): ?string */
ZEND_METHOD(OxPHP_Http_Request, queryString) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *val = oxphp_req_query_string(&len);
    if (val && len > 0) {
        RETURN_STRINGL(val, len);
    }
    RETURN_NULL();
}
/* }}} */

/* {{{ OxPHP\Http\Request::isSecure(): bool */
ZEND_METHOD(OxPHP_Http_Request, isSecure) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    RETURN_BOOL(oxphp_req_is_secure());
}
/* }}} */

/* {{{ OxPHP\Http\Request::isMethod(string $method): bool */
ZEND_METHOD(OxPHP_Http_Request, isMethod) {
    zend_string *method;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(method)
    ZEND_PARSE_PARAMETERS_END();
    OXPHP_HTTP_REQUEST_GUARD();

    size_t len = 0;
    const char *actual = oxphp_req_method(&len);
    if (actual && len == ZSTR_LEN(method)) {
        RETURN_BOOL(strncasecmp(actual, ZSTR_VAL(method), len) == 0);
    }
    RETURN_FALSE;
}
/* }}} */

/* ─── Protocol methods ────────────────────────────────────── */

/* {{{ OxPHP\Http\Request::httpProtocol(): string */
ZEND_METHOD(OxPHP_Http_Request, httpProtocol) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *ver = oxphp_req_protocol_version(&len);
    /* Build "HTTP/X.Y" */
    char buf[16];
    int n = snprintf(buf, sizeof(buf), "HTTP/%.*s", (int)len, ver ? ver : "1.1");
    RETURN_STRINGL(buf, n);
}
/* }}} */

/* {{{ OxPHP\Http\Request::httpProtocolVersion(): string */
ZEND_METHOD(OxPHP_Http_Request, httpProtocolVersion) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *val = oxphp_req_protocol_version(&len);
    if (val && len > 0) {
        RETURN_STRINGL(val, len);
    }
    RETURN_STRING("1.1");
}
/* }}} */

/* ─── Header methods ──────────────────────────────────────── */

/* {{{ OxPHP\Http\Request::header(string $name, ?string $default = null): ?string */
ZEND_METHOD(OxPHP_Http_Request, header) {
    zend_string *name;
    zval *def = NULL;
    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_STR(name)
        Z_PARAM_OPTIONAL
        Z_PARAM_ZVAL_OR_NULL(def)
    ZEND_PARSE_PARAMETERS_END();
    OXPHP_HTTP_REQUEST_GUARD();

    size_t len = 0;
    const char *val = oxphp_req_header(ZSTR_VAL(name), ZSTR_LEN(name), &len);
    /* An empty field value ("X-Foo:") is "", so this tests the pointer and not
     * the length. */
    if (val) {
        RETURN_STRINGL(val, len);
    }
    if (def) {
        RETURN_COPY(def);
    }
    RETURN_NULL();
}
/* }}} */

/* Visitor callback for building PHP array from key-value pairs */
static void headers_visitor(const char *key, size_t klen,
                            const char *val, size_t vlen, void *user_data) {
    zval *arr = (zval *)user_data;
    add_assoc_stringl_ex(arr, key, klen, val, vlen);
}

/* {{{ OxPHP\Http\Request::headers(): array */
ZEND_METHOD(OxPHP_Http_Request, headers) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    array_init(return_value);
    oxphp_req_headers_all(headers_visitor, return_value);
}
/* }}} */

/* {{{ OxPHP\Http\Request::hasHeader(string $name): bool */
ZEND_METHOD(OxPHP_Http_Request, hasHeader) {
    zend_string *name;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(name)
    ZEND_PARSE_PARAMETERS_END();
    OXPHP_HTTP_REQUEST_GUARD();

    size_t len = 0;
    const char *val = oxphp_req_header(ZSTR_VAL(name), ZSTR_LEN(name), &len);
    RETURN_BOOL(val != NULL);
}
/* }}} */

/* ─── Cookie methods ──────────────────────────────────────── */

/* {{{ OxPHP\Http\Request::cookie(string $name, ?string $default = null): ?string */
ZEND_METHOD(OxPHP_Http_Request, cookie) {
    zend_string *name;
    zval *def = NULL;
    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_STR(name)
        Z_PARAM_OPTIONAL
        Z_PARAM_ZVAL_OR_NULL(def)
    ZEND_PARSE_PARAMETERS_END();
    OXPHP_HTTP_REQUEST_GUARD();

    size_t len = 0;
    const char *val = oxphp_req_cookie(ZSTR_VAL(name), ZSTR_LEN(name), &len);
    /* A present-but-empty cookie ("Cookie: a=") is "", not absent — $_COOKIE
     * reports it that way, and only a NULL pointer means "no such cookie". */
    if (val) {
        RETURN_STRINGL(val, len);
    }
    if (def) {
        RETURN_COPY(def);
    }
    RETURN_NULL();
}
/* }}} */

/* For a name without brackets $_COOKIE keeps the first of two cookies, the one
 * a browser sends for the more specific path (PHP 8.4.27, 8.5.12). */
static void cookies_visitor(const char *key, size_t klen,
                            const char *val, size_t vlen, void *user_data) {
    zval *arr = (zval *)user_data;
    if (!zend_symtable_str_exists(Z_ARRVAL_P(arr), key, klen)) {
        add_assoc_stringl_ex(arr, key, klen, val, vlen);
    }
}

/* {{{ OxPHP\Http\Request::cookies(): array */
ZEND_METHOD(OxPHP_Http_Request, cookies) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    array_init(return_value);
    oxphp_req_cookies_all(cookies_visitor, return_value);
}
/* }}} */

/* ─── Body methods ────────────────────────────────────────── */

/* {{{ OxPHP\Http\Request::body(): string */
ZEND_METHOD(OxPHP_Http_Request, body) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const uint8_t *data = oxphp_req_body(&len);
    if (data && len > 0) {
        RETURN_STRINGL((const char *)data, len);
    }
    RETURN_EMPTY_STRING();
}
/* }}} */

/* {{{ OxPHP\Http\Request::contentType(): ?string */
ZEND_METHOD(OxPHP_Http_Request, contentType) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *val = oxphp_req_content_type(&len);
    if (val && len > 0) {
        RETURN_STRINGL(val, len);
    }
    RETURN_NULL();
}
/* }}} */

/* ─── Client / timing methods ─────────────────────────────── */

/* {{{ OxPHP\Http\Request::ip(): string */
ZEND_METHOD(OxPHP_Http_Request, ip) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *val = oxphp_req_ip(&len);
    if (val && len > 0) {
        RETURN_STRINGL(val, len);
    }
    RETURN_STRING("0.0.0.0");
}
/* }}} */

/* {{{ OxPHP\Http\Request::startTime(bool $asFloat = false): int|float */
ZEND_METHOD(OxPHP_Http_Request, startTime) {
    bool as_float = false;
    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_BOOL(as_float)
    ZEND_PARSE_PARAMETERS_END();
    OXPHP_HTTP_REQUEST_GUARD();

    double t = oxphp_req_start_time();
    if (as_float) {
        RETURN_DOUBLE(t);
    }
    RETURN_LONG((zend_long)t);
}
/* }}} */

/* ─── Query methods ───────────────────────────────────────── */

/* Parse `len` bytes of form-urlencoded data into a new array at `out` with
 * treat_data(PARSE_STRING), the call parse_str() makes.  treat_data() works on
 * its own copy, so whatever the error handler it can call does, `data` is not
 * read again.  When the handler throws from a warning the parse raises, `out`
 * is released and left UNDEF and false comes back: the caller caches nothing,
 * so the next call parses and warns again. */
static bool oxphp_http_parse_urlencoded(const char *data, size_t len, zval *out) {
    array_init(out);
    sapi_module.treat_data(PARSE_STRING, estrndup(data, len), out);
    if (EG(exception)) {
        zval_ptr_dtor(out);
        ZVAL_UNDEF(out);
        return false;
    }
    return true;
}

/* Whether PHP built $_GET out of this request's query string: the string is
 * handed to PHP only with SUPERGLOBALS_ENABLED, and PHP parses it only with 'G'
 * in variables_order.
 * SYNC: php-src/main/php_variables.c php_auto_globals_create_get() */
static bool oxphp_http_php_built_get(void) {
    return oxphp_bridge_get_superglobals_enabled() && PG(variables_order)
        && (strchr(PG(variables_order), 'G') || strchr(PG(variables_order), 'g'));
}

/* {{{ OxPHP\Http\Request::query(?string $key = null, mixed $default = null): mixed
 * The query string parsed as PHP parses it for $_GET, cached on the object. */
ZEND_METHOD(OxPHP_Http_Request, query) {
    zend_string *key = NULL;
    zval *def = NULL;
    ZEND_PARSE_PARAMETERS_START(0, 2)
        Z_PARAM_OPTIONAL
        Z_PARAM_STR_OR_NULL(key)
        Z_PARAM_ZVAL_OR_NULL(def)
    ZEND_PARSE_PARAMETERS_END();
    OXPHP_HTTP_REQUEST_GUARD();

    /* array_walk() over the object turns every property slot into a
     * reference, and zend_read_property() hands the slot back as it is. */
    zval *cached = zend_read_property(oxphp_http_request_ce, Z_OBJ_P(ZEND_THIS),
        "_query_cache", sizeof("_query_cache")-1, 1, NULL);
    ZVAL_DEREF(cached);
    zval parsed;
    ZVAL_UNDEF(&parsed);
    if (Z_TYPE_P(cached) != IS_ARRAY) {
        /* The engine's slot and not the $_GET symbol, which a write from the
         * script separates: taken from there, the string is not parsed a
         * second time and its warnings are not raised a second time. */
        zval *get = &PG(http_globals)[TRACK_VARS_GET];
        if (oxphp_http_php_built_get() && Z_TYPE_P(get) == IS_ARRAY) {
            ZVAL_COPY(&parsed, get);
        } else {
            size_t qs_len = 0;
            const char *qs = oxphp_req_query_string(&qs_len);
            if (qs && qs_len > 0) {
                if (!oxphp_http_parse_urlencoded(qs, qs_len, &parsed)) {
                    RETURN_THROWS();
                }
            } else {
                array_init(&parsed);
            }
        }
        /* The store can be refused by a typed reference the script bound the
         * slot to, and can run a destructor of the old value that writes the
         * slot again, so this call answers from its own array. */
        zend_update_property(oxphp_http_request_ce, Z_OBJ_P(ZEND_THIS),
            "_query_cache", sizeof("_query_cache")-1, &parsed);
        if (EG(exception)) {
            zval_ptr_dtor(&parsed);
            RETURN_THROWS();
        }
        cached = &parsed;
    }

    if (!key) {
        if (Z_ISUNDEF(parsed)) {
            RETURN_COPY(cached);
        }
        RETURN_COPY_VALUE(&parsed);
    }

    /* A canonical numeric name is an integer key, as in $_GET. */
    zval *found = zend_symtable_find(Z_ARRVAL_P(cached), key);
    if (found) {
        /* array_walk_recursive() leaves the cached elements references. */
        RETVAL_COPY_DEREF(found);
    } else if (def) {
        RETVAL_COPY(def);
    }
    zval_ptr_dtor(&parsed);
}
/* }}} */

/* ─── Script and client methods ──────────────────────────── */

/* {{{ OxPHP\Http\Request::scriptName(): string */
ZEND_METHOD(OxPHP_Http_Request, scriptName) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *val = oxphp_req_script_name(&len);
    if (val) {
        RETURN_STRINGL(val, len);
    }
    RETURN_EMPTY_STRING();
}
/* }}} */

/* {{{ OxPHP\Http\Request::scriptFilename(): string */
ZEND_METHOD(OxPHP_Http_Request, scriptFilename) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *val = oxphp_req_script_filename(&len);
    if (val) {
        RETURN_STRINGL(val, len);
    }
    RETURN_EMPTY_STRING();
}
/* }}} */

/* {{{ OxPHP\Http\Request::pathInfo(): ?string */
ZEND_METHOD(OxPHP_Http_Request, pathInfo) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *val = oxphp_req_path_info(&len);
    if (val) {
        RETURN_STRINGL(val, len);
    }
    RETURN_NULL();
}
/* }}} */

/* {{{ OxPHP\Http\Request::remotePort(): int */
ZEND_METHOD(OxPHP_Http_Request, remotePort) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    RETURN_LONG((zend_long)oxphp_req_remote_port());
}
/* }}} */

/* {{{ OxPHP\Http\Request::deniedPattern(): ?string */
ZEND_METHOD(OxPHP_Http_Request, deniedPattern) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t len = 0;
    const char *val = oxphp_req_denied_pattern(&len);
    if (val) {
        RETURN_STRINGL(val, len);
    }
    RETURN_NULL();
}
/* }}} */

/* {{{ OxPHP\Http\Request::traceContext(): ?OxPHP\Http\TraceContextInterface
 * A new snapshot on each call; null with trace context off, which is the one
 * case the trace id is empty. */
ZEND_METHOD(OxPHP_Http_Request, traceContext) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    size_t trace_len = 0;
    const char *trace = oxphp_req_trace_id(&trace_len);
    if (!trace || trace_len == 0) {
        RETURN_NULL();
    }
    size_t span_len = 0;
    const char *span = oxphp_req_span_id(&span_len);
    size_t parent_len = 0;
    const char *parent = oxphp_req_parent_span_id(&parent_len);
    size_t traceparent_len = 0;
    const char *traceparent = oxphp_req_traceparent(&traceparent_len);

    object_init_ex(return_value, oxphp_http_trace_context_ce);
    zend_object *obj = Z_OBJ_P(return_value);
    zend_update_property_stringl(oxphp_http_trace_context_ce, obj,
        "traceId", sizeof("traceId")-1, trace, trace_len);
    if (span) {
        zend_update_property_stringl(oxphp_http_trace_context_ce, obj,
            "spanId", sizeof("spanId")-1, span, span_len);
    }
    if (parent && parent_len > 0) {
        zend_update_property_stringl(oxphp_http_trace_context_ce, obj,
            "parentSpanId", sizeof("parentSpanId")-1, parent, parent_len);
    }
    if (traceparent) {
        zend_update_property_stringl(oxphp_http_trace_context_ce, obj,
            "traceparent", sizeof("traceparent")-1, traceparent, traceparent_len);
    }
}
/* }}} */

/* ─── Payload method ──────────────────────────────────────── */

/* Whether the Content-Type value `ct` names `type` the way sapi_read_post_data()
 * picks a body handler on POST: the name ends at the first ';', ',' or ' ' and
 * is compared whole, ignoring case. */
static bool oxphp_content_type_is(const char *ct, size_t ct_len, const char *type, size_t type_len) {
    size_t name_len = 0;
    while (name_len < ct_len && ct[name_len] != ';' && ct[name_len] != ',' && ct[name_len] != ' ') {
        name_len++;
    }
    return name_len == type_len && strncasecmp(ct, type, type_len) == 0;
}

/* {{{ OxPHP\Http\Request::payload(?string $key = null, mixed $default = null): mixed
 *
 * Two properties hold the cache, not one.  A JSON body decodes to any of the
 * language's types, so none of them is free to double as "not parsed yet":
 * `false` is a body a client can send and `null` is what four different
 * outcomes produce.  `_payload_parsed` says whether the parse has run;
 * `_payload_cache` holds what it produced.  IS_NULL there covers an empty
 * body, a Content-Type nothing here parses, unparseable JSON and a literal
 * JSON `null` alike; it is the only cached state `$default` replaces, the
 * other case being a `$key` the cached array does not hold.
 */
ZEND_METHOD(OxPHP_Http_Request, payload) {
    zend_string *key = NULL;
    zval *def = NULL;
    ZEND_PARSE_PARAMETERS_START(0, 2)
        Z_PARAM_OPTIONAL
        Z_PARAM_STR_OR_NULL(key)
        Z_PARAM_ZVAL_OR_NULL(def)
    ZEND_PARSE_PARAMETERS_END();
    OXPHP_HTTP_REQUEST_GUARD();

    zval *parsed_flag = zend_read_property(oxphp_http_request_ce, Z_OBJ_P(ZEND_THIS),
        "_payload_parsed", sizeof("_payload_parsed")-1, 1, NULL);

    if (!parsed_flag || Z_TYPE_P(parsed_flag) != IS_TRUE) {
        /* Parse body based on Content-Type */
        size_t ct_len = 0;
        const char *ct = oxphp_req_content_type(&ct_len);
        size_t body_len = 0;
        const uint8_t *body_data = oxphp_req_body(&body_len);

        zval parsed;
        ZVAL_NULL(&parsed); /* "nothing to return" */

        if (ct && body_data && body_len > 0) {
            bool urlencoded = oxphp_content_type_is(ct, ct_len, ZEND_STRL("application/x-www-form-urlencoded"));
            size_t method_len = 0;
            const char *method = oxphp_req_method(&method_len);
            bool is_post = method && method_len == 4 && memcmp(method, "POST", 4) == 0;

            if (ct_len >= 16 && strncasecmp(ct, "application/json", 16) == 0) {
                /* The parser rather than php_json_decode_ex(), which stores a
                 * failure where json_last_error() reads it: reading the body
                 * must not change what that function tells the script.  The
                 * copy is for the scanner, which needs a NUL after the last
                 * byte. */
                zend_string *body_str = zend_string_init((const char *)body_data, body_len, 0);
                zval json_result;
                ZVAL_NULL(&json_result);
                php_json_parser parser;
                php_json_parser_init(&parser, &json_result, ZSTR_VAL(body_str), ZSTR_LEN(body_str),
                    PHP_JSON_OBJECT_AS_ARRAY, PHP_JSON_PARSER_DEFAULT_DEPTH);
                if (php_json_parse(&parser) == 0) {
                    ZVAL_COPY_VALUE(&parsed, &json_result);
                } else {
                    zval_ptr_dtor(&json_result);
                }
                zend_string_release(body_str);
            } else if (urlencoded && !is_post) {
                /* PHP builds $_POST for POST alone, so this body is parsed here.
                 * treat_data() is what parse_str() calls: it works on its own
                 * copy and writes only to `parsed`, which leaves $_POST,
                 * php://input and a later request_parse_body() as they were. */
                if (!oxphp_http_parse_urlencoded((const char *)body_data, body_len, &parsed)) {
                    RETURN_THROWS();
                }
            } else if (urlencoded || oxphp_content_type_is(ct, ct_len, ZEND_STRL("multipart/form-data"))) {
                /* Form data — the body is not parsed here at all, $_POST is
                 * taken as PHP built it.  Not gated on SUPERGLOBALS_ENABLED:
                 * that setting is read where $_SERVER is filled and where the
                 * query string is handed over for $_GET, while the body and
                 * cookie callbacks go to PHP unconditionally, so $_POST holds
                 * the parsed body whichever way the setting is set.
                 *
                 * The engine's slot and not the $_POST symbol, because this
                 * method answers with the body as it was sent and a write from
                 * PHP separates a copy for the script.
                 *
                 * The slot is filled for POST alone — and only with 'P' in
                 * variables_order, which is the default — so a multipart body
                 * on any other method arrives as an empty array.  Parsing it
                 * here would use up the body request_parse_body() reads, and
                 * rfc1867 can only do that once per request. */
                zval *post = &PG(http_globals)[TRACK_VARS_POST];
                if (Z_TYPE_P(post) == IS_ARRAY) {
                    ZVAL_COPY(&parsed, post);
                }
            }
        }

        zend_update_property(oxphp_http_request_ce, Z_OBJ_P(ZEND_THIS),
            "_payload_cache", sizeof("_payload_cache")-1, &parsed);
        zval_ptr_dtor(&parsed);
        zend_update_property_bool(oxphp_http_request_ce, Z_OBJ_P(ZEND_THIS),
            "_payload_parsed", sizeof("_payload_parsed")-1, 1);
    }

    zval *cached = zend_read_property(oxphp_http_request_ce, Z_OBJ_P(ZEND_THIS),
        "_payload_cache", sizeof("_payload_cache")-1, 1, NULL);

    if (key) {
        if (cached && Z_TYPE_P(cached) == IS_ARRAY) {
            /* A canonical numeric name is an integer key in JSON and form
             * arrays alike. */
            zval *found = zend_symtable_find(Z_ARRVAL_P(cached), key);
            if (found) {
                RETURN_COPY(found);
            }
        }
        if (def) {
            RETURN_COPY(def);
        }
        RETURN_NULL();
    }

    if (!cached || Z_TYPE_P(cached) == IS_UNDEF || Z_TYPE_P(cached) == IS_NULL) {
        if (def) {
            RETURN_COPY(def);
        }
        RETURN_NULL();
    }

    RETURN_COPY(cached);
}
/* }}} */

/* ─── Placeholder methods (depend on Task 5 supporting classes) */

/* {{{ OxPHP\Http\Request::attributes(): AttributesInterface */
ZEND_METHOD(OxPHP_Http_Request, attributes) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    /* Return cached Attributes object, or create one on first call */
    zval *cached = zend_read_property(oxphp_http_request_ce, Z_OBJ_P(ZEND_THIS),
        "_attributes", sizeof("_attributes")-1, 1, NULL);
    if (cached && Z_TYPE_P(cached) == IS_OBJECT) {
        RETURN_COPY(cached);
    }
    /* Create new Attributes object and cache it on this Request */
    zval attr_obj;
    object_init_ex(&attr_obj, oxphp_http_attributes_ce);
    zend_update_property(oxphp_http_request_ce, Z_OBJ_P(ZEND_THIS),
        "_attributes", sizeof("_attributes")-1, &attr_obj);
    RETURN_ZVAL(&attr_obj, 1, 1);
}
/* }}} */

/* {{{ OxPHP\Http\Request::session(): ?SessionInterface */
ZEND_METHOD(OxPHP_Http_Request, session) {
    ZEND_PARSE_PARAMETERS_NONE();
    OXPHP_HTTP_REQUEST_GUARD();
    /* Return null if session_start() hasn't been called */
    if (PS(session_status) != php_session_active) {
        RETURN_NULL();
    }
    object_init_ex(return_value, oxphp_http_session_ce);
}
/* }}} */

/* Construct an OxPHP\Http\UploadedFile from one rfc1867 entry's scalar parts.
 * Each zval is a slot of the $_FILES sub-arrays (name/type/tmp_name/error/size);
 * zend_update_property copies them, so the object owns its own refs. */
static void oxphp_new_uploaded_file(zval *out, zval *z_name, zval *z_type,
        zval *z_tmp, zval *z_err, zval *z_size) {
    object_init_ex(out, oxphp_http_uploaded_file_ce);
    zend_object *obj = Z_OBJ_P(out);
    if (z_name)  zend_update_property(oxphp_http_uploaded_file_ce, obj, "name", sizeof("name")-1, z_name);
    if (z_type)  zend_update_property(oxphp_http_uploaded_file_ce, obj, "clientType", sizeof("clientType")-1, z_type);
    if (z_tmp)   zend_update_property(oxphp_http_uploaded_file_ce, obj, "tmpPath", sizeof("tmpPath")-1, z_tmp);
    if (z_err)   zend_update_property(oxphp_http_uploaded_file_ce, obj, "error", sizeof("error")-1, z_err);
    if (z_size)  zend_update_property(oxphp_http_uploaded_file_ce, obj, "size", sizeof("size")-1, z_size);
}

/* Resolve one slot of a parallel $_FILES sub-array (name/type/error/size),
 * keyed the same way as the tmp_name slot being iterated. PHP keys these arrays
 * by integer for name="field[]" and by string for name="field[key]"; pick
 * whichever the current tmp_name key uses. */
static zval *oxphp_field_slot(zval *arr, zend_string *str_key, zend_ulong num_key) {
    if (!arr || Z_TYPE_P(arr) != IS_ARRAY) {
        return NULL;
    }
    return str_key ? zend_hash_find(Z_ARRVAL_P(arr), str_key)
                   : zend_hash_index_find(Z_ARRVAL_P(arr), num_key);
}

/* Append every UploadedFile of one $_FILES field to `out`. Handles the scalar
 * shape (single file) and both array shapes — sequential (name="field[]") and
 * associative (name="field[key]") — by pairing each tmp_name slot with the
 * same-keyed slot of the parallel name/type/error/size arrays. */
static void oxphp_append_field_files(zval *out, zval *entry) {
    zval *z_name = zend_hash_str_find(Z_ARRVAL_P(entry), "name", sizeof("name")-1);
    zval *z_type = zend_hash_str_find(Z_ARRVAL_P(entry), "type", sizeof("type")-1);
    zval *z_tmp  = zend_hash_str_find(Z_ARRVAL_P(entry), "tmp_name", sizeof("tmp_name")-1);
    zval *z_err  = zend_hash_str_find(Z_ARRVAL_P(entry), "error", sizeof("error")-1);
    zval *z_size = zend_hash_str_find(Z_ARRVAL_P(entry), "size", sizeof("size")-1);
    if (!z_tmp) {
        return;
    }
    if (Z_TYPE_P(z_tmp) == IS_ARRAY) {
        zend_ulong idx;
        zend_string *key;
        zval *f_tmp;
        ZEND_HASH_FOREACH_KEY_VAL(Z_ARRVAL_P(z_tmp), idx, key, f_tmp) {
            zval *f_name = oxphp_field_slot(z_name, key, idx);
            zval *f_type = oxphp_field_slot(z_type, key, idx);
            zval *f_err  = oxphp_field_slot(z_err, key, idx);
            zval *f_size = oxphp_field_slot(z_size, key, idx);
            zval file_obj;
            oxphp_new_uploaded_file(&file_obj, f_name, f_type, f_tmp, f_err, f_size);
            add_next_index_zval(out, &file_obj);
        } ZEND_HASH_FOREACH_END();
    } else {
        zval file_obj;
        oxphp_new_uploaded_file(&file_obj, z_name, z_type, z_tmp, z_err, z_size);
        add_next_index_zval(out, &file_obj);
    }
}

/* {{{ OxPHP\Http\Request::file(string $name): ?UploadedFileInterface
 * Returns the uploaded file for `$name`, or the first file for an array field
 * (name="$name[]" / name="$name[key]"), or null when the field is absent or
 * carries no files. */
ZEND_METHOD(OxPHP_Http_Request, file) {
    zend_string *name;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(name)
    ZEND_PARSE_PARAMETERS_END();
    OXPHP_HTTP_REQUEST_GUARD();

    zval *files = &PG(http_globals)[TRACK_VARS_FILES];
    if (Z_TYPE_P(files) != IS_ARRAY) {
        RETURN_NULL();
    }
    zval *entry = zend_symtable_find(Z_ARRVAL_P(files), name);
    if (!entry || Z_TYPE_P(entry) != IS_ARRAY) {
        RETURN_NULL();
    }

    /* Expand the field once, then hand back its first file (or null when the
     * field carries none). Sharing oxphp_append_field_files() keeps the scalar,
     * sequential-array and associative-array shapes resolved in one place. */
    zval list;
    array_init(&list);
    oxphp_append_field_files(&list, entry);
    zval *first = zend_hash_index_find(Z_ARRVAL(list), 0);
    if (first) {
        ZVAL_COPY(return_value, first);
    } else {
        ZVAL_NULL(return_value);
    }
    zval_ptr_dtor(&list);
}
/* }}} */

/* {{{ OxPHP\Http\Request::files(?string $name = null): array
 * Without an argument, returns every uploaded file as a flat list. With a field
 * name, returns all files for that field (supports name="$name[]" and
 * name="$name[key]"). */
ZEND_METHOD(OxPHP_Http_Request, files) {
    zend_string *name = NULL;
    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_STR_OR_NULL(name)
    ZEND_PARSE_PARAMETERS_END();
    OXPHP_HTTP_REQUEST_GUARD();

    array_init(return_value);

    zval *files = &PG(http_globals)[TRACK_VARS_FILES];
    if (Z_TYPE_P(files) != IS_ARRAY) {
        return;
    }

    if (name) {
        zval *entry = zend_symtable_find(Z_ARRVAL_P(files), name);
        if (entry && Z_TYPE_P(entry) == IS_ARRAY) {
            oxphp_append_field_files(return_value, entry);
        }
        return;
    }

    zval *entry;
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(files), entry) {
        if (Z_TYPE_P(entry) == IS_ARRAY) {
            oxphp_append_field_files(return_value, entry);
        }
    } ZEND_HASH_FOREACH_END();
}
/* }}} */

/* ═══════════════════════════════════════════════════════════════
 *  End of OxPHP\Http\Request methods
 * ═══════════════════════════════════════════════════════════════ */

/* ═══════════════════════════════════════════════════════════════
 *  OxPHP\Http\Attributes — ZEND_METHOD implementations
 * ═══════════════════════════════════════════════════════════════ */

/* {{{ OxPHP\Http\Attributes::get(string $key, mixed $default = null): mixed */
ZEND_METHOD(OxPHP_Http_Attributes, get) {
    zend_string *key;
    zval *def = NULL;
    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_STR(key)
        Z_PARAM_OPTIONAL
        Z_PARAM_ZVAL_OR_NULL(def)
    ZEND_PARSE_PARAMETERS_END();

    zval *store = zend_read_property(oxphp_http_attributes_ce, Z_OBJ_P(ZEND_THIS),
        "_store", sizeof("_store")-1, 1, NULL);
    if (store && Z_TYPE_P(store) == IS_ARRAY) {
        zval *found = zend_symtable_find(Z_ARRVAL_P(store), key);
        if (found) {
            RETURN_COPY(found);
        }
    }
    if (def) {
        RETURN_COPY(def);
    }
    RETURN_NULL();
}
/* }}} */

/* {{{ OxPHP\Http\Attributes::set(string $key, mixed $value): void */
ZEND_METHOD(OxPHP_Http_Attributes, set) {
    zend_string *key;
    zval *value;
    ZEND_PARSE_PARAMETERS_START(2, 2)
        Z_PARAM_STR(key)
        Z_PARAM_ZVAL(value)
    ZEND_PARSE_PARAMETERS_END();

    zval rv;
    zval *store = zend_read_property(oxphp_http_attributes_ce, Z_OBJ_P(ZEND_THIS),
        "_store", sizeof("_store")-1, 1, &rv);

    zval new_arr;
    if (store && Z_TYPE_P(store) == IS_ARRAY) {
        /* Copy existing array */
        ZVAL_DUP(&new_arr, store);
    } else {
        array_init(&new_arr);
    }

    /* all() hands this array out, so a canonical numeric name has to be the
     * integer key PHP code looks it up by; get, has and remove key it alike. */
    Z_TRY_ADDREF_P(value);
    zend_symtable_update(Z_ARRVAL(new_arr), key, value);
    zend_update_property(oxphp_http_attributes_ce, Z_OBJ_P(ZEND_THIS),
        "_store", sizeof("_store")-1, &new_arr);
    zval_ptr_dtor(&new_arr);
}
/* }}} */

/* {{{ OxPHP\Http\Attributes::has(string $key): bool */
ZEND_METHOD(OxPHP_Http_Attributes, has) {
    zend_string *key;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(key)
    ZEND_PARSE_PARAMETERS_END();

    zval *store = zend_read_property(oxphp_http_attributes_ce, Z_OBJ_P(ZEND_THIS),
        "_store", sizeof("_store")-1, 1, NULL);
    RETURN_BOOL(store && Z_TYPE_P(store) == IS_ARRAY &&
        zend_symtable_exists(Z_ARRVAL_P(store), key));
}
/* }}} */

/* {{{ OxPHP\Http\Attributes::remove(string $key): void */
ZEND_METHOD(OxPHP_Http_Attributes, remove) {
    zend_string *key;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(key)
    ZEND_PARSE_PARAMETERS_END();

    zval rv;
    zval *store = zend_read_property(oxphp_http_attributes_ce, Z_OBJ_P(ZEND_THIS),
        "_store", sizeof("_store")-1, 1, &rv);
    if (store && Z_TYPE_P(store) == IS_ARRAY) {
        zval new_arr;
        ZVAL_DUP(&new_arr, store);
        zend_symtable_del(Z_ARRVAL(new_arr), key);
        zend_update_property(oxphp_http_attributes_ce, Z_OBJ_P(ZEND_THIS),
            "_store", sizeof("_store")-1, &new_arr);
        zval_ptr_dtor(&new_arr);
    }
}
/* }}} */

/* {{{ OxPHP\Http\Attributes::all(): array */
ZEND_METHOD(OxPHP_Http_Attributes, all) {
    ZEND_PARSE_PARAMETERS_NONE();

    zval *store = zend_read_property(oxphp_http_attributes_ce, Z_OBJ_P(ZEND_THIS),
        "_store", sizeof("_store")-1, 1, NULL);
    if (store && Z_TYPE_P(store) == IS_ARRAY) {
        RETURN_COPY(store);
    }
    RETURN_EMPTY_ARRAY();
}
/* }}} */

/* ═══════════════════════════════════════════════════════════════
 *  OxPHP\Http\Session — ZEND_METHOD implementations
 * ═══════════════════════════════════════════════════════════════ */

/* Answer with PHP's own session function, called without arguments. Listed in
 * disable_functions, it is out of the function table, where the application
 * may declare one under its name: a call by name would run that, or throw
 * "Invalid callback" where there is none. */
static void oxphp_session_builtin(const char *name, size_t name_len, zval *return_value)
{
    zend_function *fn = zend_hash_str_find_ptr(EG(function_table), name, name_len);
    if (!fn || fn->type != ZEND_INTERNAL_FUNCTION) {
        php_error_docref(NULL, E_WARNING, "%s() is not available "
            "(it is listed in disable_functions); returning an empty string", name);
        RETURN_EMPTY_STRING();
    }
    zend_call_known_function(fn, NULL, NULL, return_value, 0, NULL, NULL);
}

/* {{{ OxPHP\Http\Session::id(): string */
ZEND_METHOD(OxPHP_Http_Session, id) {
    ZEND_PARSE_PARAMETERS_NONE();
    oxphp_session_builtin(ZEND_STRL("session_id"), return_value);
}
/* }}} */

/* {{{ OxPHP\Http\Session::name(): string */
ZEND_METHOD(OxPHP_Http_Session, name) {
    ZEND_PARSE_PARAMETERS_NONE();
    oxphp_session_builtin(ZEND_STRL("session_name"), return_value);
}
/* }}} */

/* {{{ OxPHP\Http\Session::get(string $key, mixed $default = null): mixed */
ZEND_METHOD(OxPHP_Http_Session, get) {
    zend_string *key;
    zval *def = NULL;
    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_STR(key)
        Z_PARAM_OPTIONAL
        Z_PARAM_ZVAL_OR_NULL(def)
    ZEND_PARSE_PARAMETERS_END();

    zval *session = zend_hash_str_find(&EG(symbol_table), "_SESSION", sizeof("_SESSION")-1);
    if (session) { ZVAL_DEREF(session); }
    if (session && Z_TYPE_P(session) == IS_ARRAY) {
        zval *found = zend_symtable_find(Z_ARRVAL_P(session), key);
        if (found) {
            RETURN_COPY(found);
        }
    }
    if (def) {
        RETURN_COPY(def);
    }
    RETURN_NULL();
}
/* }}} */

/* {{{ OxPHP\Http\Session::has(string $key): bool */
ZEND_METHOD(OxPHP_Http_Session, has) {
    zend_string *key;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(key)
    ZEND_PARSE_PARAMETERS_END();

    zval *session = zend_hash_str_find(&EG(symbol_table), "_SESSION", sizeof("_SESSION")-1);
    if (session) { ZVAL_DEREF(session); }
    RETURN_BOOL(session && Z_TYPE_P(session) == IS_ARRAY &&
        zend_symtable_exists(Z_ARRVAL_P(session), key));
}
/* }}} */

/* {{{ OxPHP\Http\Session::all(): array */
ZEND_METHOD(OxPHP_Http_Session, all) {
    ZEND_PARSE_PARAMETERS_NONE();
    zval *session = zend_hash_str_find(&EG(symbol_table), "_SESSION", sizeof("_SESSION")-1);
    if (session) { ZVAL_DEREF(session); }
    if (session && Z_TYPE_P(session) == IS_ARRAY) {
        RETURN_COPY(session);
    }
    RETURN_EMPTY_ARRAY();
}
/* }}} */

/* ═══════════════════════════════════════════════════════════════
 *  OxPHP\Http\UploadedFile — ZEND_METHOD implementations
 * ═══════════════════════════════════════════════════════════════ */

/* {{{ OxPHP\Http\UploadedFile::name(): string */
ZEND_METHOD(OxPHP_Http_UploadedFile, name) {
    ZEND_PARSE_PARAMETERS_NONE();
    zval *val = zend_read_property(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
        "name", sizeof("name")-1, 1, NULL);
    RETURN_COPY(val);
}
/* }}} */

/* {{{ OxPHP\Http\UploadedFile::clientType(): string */
ZEND_METHOD(OxPHP_Http_UploadedFile, clientType) {
    ZEND_PARSE_PARAMETERS_NONE();
    zval *val = zend_read_property(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
        "clientType", sizeof("clientType")-1, 1, NULL);
    RETURN_COPY(val);
}
/* }}} */

/* {{{ OxPHP\Http\UploadedFile::type(): string
 * Detects real MIME type via mime_content_type(), caches in _type property. */
ZEND_METHOD(OxPHP_Http_UploadedFile, type) {
    ZEND_PARSE_PARAMETERS_NONE();
    zval *cached = zend_read_property(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
        "_type", sizeof("_type")-1, 1, NULL);
    if (cached && Z_TYPE_P(cached) == IS_STRING) {
        RETURN_COPY(cached);
    }
    /* Read the file where moveTo() put it, once it has; the temporary file is
     * gone by then. */
    zval *path = zend_read_property(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
        "_movedTo", sizeof("_movedTo")-1, 1, NULL);
    if (!path || Z_TYPE_P(path) != IS_STRING) {
        path = zend_read_property(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
            "tmpPath", sizeof("tmpPath")-1, 1, NULL);
    }
    /* Use mime_content_type() for magic-bytes detection. Skip it for an empty
     * tmpPath (e.g. an UPLOAD_ERR_NO_FILE entry): mime_content_type('') throws a
     * ValueError, so fall straight through to the default below instead. */
    if (path && Z_TYPE_P(path) == IS_STRING && Z_STRLEN_P(path) > 0) {
        /* Without ext/fileinfo, or with the function in disable_functions, it
         * is not in the function table and calling it would throw "Invalid
         * callback". Say what is missing instead, on every call: unlike the
         * fallback after a failed detection below, this one is not kept, so no
         * later call returns it quietly as if it had been detected. OxPHP's
         * own line explaining it is logged once per process; the warning
         * itself is reported on every call like any other. */
        if (!zend_hash_str_exists(EG(function_table), ZEND_STRL("mime_content_type"))) {
            static atomic_flag logged = ATOMIC_FLAG_INIT;
            if (!atomic_flag_test_and_set(&logged)) {
                oxphp_log_server("oxphp: mime_content_type() is not available (ext/fileinfo is "
                                 "not loaded or the function is disabled); "
                            "OxPHP\\Http\\UploadedFile::type() returns "
                            "application/octet-stream without detecting the type");
            }
            php_error_docref(NULL, E_WARNING, "mime_content_type() is not available "
                "(ext/fileinfo is not loaded or the function is disabled); "
                "returning application/octet-stream");
            RETURN_STRING("application/octet-stream");
        }
        zval func_name, retval;
        ZVAL_STRING(&func_name, "mime_content_type");
        zval args[1];
        ZVAL_COPY(&args[0], path);
        /* A string can come with an exception: a mime_content_type() the
         * application declared returns it, and a destructor of one of its
         * locals throws on the way out. */
        if (call_user_function(NULL, NULL, &func_name, &retval, 1, args) == SUCCESS
            && Z_TYPE(retval) == IS_STRING && !EG(exception)) {
            zend_update_property(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
                "_type", sizeof("_type")-1, &retval);
            zval_ptr_dtor(&func_name);
            zval_ptr_dtor(&args[0]);
            RETURN_ZVAL(&retval, 0, 0);
        }
        zval_ptr_dtor(&func_name);
        zval_ptr_dtor(&args[0]);
        /* Released before the exception check, since its destructor may throw
         * too. A call that threw detected nothing, so it keeps nothing, and
         * the next call reads the file again. */
        zval_ptr_dtor(&retval);
        if (EG(exception)) {
            RETURN_THROWS();
        }
    }
    zend_update_property_string(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
        "_type", sizeof("_type")-1, "application/octet-stream");
    RETURN_STRING("application/octet-stream");
}
/* }}} */

/* {{{ OxPHP\Http\UploadedFile::size(): int */
ZEND_METHOD(OxPHP_Http_UploadedFile, size) {
    ZEND_PARSE_PARAMETERS_NONE();
    zval *val = zend_read_property(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
        "size", sizeof("size")-1, 1, NULL);
    RETURN_COPY(val);
}
/* }}} */

/* {{{ OxPHP\Http\UploadedFile::tmpPath(): string */
ZEND_METHOD(OxPHP_Http_UploadedFile, tmpPath) {
    ZEND_PARSE_PARAMETERS_NONE();
    zval *val = zend_read_property(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
        "tmpPath", sizeof("tmpPath")-1, 1, NULL);
    RETURN_COPY(val);
}
/* }}} */

/* {{{ OxPHP\Http\UploadedFile::error(): int */
ZEND_METHOD(OxPHP_Http_UploadedFile, error) {
    ZEND_PARSE_PARAMETERS_NONE();
    zval *val = zend_read_property(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
        "error", sizeof("error")-1, 1, NULL);
    RETURN_COPY(val);
}
/* }}} */

/* {{{ OxPHP\Http\UploadedFile::isValid(): bool */
ZEND_METHOD(OxPHP_Http_UploadedFile, isValid) {
    ZEND_PARSE_PARAMETERS_NONE();
    zval *err = zend_read_property(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
        "error", sizeof("error")-1, 1, NULL);
    RETURN_BOOL(err && Z_TYPE_P(err) == IS_LONG && Z_LVAL_P(err) == 0 /* UPLOAD_ERR_OK */);
}
/* }}} */

/* {{{ OxPHP\Http\UploadedFile::moveTo(string $destination): bool */
ZEND_METHOD(OxPHP_Http_UploadedFile, moveTo) {
    zend_string *destination;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(destination)
    ZEND_PARSE_PARAMETERS_END();

    /* No type detection here: the move must not depend on it. If this object
     * keeps no type yet, type() reads the file at the destination recorded
     * below instead. */

    zval *err = zend_read_property(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
        "error", sizeof("error")-1, 1, NULL);
    if (!err || Z_TYPE_P(err) != IS_LONG || Z_LVAL_P(err) != 0) {
        RETURN_FALSE;
    }

    /* Only PHP's own function does what this method promises. Listed in
     * disable_functions, it is out of the function table, where the
     * application may declare one under its name: a call by name would run
     * that, or throw "Invalid callback" where there is none. */
    zend_function *move = zend_hash_str_find_ptr(EG(function_table), ZEND_STRL("move_uploaded_file"));
    if (!move || move->type != ZEND_INTERNAL_FUNCTION) {
        php_error_docref(NULL, E_WARNING, "move_uploaded_file() is not available "
            "(it is listed in disable_functions); the file was not moved");
        RETURN_FALSE;
    }

    zval *tmp_path = zend_read_property(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
        "tmpPath", sizeof("tmpPath")-1, 1, NULL);
    /* The upload's inode, to tell after the move whether the rename moved
     * this file or a copy wrote a new one. */
    zend_stat_t tmp_st;
    bool tmp_known = Z_TYPE_P(tmp_path) == IS_STRING
        && php_sys_stat(Z_STRVAL_P(tmp_path), &tmp_st) == 0;
    /* Where the rename puts the file, expanded by the same working directory
     * it uses. Not after the call: move_uploaded_file() sets the mode of the
     * renamed file, a failure there warns, and the error handler may change
     * the working directory, as may another request on this thread while the
     * handler waits. CWD_EXPAND leaves the realpath cache alone. */
    char *lexical = expand_filepath_with_mode(ZSTR_VAL(destination), NULL, NULL, 0, CWD_EXPAND);
    zval retval;
    zval args[2];
    ZVAL_COPY(&args[0], tmp_path);
    ZVAL_STR_COPY(&args[1], destination);
    zend_call_known_function(move, NULL, NULL, &retval, 2, args, NULL);
    zval_ptr_dtor(&args[0]);
    zval_ptr_dtor(&args[1]);
    if (Z_TYPE(retval) == IS_TRUE) {
        /* Record where the file is now, as an absolute path wherever it is a
         * local file: type() opens it later through PHP's streams, which read
         * a relative name starting with "data:" (a client's file name, say) as
         * a data: URL, and the working directory may differ by then, since PHP
         * changes it back before shutdown functions and destructors run.
         *
         * move_uploaded_file() first renames to the destination taken as a
         * local path, expanded with ".." by name and no symlinks followed, so
         * the upload's own inode is found there. Only when the rename fails
         * does it copy, opening the destination through its stream wrapper:
         * a local path goes to whichever wrapper is registered as file:// —
         * PHP's own, or one the application put in its place that hands the
         * path on to it — and is resolved through the realpath cache,
         * following symlinks before "..", so the copy may write elsewhere
         * than the rename would have; a data: URL takes no writes, so only an
         * empty upload gets moved there and nothing is written anywhere, and
         * with nothing recorded type() reads the temporary file the move
         * removed, not a file that already had the destination's name; any
         * other wrapper is read back through itself. Unlike rename(),
         * move_uploaded_file() leaves the realpath cache alone, which may
         * still resolve the destination to what the rename replaced (a
         * symlink, say), so clear it as rename() does, once the copy's
         * destination is resolved. */
        char *local = NULL;
        bool as_given = false;
        zend_stat_t st;
        if (lexical && tmp_known && php_sys_stat(lexical, &st) == 0
                && st.st_dev == tmp_st.st_dev && st.st_ino == tmp_st.st_ino) {
            local = lexical;
            lexical = NULL;
        } else {
            const char *open_path;
            php_stream_wrapper *wrapper = php_stream_locate_url_wrapper(ZSTR_VAL(destination), &open_path, 0);
            if (wrapper && wrapper == zend_hash_str_find_ptr(php_stream_get_url_stream_wrappers_hash(),
                    "file", sizeof("file")-1)) {
                local = expand_filepath(open_path, NULL);
            } else if (wrapper != &php_stream_rfc2397_wrapper) {
                as_given = true;
            }
        }
        php_clear_stat_cache(1, NULL, 0);
        if (local) {
            zend_update_property_string(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
                "_movedTo", sizeof("_movedTo")-1, local);
            efree(local);
        } else if (as_given) {
            zend_update_property_str(oxphp_http_uploaded_file_ce, Z_OBJ_P(ZEND_THIS),
                "_movedTo", sizeof("_movedTo")-1, destination);
        }
        if (lexical) {
            efree(lexical);
        }
        RETURN_TRUE;
    }
    if (lexical) {
        efree(lexical);
    }
    RETURN_FALSE;
}
/* }}} */

/* ═══════════════════════════════════════════════════════════════
 *  OxPHP\Http\TraceContext — ZEND_METHOD implementations
 * ═══════════════════════════════════════════════════════════════ */

/* {{{ OxPHP\Http\TraceContext::traceId(): string */
ZEND_METHOD(OxPHP_Http_TraceContext, traceId) {
    ZEND_PARSE_PARAMETERS_NONE();
    zval *val = zend_read_property(oxphp_http_trace_context_ce, Z_OBJ_P(ZEND_THIS),
        "traceId", sizeof("traceId")-1, 1, NULL);
    RETURN_COPY_DEREF(val);
}
/* }}} */

/* {{{ OxPHP\Http\TraceContext::spanId(): string */
ZEND_METHOD(OxPHP_Http_TraceContext, spanId) {
    ZEND_PARSE_PARAMETERS_NONE();
    zval *val = zend_read_property(oxphp_http_trace_context_ce, Z_OBJ_P(ZEND_THIS),
        "spanId", sizeof("spanId")-1, 1, NULL);
    RETURN_COPY_DEREF(val);
}
/* }}} */

/* {{{ OxPHP\Http\TraceContext::parentSpanId(): ?string */
ZEND_METHOD(OxPHP_Http_TraceContext, parentSpanId) {
    ZEND_PARSE_PARAMETERS_NONE();
    zval *val = zend_read_property(oxphp_http_trace_context_ce, Z_OBJ_P(ZEND_THIS),
        "parentSpanId", sizeof("parentSpanId")-1, 1, NULL);
    RETURN_COPY_DEREF(val);
}
/* }}} */

/* {{{ OxPHP\Http\TraceContext::traceparent(): string */
ZEND_METHOD(OxPHP_Http_TraceContext, traceparent) {
    ZEND_PARSE_PARAMETERS_NONE();
    zval *val = zend_read_property(oxphp_http_trace_context_ce, Z_OBJ_P(ZEND_THIS),
        "traceparent", sizeof("traceparent")-1, 1, NULL);
    RETURN_COPY_DEREF(val);
}
/* }}} */

/* ═══════════════════════════════════════════════════════════════
 *  End of supporting classes
 * ═══════════════════════════════════════════════════════════════ */

/* {{{ oxphp_http_request(): OxPHP\Http\Request
 * Returns an HTTP Request object for the current request context — a new one
 * on every call, each with caches and an attributes container of its own, and
 * each belonging to that request: its methods throw while another is served.
 * Throws OxPHP\Http\Exception\* if no active request. */
PHP_FUNCTION(oxphp_http_request)
{
    ZEND_PARSE_PARAMETERS_NONE();

    if (oxphp_req_seq() == 0) {
        oxphp_throw_no_request();
        RETURN_THROWS();
    }

    object_init_ex(return_value, oxphp_http_request_ce);
}
/* }}} */

/* {{{ oxphp_superglobals_enabled(): bool */
PHP_FUNCTION(oxphp_superglobals_enabled)
{
    ZEND_PARSE_PARAMETERS_NONE();
    RETURN_BOOL(oxphp_bridge_get_superglobals_enabled());
}
/* }}} */

/* {{{ oxphp_request_id(): string
 * Returns the hex request ID for the current request. */
PHP_FUNCTION(oxphp_request_id)
{
    ZEND_PARSE_PARAMETERS_NONE();

    const char *id = oxphp_bridge_get_request_id();
    if (id && id[0] != '\0') {
        RETURN_STRING(id);
    }
    RETURN_EMPTY_STRING();
}
/* }}} */

/* {{{ oxphp_worker_id(): int
 * Returns the worker thread index handling this request. */
PHP_FUNCTION(oxphp_worker_id)
{
    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_LONG(oxphp_bridge_get_worker_id());
}
/* }}} */

/* The runtime-hook categories this process installed, as a PHP list. Split from
 * the string the bridge publishes rather than worked out again here, so this
 * function and the /config endpoint — the other reader of that string — cannot
 * disagree about what is on. Empty where nothing was installed. */
static void oxphp_runtime_hooks_to_array(zval *out)
{
    array_init(out);

    const char *csv = oxphp_bridge_get_runtime_hooks();
    while (csv != NULL && *csv != '\0') {
        const char *comma = strchr(csv, ',');
        size_t len = comma ? (size_t) (comma - csv) : strlen(csv);
        if (len > 0) {
            add_next_index_stringl(out, csv, len);
        }
        if (comma == NULL) break;
        csv = comma + 1;
    }
}

/* {{{ oxphp_server_info(): array
 * Returns an array with server and request metadata. */
PHP_FUNCTION(oxphp_server_info)
{
    ZEND_PARSE_PARAMETERS_NONE();

    array_init(return_value);
    add_assoc_string(return_value, "version", PHP_OXPHP_SAPI_VERSION);
    add_assoc_long(return_value, "worker_id", oxphp_bridge_get_worker_id());
    add_assoc_double(return_value, "request_time", oxphp_bridge_get_request_time());
    add_assoc_bool(return_value, "worker_mode", oxphp_bridge_is_worker_mode());

    size_t root_len = 0;
    const char *root = oxphp_bridge_get_document_root(&root_len);
    if (root) {
        add_assoc_stringl(return_value, "document_root", root, root_len);
    } else {
        add_assoc_null(return_value, "document_root");
    }

    zval runtime_hooks;
    oxphp_runtime_hooks_to_array(&runtime_hooks);
    add_assoc_zval(return_value, "runtime_hooks", &runtime_hooks);
}
/* }}} */

/* {{{ oxphp_finish_request(): bool
 * Flush the HTTP response to the client immediately.
 * PHP continues executing for background tasks (analytics, cleanup, etc.).
 * Returns false if already called once in this request. */
PHP_FUNCTION(oxphp_finish_request)
{
    ZEND_PARSE_PARAMETERS_NONE();

    if (oxphp_bridge_is_finished()) {
        RETURN_FALSE;
    }

    /* Before the buffers close: under ob_implicit_flush() closing one flushes
     * the response, and a stream's first flush has to know this call made it.
     * Taken back when a fatal ends the call before it is marked finished: the
     * shutdown functions that run next are not this call. Neither PHP's output
     * layer nor its header callback catches that bailout (8.4.28, 8.5.13,
     * 8.6.0). */
    oxphp_bridge_set_finishing(true);
    zend_try {
        /* 1. Flush all PHP output buffering layers — triggers ub_write for
         *    any buffered content, landing it in the Rust RESPONSE buffer. */
        php_output_end_all();

        /* The headers go out now, as PHP-FPM's fastcgi_finish_request() sends
         * them (8.4.28, 8.5.13, 8.6.0): a response with no output has not sent them yet,
         * so its header_register_callback() callback and default Content-Type join
         * it here, and headers_sent() turns true. The callback is userland, and
         * may end the request with a bailout before it is marked finished. */
        php_header();
    } zend_catch {
        oxphp_bridge_set_finishing(false);
        zend_bailout();
    } zend_end_try();

    /* 2. Mark the request as finished so subsequent output is discarded. */
    oxphp_bridge_set_finished(true);

    /* 3. Trigger oxphp_flush callback which calls try_early_send() in Rust,
     *    snapshotting the current response and sending via oneshot channel. */
    sapi_flush();

    RETURN_TRUE;
}
/* }}} */

/* {{{ oxphp_is_worker(): bool
 * Check if the current request is being handled in worker mode. */
PHP_FUNCTION(oxphp_is_worker)
{
    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_BOOL(oxphp_bridge_is_worker_mode());
}
/* }}} */

/* {{{ oxphp_is_streaming(): bool
 * Check if the current request is in streaming mode. */
PHP_FUNCTION(oxphp_is_streaming)
{
    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_BOOL(oxphp_bridge_is_streaming());
}
/* }}} */

/* {{{ oxphp_stream_start(): bool
 * Put the request in streaming mode without sending anything: its headers and
 * status go out with its first flush, and a request that never flushes is
 * answered as an ordinary response. Returns false once the request is
 * finished. */
PHP_FUNCTION(oxphp_stream_start)
{
    ZEND_PARSE_PARAMETERS_NONE();

    if (oxphp_bridge_is_finished()) {
        RETURN_FALSE;
    }

    oxphp_bridge_set_stream_mode(true);

    RETURN_TRUE;
}
/* }}} */

/* {{{ oxphp_stream_flush(): bool
 * Activate streaming mode (if not already active), flush PHP output buffers,
 * and send buffered output as a chunk to the client.
 * The first call also sends HTTP headers to the client. */
PHP_FUNCTION(oxphp_stream_flush)
{
    ZEND_PARSE_PARAMETERS_NONE();

    /* If already finished, streaming is not possible */
    if (oxphp_bridge_is_finished()) {
        RETURN_FALSE;
    }

    /* Activate streaming mode on first call */
    if (!oxphp_bridge_is_streaming()) {
        oxphp_bridge_set_stream_mode(true);
    }

    /* Flush PHP output buffers → triggers ub_write for any buffered content */
    if (php_output_get_level() > 0) {
        php_output_flush_all();
    }

    /* Trigger SAPI flush → sends headers (first time) and chunk */
    sapi_flush();

    RETURN_TRUE;
}
/* }}} */

/* ─── Cooperative Sleep ───────────────────────────────────── */

/* The record of how far this request has been unwound for its cancellation,
 * for a request running outside a request fiber — what cancel_delivered is
 * inside one. Cleared at request startup (RINIT), which outside worker mode is
 * every request. */
static __thread uint8_t oxphp_cancel_delivered_outside_fiber = OXPHP_UNWOUND_NONE;

static uint8_t *oxphp_cancel_delivered_slot(void)
{
    return oxphp_current_fiber != NULL
        ? &oxphp_current_fiber->cancel_delivered
        : &oxphp_cancel_delivered_outside_fiber;
}

/* Called on every path that unwinds a request for its cancellation, just
 * before it does. */
static void oxphp_cancel_mark_delivered(void)
{
    *oxphp_cancel_delivered_slot() = oxphp_bridge_is_drain_hard()
        ? OXPHP_UNWOUND_HARD : OXPHP_UNWOUND_SOFT;
}

/* Whether an interrupt reaching this request now is to be passed on rather
 * than read as a cancellation: it has been unwound already, and either at the
 * drain deadline or while the deadline is still ahead.
 *
 * max_execution_time is the unwind none of those paths is sure to mark: the
 * engine checks EG(timed_out) before it would call the handler and ends the
 * request in zend_timeout() itself, and the server's error callback records it
 * by writing TIMEOUT into the reason cell, ahead of the error's display and
 * log. Nothing else writes TIMEOUT there — the handler
 * does too, only on its way to unwinding — so a cell that holds it is a request
 * that has been unwound for its timeout, and its shutdown functions, which a
 * request ending at the timeout still runs, are left alone like any other's. */
static bool oxphp_cancel_already_delivered(void)
{
    uint8_t unwound = *oxphp_cancel_delivered_slot();
    if (unwound == OXPHP_UNWOUND_NONE
        && oxphp_bridge_get_cancel_reason() == OXPHP_CANCEL_TIMEOUT) {
        unwound = OXPHP_UNWOUND_SOFT;
    }
    return unwound == OXPHP_UNWOUND_HARD
        || (unwound == OXPHP_UNWOUND_SOFT && !oxphp_bridge_is_drain_hard());
}

/* The fatal that ends a request the server cancels. */
static ZEND_COLD ZEND_NORETURN void oxphp_raise_cancellation(const char *reason)
{
    oxphp_cancel_mark_delivered();
    oxphp_soap_throws_no_fault();
    zend_error_noreturn(E_ERROR, "Request cancelled (%s)", reason);
}

/* Uncatchable drain bail for a fiber force-resumed by the scheduler's drain
 * sweep: mark the connection aborted (so shutdown handlers calling
 * connection_aborted()/connection_status() observe it), then unwind via
 * zend_error_noreturn — registered shutdown functions still run, a userland
 * try/catch cannot swallow it. Shared by every suspend point's resume path.
 *
 * The sweep's mark is spent on this unwind, so the shutdown functions that run
 * next can park and come back like any other code; only another pass of the
 * sweep ends them. `cancelled` keeps the consecutive-error breaker neutral. */
static ZEND_COLD ZEND_NORETURN void oxphp_fiber_drain_bail(oxphp_request_fiber *self)
{
    self->drain_kill = false;
    self->cancelled = true;
    PG(connection_status) |= PHP_CONNECTION_ABORTED;
    oxphp_raise_cancellation("shutdown");
}

/* Whether the code calling a suspend point is running on this fiber's own
 * context. It is not once a PHP script starts a userland Fiber (AMPHP, Revolt,
 * a bare `new Fiber`) inside an oxphp fiber: the userland fiber executes on its
 * own context while oxphp_current_fiber still names the outer one, since only
 * the oxphp scheduler ever maintains that pointer.
 *
 * Switching away from there would be silent corruption, not a degraded wait.
 * zend_fiber_switch_context() saves the continuation of whatever context is
 * actually running — the userland fiber's — while the scheduler later resumes
 * the outer fiber's now-stale handle, which still points inside Fiber::start().
 * The outer fiber would return from start() as though the userland fiber had
 * suspended, with no Suspension ever registered for it.
 *
 * So a suspend point checks this and takes its blocking path instead. Losing
 * cooperative scheduling under a userland fiber scheduler is a real cost, but a
 * predictable one. */
static bool oxphp_fiber_owns_current_context(oxphp_request_fiber *self)
{
    return EG(current_fiber_context) == &self->zf->context;
}

/* SAPI-side predicate for `oxphp_bridge_in_fiber`, and the test every suspend
 * point of ours makes before it parks (oxphp_fiber_can_park). CAN_PARK only on
 * the own context of a fiber the server runs a request or task on, with neither
 * fiber switching nor the server's parking blocked.
 *
 * Switching is blocked where leaving the current frame is not safe: by the
 * engine around a declare(ticks) handler and pcntl's signal dispatch, and by the
 * server around code it runs on another call's behalf, such as a FILTER_CALLBACK
 * or a comparison of array_multisort(). A switch there would return into a frame
 * the engine is in the middle of running, which is why the userland Fiber
 * methods refuse outright. oxphp_park_blocked is the server's own "do not park
 * here", which leaves userland fibers alone; so is a heap the running request's
 * own error left past memory_limit, until its end has tried to put the limit
 * back (oxphp_fiber_heap_refuses_park()). Every suspend point has a correct
 * non-suspending fallback, so taking it keeps the program's meaning.
 *
 * The refusal is answered before the context is looked at, because a context
 * nested in the fiber holds the same thread: a userland Fiber the request
 * started and sorts in, or the destructor fiber the engine's GC resumes even
 * where switching is blocked (Zend/zend_gc.c, 8.4.27 / 8.5.12). A wait there
 * keeps every request and task parked on the thread from running. So does one
 * with no such fiber current while a scheduler runs on the thread, which is code
 * on the scheduler's own frame (see oxphp_schedulers_on_thread).
 *
 * A user-level `Fiber::start()` outside any oxphp fiber never sets
 * `oxphp_current_fiber`, so the pointer alone answers that case. It does not
 * answer the nested one: a userland fiber started inside an oxphp fiber runs on
 * its own context while the pointer still names the outer fiber, and suspending
 * from there corrupts both (see oxphp_fiber_owns_current_context). */
int oxphp_in_oxphp_fiber(void) {
    if (oxphp_current_fiber == NULL) {
        return oxphp_schedulers_on_thread > 0 ? OXPHP_IN_FIBER_PARK_REFUSED : OXPHP_IN_FIBER_NO;
    }
    if (zend_fiber_switch_blocked() || oxphp_park_blocked || oxphp_fiber_heap_refuses_park()) {
        return OXPHP_IN_FIBER_PARK_REFUSED;
    }
    if (!oxphp_fiber_owns_current_context(oxphp_current_fiber)) {
        return OXPHP_IN_FIBER_NO;
    }
    return OXPHP_IN_FIBER_CAN_PARK;
}

/* The trace context the task fiber running on this thread was spawned with;
 * NULL on a request fiber (no cancel cell) or with no fiber running. A
 * userland fiber nested in the task still answers the task's. */
static const void *oxphp_current_task_trace(void) {
    if (oxphp_current_fiber == NULL || oxphp_current_fiber->cancel_cell == NULL) {
        return NULL;
    }
    return oxphp_current_fiber->task_trace;
}

static inline bool oxphp_fiber_can_park(void)
{
    return oxphp_in_oxphp_fiber() == OXPHP_IN_FIBER_CAN_PARK;
}

/* Take the cancellation a resumed fiber was handed. Every suspend point answers a
 * cancellation the same way, and every one of them ends the parking of this fiber
 * in libc-level waits for good: what runs next is cleanup, and a connect in a
 * finally block that suspended again would be handed the cancellation a second
 * time — the pool asks for it on every turn while the task is alive — instead of
 * doing what it did before the "net" category existed and holding the thread until
 * it finished. It does not matter which kind of wait took the cancellation first. */
static inline bool oxphp_fiber_take_cancel(oxphp_request_fiber *self)
{
    if (!self->cancel_requested) return false;
    self->cancel_requested = false;
    self->net_park_off = true;
    return true;
}

/* Internal: register timer and suspend current fiber.
 * duration_us is the sleep duration in microseconds.
 * Returns 1 if fiber-suspended (timer expired), 0 where it cannot park (use
 * the blocking fallback), -1 if the task was cancelled while sleeping (caller
 * throws). */
static int oxphp_fiber_sleep_us(uint64_t duration_us)
{
    /* Not where it can park — see oxphp_in_oxphp_fiber(). */
    if (!oxphp_fiber_can_park()) return 0;
    /* A request that ran past memory_limit is handed its error before it
     * parks, not after: the requests the thread runs meanwhile would otherwise
     * be the ones the engine reports it into — see oxphp_report_pending_oom().
     * And one being unwound for it does not park at all, or it would resume past
     * the frame it was leaving — see oxphp_park_refused_for_oom(). The other
     * three suspend points ask the same, after the same guard. */
    if (oxphp_park_refused_for_oom()) return OXPHP_FIBER_UNWIND;

    uint64_t duration_ms = (duration_us + 999) / 1000; /* round up */
    if (duration_ms == 0) duration_ms = 1;

    oxphp_request_fiber *self = oxphp_current_fiber;
    uint64_t timer_id = oxphp_bridge_timer_register(duration_ms);

    self->suspend_reason = OXPHP_SUSPEND_SLEEP;
    self->suspend_data.timer_id = timer_id;

    oxphp_current_fiber = NULL;
    if (oxphp_fiber_park(self) != 0) {
        /* Unwinding: an exception is already pending. Return to PHP without
         * adding one of our own so the VM tears the request down through the
         * loop's zend_try, which already recognises a graceful exit. */
        return OXPHP_FIBER_UNWIND;
    }
    /* --- RESUMED on timer expiry, OR force-resumed by the scheduler when the
     * task was cancelled (awaiter gave up) or the server is draining. */
    if (self->drain_kill) {
        oxphp_fiber_drain_bail(self);
    }
    if (oxphp_fiber_take_cancel(self)) {
        return -1; /* cancelled */
    }
    return 1;
}

/* Suspend the current fiber until one of `fds` is ready for the events it asks
 * for, its deadline elapses, or the fiber is cancelled. The scheduler owns the
 * readiness poll (oxphp_io_collect_ready), so the worker thread keeps serving
 * other fibers while this one waits. Mirrors oxphp_fiber_sleep_us(), including
 * its resume contract: an uncatchable bail on drain, a cancellation return
 * otherwise.
 *
 * `fds` is borrowed for the whole suspension and written back into: the
 * scheduler fills each entry's revents before resuming, so the caller reads
 * which of its descriptors fired. It must therefore live in the caller's frame,
 * which by construction outlives the wait. `owners` is borrowed on the same
 * terms and holds the identity each registration carries back; the caller only
 * has to supply the room, this fills it in.
 *
 * timeout_ns < 0 waits indefinitely. Returns 1 when a descriptor is ready,
 * 0 where it cannot park (or the set is unusable, or the scheduler cannot
 * watch it), -1 when the fiber was cancelled, -2 when the deadline
 * elapsed first, and OXPHP_FIBER_DRAINED for a drain kill of a wait libcurl
 * makes (see oxphp_curl_op), which every other wait bails for.
 *
 * A 0 means the caller must do the wait itself, blocking its thread — so the
 * set being unusable has to stay a caller's bug rather than a size a real
 * program reaches: OXPHP_MAX_WAIT_FDS is set at the ceiling PHP's own
 * multiplexed wait enforces, and a wider set is one PHP would have rejected
 * before ever calling a hook. */
#define OXPHP_FIBER_DRAINED (-10)
static int oxphp_fiber_io_wait(struct pollfd *fds, struct oxphp_io_owner *owners,
                               uint32_t nfds, int64_t timeout_ns)
{
    /* Not where it can park — see oxphp_in_oxphp_fiber(). */
    if (!oxphp_fiber_can_park()) return 0;
    if (fds == NULL || owners == NULL || nfds == 0 || nfds > OXPHP_MAX_WAIT_FDS) return 0;
    /* Out of memory — see oxphp_fiber_sleep_us. */
    if (oxphp_park_refused_for_oom()) return OXPHP_FIBER_UNWIND;

    oxphp_request_fiber *self = oxphp_current_fiber;

    uint64_t deadline_ns = 0;
    if (timeout_ns >= 0) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        deadline_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec
                      + (uint64_t)timeout_ns;
    }

    for (uint32_t i = 0; i < nfds; i++) {
        fds[i].revents = 0;
        owners[i].fiber = self;
        owners[i].idx = i;
    }

    /* Before the suspension is recorded, so a set the scheduler cannot watch
     * leaves nothing half-written to undo — the fiber simply never parked. */
    if (!oxphp_io_park(self, fds, owners, nfds)) return 0;

    self->suspend_reason = OXPHP_SUSPEND_IO_WAIT;
    self->suspend_data.io.fds = fds;
    self->suspend_data.io.owners = owners;
    self->suspend_data.io.nfds = nfds;
    self->suspend_data.io.expired = false;
    self->suspend_data.io.deadline_ns = deadline_ns;

    /* An internal destructor run while the VM unwinds can wait here with an
     * exception pending — PDO rolling back the transaction its object still
     * has open, mysqlnd reading off the rest of an unbuffered result. Zend does
     * not carry EG(exception) across a fiber switch, and the scheduler clears
     * what it finds pending once the fiber has parked, so the wait would come
     * back with the exception gone and the unwind would end there, the caller
     * going on as though the throwing call had returned. So it is set aside for
     * the suspension, as zend_objects_destroy_object() sets it aside around a
     * userland __destruct, and put back on every way out that goes on running
     * this code. It is dropped on the three that do not: the fiber torn down
     * while parked and a drain kill of any wait but libcurl's end the request or
     * the task, and a resume
     * that comes with an exception already pending — left on the thread by PHP
     * run outside any request or task — unwinds it with that one instead. */
    zend_object *pending = EG(exception);
    const zend_op *pending_opline = EG(opline_before_exception);
    EG(exception) = NULL;

    oxphp_current_fiber = NULL;
    if (oxphp_fiber_park(self) != 0) {
        /* Unwinding: an exception is already pending. Return to PHP without
         * adding one of our own so the VM tears the request down through the
         * loop's zend_try, which already recognises a graceful exit. */
        if (pending != NULL) OBJ_RELEASE(pending);
        return OXPHP_FIBER_UNWIND;
    }
    /* --- RESUMED once one descriptor is ready or the deadline passed, OR
     * force-resumed by the scheduler when the task was cancelled (awaiter gave
     * up) or the server is draining. */
    if (self->drain_kill && !self->curl_op.in_wait) {
        if (pending != NULL) OBJ_RELEASE(pending);
        oxphp_fiber_drain_bail(self);
    }
    /* oxphp_fiber_park() returned 0, so nothing is pending now. */
    if (pending != NULL) {
        EG(exception) = pending;
        EG(opline_before_exception) = pending_opline;
    }
    /* libcurl ends the transfer before the call bails (oxphp_curl_guarded). */
    if (self->drain_kill) return OXPHP_FIBER_DRAINED;
    if (oxphp_fiber_take_cancel(self)) {
        return -1; /* cancelled */
    }
    if (self->suspend_data.io.expired) {
        return -2; /* deadline */
    }
    return 1;
}

/* Suspend the current fiber until `fd` is readable or `timeout_us` has passed:
 * the park the bridge's flush makes on the descriptor a stream's queue turns
 * readable once there may be room in it. Returns what oxphp_fiber_io_wait()
 * does, with the deadline reported as 1, like a readable descriptor: the flush
 * looks again either way. */
static int oxphp_fiber_fd_wait(int fd, uint64_t timeout_us)
{
    struct pollfd pfd = {
        .fd = fd,
        .events = POLLIN,
        .revents = 0,
    };
    struct oxphp_io_owner owner;

    int rc = oxphp_fiber_io_wait(&pfd, &owner, 1, (int64_t) timeout_us * 1000);
    return rc == -2 ? 1 : rc;
}

/* {{{ oxphp_sleep(float $seconds): void
 * Cooperative sleep: suspends the current fiber (if inside one) to let other
 * requests proceed, falling back to blocking usleep when not in a fiber. */
PHP_FUNCTION(oxphp_sleep)
{
    double seconds;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_DOUBLE(seconds)
    ZEND_PARSE_PARAMETERS_END();

    if (seconds <= 0.0) return;

    uint64_t duration_us = (uint64_t)(seconds * 1000000.0);
    int rc = oxphp_fiber_sleep_us(duration_us);
    if (rc == OXPHP_FIBER_UNWIND) return;
    if (rc < 0) {
        oxphp_throw_exception("OxPHP\\Async\\AsyncException",
                              "Async task cancelled", 0);
        return;
    }
    if (rc) return;

    usleep((useconds_t)duration_us);
}
/* }}} */

/* {{{ oxphp_usleep(int $microseconds): void
 * Cooperative microsecond sleep: suspends the current fiber (if inside one)
 * to let other requests proceed, falling back to blocking usleep. */
PHP_FUNCTION(oxphp_usleep)
{
    zend_long microseconds;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(microseconds)
    ZEND_PARSE_PARAMETERS_END();

    if (microseconds <= 0) return;

    int rc = oxphp_fiber_sleep_us((uint64_t)microseconds);
    if (rc == OXPHP_FIBER_UNWIND) return;
    if (rc < 0) {
        oxphp_throw_exception("OxPHP\\Async\\AsyncException",
                              "Async task cancelled", 0);
        return;
    }
    if (rc) return;

    usleep((useconds_t)microseconds);
}
/* }}} */

/* ─── Runtime Hooks (RUNTIME_HOOKS) ──────────────────────────
 * Opt-in replacement of blocking native builtins with fiber-suspending
 * implementations. Handler pointers are swapped in the master function
 * table during MINIT — on the startup thread, before worker threads copy
 * the table; under ZTS the per-thread copies alias the same
 * zend_internal_function structs, so swapping after threads spawn would
 * be a data race and is never done. Outside a fiber the hooks delegate
 * to the saved original handler, byte-identical to native behavior — with
 * one exception wherever fibers run (worker mode, async task threads): the
 * socket hooks still refuse an operation that would wait on a stream a fiber is
 * parked on waiting for its reply (see oxphp_stream_claim). On a thread that runs
 * no fibers — a traditional-mode request thread or the CLI — nothing is ever
 * parked. */

static zif_handler oxphp_orig_sleep = NULL;
static zif_handler oxphp_orig_usleep = NULL;

/* Drop surrounding blanks from one comma-separated token, so a list written
 * the way a person writes one ("sleep, streams") names the same categories as
 * a list written without spaces. */
static void oxphp_hooks_trim_token(const char **tok, size_t *len)
{
    while (*len > 0 && ((*tok)[0] == ' ' || (*tok)[0] == '\t')) {
        (*tok)++;
        (*len)--;
    }
    while (*len > 0 && ((*tok)[*len - 1] == ' ' || (*tok)[*len - 1] == '\t')) {
        (*len)--;
    }
}

static bool oxphp_hooks_token_is(const char *tok, size_t len, const char *word)
{
    return len == strlen(word) && strncasecmp(tok, word, len) == 0;
}

/* The RUNTIME_HOOKS value as a (pointer, length) pair with surrounding blanks
 * removed, or NULL when unset, empty, or nothing but blanks. Trimming here
 * rather than per token is what makes " all" mean the same as "all". */
static const char *oxphp_hooks_env(size_t *out_len)
{
    const char *env = getenv("RUNTIME_HOOKS");
    if (!env || !*env) return NULL;

    size_t len = strlen(env);
    oxphp_hooks_trim_token(&env, &len);
    if (len == 0) return NULL;

    *out_len = len;
    return env;
}

/* RUNTIME_HOOKS grammar: unset/""/"0"/"false" = off; "1"/"true"/"all" = every
 * category; otherwise a comma-separated category list, blanks around each entry
 * ignored. This answers only "did the operator ask for this one"; the set of
 * categories that actually exist is oxphp_hook_categories[], which is what
 * startup validation reports against — keep the two in step when adding one. */
static bool oxphp_hooks_category_enabled(const char *category)
{
    size_t env_len = 0;
    const char *env = oxphp_hooks_env(&env_len);
    if (env == NULL) return false;

    if (oxphp_hooks_token_is(env, env_len, "0")
        || oxphp_hooks_token_is(env, env_len, "false")) {
        return false;
    }
    if (oxphp_hooks_token_is(env, env_len, "1")
        || oxphp_hooks_token_is(env, env_len, "true")
        || oxphp_hooks_token_is(env, env_len, "all")) {
        return true;
    }

    const char *p = env;
    const char *end = env + env_len;
    while (p < end) {
        const char *comma = memchr(p, ',', (size_t)(end - p));
        size_t len = comma ? (size_t)(comma - p) : (size_t)(end - p);
        const char *tok = p;
        p = comma ? comma + 1 : end;

        oxphp_hooks_trim_token(&tok, &len);
        if (oxphp_hooks_token_is(tok, len, category)) {
            return true;
        }
    }
    return false;
}

/* Hooked sleep(): native argument contract (mirrors ext/standard
 * PHP_FUNCTION(sleep)), cooperative suspend inside a fiber. Returns 0 only when
 * the whole wait elapsed, or for sleep(0), so the "seconds left on signal
 * interrupt" answer of the native builtin does not arise there. A sleep ended
 * early leaves without a count, by a bailout or a pending exception, matching
 * oxphp_sleep(). Where the fiber cannot be suspended the call is handed to that
 * builtin and answers whatever it answers. */
static ZEND_NAMED_FUNCTION(oxphp_hooked_sleep)
{
    if (oxphp_current_fiber == NULL) {
        oxphp_orig_sleep(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        return;
    }

    zend_long num;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(num)
    ZEND_PARSE_PARAMETERS_END();

    if (num < 0 || (zend_ulong) num > UINT_MAX) {
        zend_argument_value_error(1, "must be between 0 and %u", UINT_MAX);
        RETURN_THROWS();
    }

    if (num > 0) {
        int rc = oxphp_fiber_sleep_us((uint64_t) num * 1000000);
        if (rc == OXPHP_FIBER_UNWIND) return;
        if (rc < 0) {
            oxphp_throw_exception("OxPHP\\Async\\AsyncException",
                                  "Async task cancelled", 0);
            return;
        }
        if (rc == 0) {
            /* Nothing was waited for: the fiber could not be suspended here —
             * switching is blocked (a declare(ticks) handler, pcntl's signal
             * dispatch, the input build, a guarded filter_input_array) or a
             * userland scheduler owns the context. That is a "do it the
             * blocking way" answer, not a "skip it" one, so hand the call to
             * the native builtin, which is also what makes its signal-interrupt
             * return value reachable on this path. */
            oxphp_orig_sleep(INTERNAL_FUNCTION_PARAM_PASSTHRU);
            return;
        }
    }
    RETURN_LONG(0);
}

static ZEND_NAMED_FUNCTION(oxphp_hooked_usleep)
{
    if (oxphp_current_fiber == NULL) {
        oxphp_orig_usleep(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        return;
    }

    zend_long num;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_LONG(num)
    ZEND_PARSE_PARAMETERS_END();

    if (num < 0 || (zend_ulong) num > UINT_MAX) {
        zend_argument_value_error(1, "must be between 0 and %u", UINT_MAX);
        RETURN_THROWS();
    }

    if (num > 0) {
        int rc = oxphp_fiber_sleep_us((uint64_t) num);
        if (rc == OXPHP_FIBER_UNWIND) return;
        if (rc < 0) {
            oxphp_throw_exception("OxPHP\\Async\\AsyncException",
                                  "Async task cancelled", 0);
            return;
        }
        if (rc == 0) {
            /* Not suspendable here — see oxphp_hooked_sleep. The wait still has
             * to happen, so the native builtin does it. */
            oxphp_orig_usleep(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        }
    }
}

static bool oxphp_hook_swap(const char *name, size_t name_len,
                            zif_handler hook, zif_handler *orig_out)
{
    zend_function *fn = zend_hash_str_find_ptr(CG(function_table), name, name_len);
    if (!fn || fn->type != ZEND_INTERNAL_FUNCTION) {
        return false;
    }
    *orig_out = fn->internal_function.handler;
    fn->internal_function.handler = hook;
    return true;
}

static void oxphp_hook_restore(const char *name, size_t name_len, zif_handler orig)
{
    if (!orig) return;
    zend_function *fn = zend_hash_str_find_ptr(CG(function_table), name, name_len);
    if (fn && fn->type == ZEND_INTERNAL_FUNCTION) {
        fn->internal_function.handler = orig;
    }
}

/* ─── Hooked socket reads (category "streams") ───────────────
 * php_sockop_read() parks the calling thread inside php_pollfd_for() whenever a
 * blocking socket stream has no data yet. It is reached through
 * php_stream_socket_ops — PHP's own socket table, which is what a tcp:// stream
 * ends up reading through whether or not it carries that table itself: with
 * ext/openssl loaded the tcp transport is openssl's, and its read and write ops
 * delegate straight into this one. So replacing that one entry is enough to make
 * fsockopen(),
 * stream_socket_client() and everything layered on php_streams (mysqlnd and
 * phpredis included) suspend the current fiber instead of pinning the worker
 * thread while waiting for an answer.
 *
 * The table is patched in place rather than replaced per stream so that
 * php_stream_is(stream, PHP_STREAM_IS_SOCKET) keeps matching: a private ops
 * table would silently break socket_import_stream() and every other identity
 * check, and would miss sockets that never pass through the transport factory
 * (stream_socket_accept() results among them). unix://, udp:// and udg://
 * carry their own tables, which php-src keeps static and out of reach, and
 * ssl:// / tls:// layer the openssl table on top — none of them are hooked.
 *
 * Write readiness is deliberately NOT hooked. Read readiness is stable: while
 * the descriptor is this fiber's — which the claim below is what makes true —
 * nothing else drains it, so data that arrived is still there when the delegate
 * runs. Write readiness is not: the room in the send buffer is created and taken
 * away by the peer, so between waking on POLLOUT and the delegate's send() the
 * window can close again, after which php_sockop_write() blocks the thread for
 * its whole timeout anyway. Measured on a saturated socket, waiting for
 * writability made a blocking write cost its timeout twice (the fiber's wait plus
 * the delegate's) without ever preventing the block. Serving that correctly would
 * mean reimplementing the native retry and warning path, which is exactly what
 * this design refuses to do. The write op is still patched, but only to ask whose
 * exchange this is, and to wait for another fiber's to end — see the claim section
 * below; an uncontended write goes to the original handler untouched. */

static ssize_t (*oxphp_orig_sockop_read)(php_stream *, char *, size_t) = NULL;

/* Raised once the "net" category has taken over the libc-level waits. From then
 * on an operation that can park inside a poll() below the stream layer — a
 * write waiting for room, an OpenSSL loop — has to say which stream it is on, so
 * that the close hook can find it. Written on the startup thread only. */
static bool oxphp_net_installed = false;

/* Nanoseconds left on the stream's own timeout, mirroring how php_sockop_read
 * reads sock->timeout; tv_sec == -1 means "wait indefinitely". Nanoseconds
 * rather than milliseconds because the deadline is compared in nanoseconds:
 * rounding up here would coarsen a sub-millisecond timeout for nothing. What
 * still bounds the resolution is how often the deadline is looked at — once per
 * scheduler tick. */
static int64_t oxphp_sock_timeout_ns(const php_netstream_data_t *sock)
{
    if (sock->timeout.tv_sec == -1) return -1;
    return (int64_t) sock->timeout.tv_sec * 1000000000
           + (int64_t) sock->timeout.tv_usec * 1000;
}

/* ── Keeping one fiber's exchange out of another's ───────────
 *
 * Suspending a read mid-exchange is only safe while the connection is this
 * fiber's alone. An application that opens its database or cache client when the
 * worker boots — which is what WordPress, Laravel and Symfony do — hands every
 * request on that worker the same connection, and a second fiber's command
 * written into the middle of the first one's exchange breaks the protocol on the
 * wire. So a hooked operation claims the stream for its fiber (the table lives in
 * oxphp_fiber.c, which also releases the claim when the request or task ends),
 * and a fiber that meets someone else's claim waits for it to be given up.
 *
 * Waiting is a cooperative suspension, never a blocking one: the holder needs
 * this very worker thread to finish its own read and release, so blocking here
 * would deadlock the pair. It is built on oxphp_fiber_sleep_us() rather than on a
 * suspend reason of its own — polling at this granularity costs nothing on what
 * is by definition the contended path, and the timer suspension already carries
 * the whole resume contract: an uncatchable bail on drain, a cancellation
 * return. */

/* How often a waiting fiber looks again, and the ceiling the interval backs off
 * to. A millisecond is the floor either way — the timer these suspensions are
 * built on is registered in whole milliseconds — and it is fine enough to pick a
 * released connection back up well inside the noise of a query, while the backoff
 * keeps fifty fibers queued on one connection from costing anything measurable. */
#define OXPHP_STREAM_CLAIM_POLL_US     1000
#define OXPHP_STREAM_CLAIM_POLL_MAX_US 4000

typedef enum {
    OXPHP_CLAIM_OK = 0,   /* the stream is this fiber's; the caller may go ahead */
    OXPHP_CLAIM_BUSY,     /* another fiber holds it and this call was not going to wait */
    OXPHP_CLAIM_REFUSED,  /* another fiber held it past what this call would wait */
    OXPHP_CLAIM_THREW,    /* the wait was cancelled and an exception is pending */
} oxphp_stream_claim_result;

/* How long a fiber waits for a connection before giving up on the claim. The
 * holder releases when its request ends, so a wait that outlives the waiting
 * request's own budget would trade an immediate error for a stall — and the
 * stream's own timeout is no substitute for that budget: mysqlnd sets its streams
 * to mysqlnd.net_read_timeout, which ships as 86400 seconds, and a stream with no
 * timeout at all asks to wait forever. A deployment that configures neither ini
 * lands on 30s rather than on the fallback below: a server SAPI adds no ini
 * defaults of its own, so both stand at the engine's — 30 and 60. The 60 below is
 * for the deployment that disables both.
 *
 * On an async pool thread the directive is the whole of it: that thread holds no
 * execution deadline, so what bounds the wait is the value the directive carries
 * rather than a deadline anything is counting down. A task that lowers it with
 * set_time_limit() therefore shortens this wait for the tasks that follow it on
 * the same thread too, since the entry is rolled back at the end of a request and
 * that thread's request ends only with the thread. */
static int64_t oxphp_claim_budget_ns(void)
{
    zend_long limits[2] = {
        /* The request's current limit, deliberately: set_time_limit() is how a
         * request says how long it may run, and a wait inside it is bound by that.
         * A serving worker reads it from the engine rather than from the directive,
         * which on a worker carrying several requests is the worker's — the last
         * value any of them set — while the engine holds the limit of the request
         * that is running (see oxphp_exec_timer_enter(); on a build without a
         * per-thread timer the two hold the same value). Anywhere else the
         * directive is the one to read: an async pool thread never executes a
         * script and is left holding no execution deadline at all, so the
         * engine's field there is zero — reading it would lift this bound
         * rather than set one. */
        oxphp_serve_in_progress
            ? EG(timeout_seconds)
            : zend_ini_long("max_execution_time", sizeof("max_execution_time") - 1, 0),
        /* Startup value, equally deliberately. This one names the default deadline
         * of a socket *operation*, and waiting for a connection is not one — while
         * ini_set('default_socket_timeout', …) around a single fsockopen() or
         * file_get_contents() is ordinary library practice, and libraries routinely
         * do not put it back. Read as the current value, one library's unrestored
         * setting would shorten this bound for the request that made it, in the
         * direction of giving up early. zend_ini_long()'s orig flag answers with
         * the value the entry held before the request altered it.
         *
         * In worker mode that answer is the worker's own baseline rather than the
         * process default: what the boot script configured is the value entries
         * start from, and a directive the boot script set reports unmodified until
         * some request alters it. So a deployment that sets this ini in its
         * bootstrap gets the bound it asked for, and a library that sets it inside
         * a request does not move it — which is what the rollback between requests
         * already guarantees, with this reading holding within a request too. */
        zend_ini_long("default_socket_timeout", sizeof("default_socket_timeout") - 1, 1),
    };

    zend_long seconds = 0;
    for (size_t i = 0; i < 2; i++) {
        if (limits[i] <= 0) continue; /* 0 or negative: that ini imposes no bound */
        if (seconds == 0 || limits[i] < seconds) seconds = limits[i];
    }
    if (seconds <= 0) seconds = 60;

    return (int64_t) seconds * 1000000000;
}

/* Whether the site this is called from may write its line now, at most one a
 * second per thread. Contention is a per-operation event, and an application that
 * meets it once meets it in a loop: without this, a shared connection under load
 * writes a log line per query and the file says nothing the first line did not.
 * Thread-local rather than shared, so the counting costs no synchronisation and
 * each worker still gets to speak. */
static bool oxphp_contended_log_ready(int64_t *last_ns)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now_ns = (int64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;

    if (*last_ns != 0 && now_ns - *last_ns < 1000000000) return false;
    *last_ns = now_ns;
    return true;
}

/* One line per refusal, to the server log. Deliberately not an E_WARNING: the
 * operation fails exactly as a socket timeout fails, and adding a diagnostic the
 * engine can promote to an exception would make it fail differently — an
 * application whose error handler throws on warnings would unwind where a
 * timed-out read does not. Carries the descriptor, so a log full of these can be
 * read as one connection in trouble or as many. */
#define OXPHP_STREAM_CLAIM_REFUSED_LOG                                                      \
    "oxphp: refused a socket operation on fd %d because another fiber holds this stream "   \
    "(%s). One connection is shared between concurrent fibers, so the operation fails the " \
    "way a timeout would rather than landing inside that fiber's exchange. That can cost "  \
    "more than the call, on either side of an exchange: a client is free to read a "        \
    "refused operation as the server having gone, and mysqlnd does so for both — a write "  \
    "that sends nothing and a read that comes away empty each mark the connection gone, "   \
    "and it is answered as gone from then on, for as long as anything holds the handle. "   \
    "phpredis closes the connection on a refused read of a reply line. Any other refused "  \
    "read fails the call and leaves the rest of that reply unread on the connection, "      \
    "unless phpredis goes on to read another line of it, which closes it — except in a "    \
    "build of its development branch from commit 7ad2f79 on, which closes it on every "     \
    "refused read. A build of that branch from commit 48a46c7 on closes it on a refused "   \
    "write too (further refusals on this thread are logged at most once a second)"

static void oxphp_stream_claim_refused_log(int fd, const char *why)
{
    static __thread int64_t last_ns = 0;
    if (!oxphp_contended_log_ready(&last_ns)) return;

    /* Plain buffer rather than zend_strpprintf: this can be reached from a
     * shutdown path with no request arena. Sized from the text, so that only the
     * descriptor and the reason — a short literal at every caller — add to it. */
    char msg[sizeof(OXPHP_STREAM_CLAIM_REFUSED_LOG) + 256];
    snprintf(msg, sizeof(msg), OXPHP_STREAM_CLAIM_REFUSED_LOG, fd, why);
    oxphp_log_server(msg);
}

/* Whether the operation was going to wait at all. One that was not must not be
 * made to fail by a claim: its caller is written for an immediate answer, and
 * "nothing moved" is a reply it already handles, whereas a failure it never asked
 * for is not. */
static bool oxphp_sock_would_wait(const php_netstream_data_t *sock,
                                  const oxphp_request_fiber *owner)
{
    /* OpenSSL takes a blocking stream to non-blocking for the length of its own
     * read, write or handshake loop and puts it back afterwards, so a holder parked
     * in that loop shows everyone else a stream that never waits. The holder being
     * in one says the stream is a blocking one. */
    return (sock->is_blocked || owner->io_op.abort_on_cancel)
           && !(sock->timeout.tv_sec == 0 && sock->timeout.tv_usec == 0);
}

/* Whether the fiber holding this stream is, at this very moment, waiting for its
 * descriptor to become readable — which is what being parked half-way through an
 * exchange looks like from here, and the only moment at which another fiber's
 * bytes can land in the middle of one.
 *
 * Asked instead of trusting the claim outright, because a claim names a
 * `php_stream` and lives until its owner's request ends, while the stream itself
 * can be closed long before that: PHP frees the struct, the allocator hands the
 * same address to the next stream, and the entry would then answer for a
 * connection it has nothing to do with. The close hook does erase the entry, and
 * on every table these streams really carry, but it is not the whole answer: a
 * table first seen after a stream was already opened on it, or a free that never
 * reaches an ops->close at all, would still leave one behind. So the question is
 * asked of the owner rather than of the entry, and a stale entry cannot pass it:
 * whatever the old owner is doing, it is not waiting on the descriptor of a
 * stream that no longer exists.
 *
 * Read off the fiber itself rather than the scheduler's descriptor registry: a
 * parked fiber's suspension data is filled in by the frame it is parked in, so it
 * is valid exactly as long as the parking is, which is the window being asked
 * about. */
static bool oxphp_owner_awaits_fd(const oxphp_request_fiber *owner, int fd)
{
    if (owner == NULL || fd == -1) return false;
    if (owner->suspend_reason != OXPHP_SUSPEND_IO_WAIT) return false;

    const struct pollfd *fds = owner->suspend_data.io.fds;
    if (fds == NULL) return false;

    for (uint32_t i = 0; i < owner->suspend_data.io.nfds; i++) {
        if (fds[i].fd == fd) return true;
    }
    return false;
}

static oxphp_stream_claim_result oxphp_stream_await_holder(php_stream *stream,
                                                           const php_netstream_data_t *sock,
                                                           oxphp_request_fiber *self);

/* Whether a write can wait for the fiber parked on its stream: only one whose
 * bytes and whose client's state nothing else touches meanwhile, which is a
 * userland fwrite() or fputs() — what reaches the socket is the string argument
 * its frame holds — on a stream with no write filter.
 *
 * A C client is not that. Before it writes a command, mysqlnd resets the
 * connection's packet counter, and builds the command in a buffer the connection
 * owns if it fits (php_mysqlnd_cmd_write, 8.4.28 and 8.5.13): a second command on
 * the connection while the first waits breaks the exchange the first is part of,
 * and can overwrite the bytes it then sends. A write filter has run before the write gets
 * here, and its state is the stream's: a second write filtered while the first
 * waits can reach the socket ahead of it. */
static bool oxphp_write_may_wait(const php_stream *stream)
{
    if (stream->writefilters.head != NULL) return false;

    const zend_execute_data *call = EG(current_execute_data);
    if (call == NULL || call->func == NULL || call->func->type != ZEND_INTERNAL_FUNCTION) {
        return false;
    }
    /* NULL on the engine's own frames, a Fiber's base frame among them. */
    const zend_string *name = call->func->common.function_name;
    return name != NULL
           && (zend_string_equals_literal(name, "fwrite") || zend_string_equals_literal(name, "fputs"));
}

/* Ask to use `stream` on behalf of the running fiber, and record the claim.
 *
 * A conflict exists only in the window where it is real — the holder parked on
 * this descriptor waiting for its reply — and otherwise the claim is taken over,
 * which is also what clears an entry left behind by a stream that has since been
 * freed. In that window a write from a fiber waits for the holder's exchange to
 * end (oxphp_stream_await_holder) where the hook allows it (`may_wait`) and the
 * write is one that can (oxphp_write_may_wait), because a refused write is what a
 * client with no guarded entry point — Predis — reads as a dead connection and
 * closes, under the holder. Anything else is refused, with the answer a socket
 * timeout gives; why a read cannot wait is set out at the wait.
 *
 * `self` is NULL for code running outside any request fiber — a destructor the
 * worker loop's cycle collection runs between requests. That code is checked like
 * a fiber, but its writes are refused rather than kept waiting — it has nothing to
 * suspend into — and it is never recorded: an entry with no owner would erase the
 * holder's claim, and there is no request end to release one from. For every client
 * but phpredis this is the only level such code is refused at. The client level's
 * claim lasts to the end of the holder's request rather than its exchange, so code
 * that cannot wait would be refused on the claim alone for a connection nobody is
 * using at that moment; here the refusal is confined to the holder being parked on
 * this descriptor for its reply, which is the one window where the operation would
 * land inside its exchange. phpredis built from its development branch closes the
 * connection on a refused write from commit 48a46c7 on, so phpredis calls are
 * refused a level up as well, while the holder is inside a call on the connection:
 * see oxphp_redis_mid_exchange(). */
static oxphp_stream_claim_result oxphp_stream_claim(php_stream *stream,
                                                   const php_netstream_data_t *sock,
                                                   oxphp_request_fiber *self, bool may_wait)
{
    oxphp_request_fiber *owner = oxphp_claim_owner(stream);
    if (owner != NULL && owner != self && oxphp_owner_awaits_fd(owner, sock->socket)) {
        /* An operation that was never going to wait keeps the answer it already
         * has for a descriptor with nothing on it, rather than being handed a
         * failure it did not ask for. */
        if (!oxphp_sock_would_wait(sock, owner)) return OXPHP_CLAIM_BUSY;

        if (!may_wait || self == NULL || !oxphp_write_may_wait(stream)) {
            oxphp_stream_claim_refused_log(sock->socket,
                                           "it is parked on this connection waiting for a reply");
            return OXPHP_CLAIM_REFUSED;
        }
        oxphp_stream_claim_result waited = oxphp_stream_await_holder(stream, sock, self);
        if (waited != OXPHP_CLAIM_OK) return waited;
    }

    if (self != NULL && !oxphp_claim_acquire(stream, self)) {
        /* The claim table could not grow. The operation still goes ahead —
         * turning an allocation failure into a failed request would be worse
         * than the exposure — but from here on this stream is unprotected, so
         * say so once. */
        static atomic_flag warned = ATOMIC_FLAG_INIT;
        if (!atomic_flag_test_and_set(&warned)) {
            oxphp_log_server("oxphp: could not record which fiber holds a socket stream (out of "
                             "memory); socket operations on it are no longer kept apart between "
                        "concurrent fibers");
        }
    }
    return OXPHP_CLAIM_OK;
}

/* Defined below, with the rest of the ops-table patching: make sure the close
 * hook is installed on the table this stream really carries, and find the
 * original close for a table it was installed on. */
static void oxphp_note_stream_ops(php_stream *stream);
static int (*oxphp_orig_close_for(const php_stream_ops *table))(php_stream *, int);

/* What was replaced in one stream ops table, recorded so the replacement can
 * delegate to the original and so the table can be put back. The close slot is
 * taken in every table a socket stream carries; the others only where the "net"
 * category took them over, and a NULL says the slot was left alone. */
typedef struct {
    php_stream_ops *table;
    int (*orig_close)(php_stream *, int);
    ssize_t (*orig_read)(php_stream *, char *, size_t);
    ssize_t (*orig_write)(php_stream *, const char *, size_t);
    int (*orig_set_option)(php_stream *, int, int, void *);
    int prot;
} oxphp_patched_ops_entry;

static const oxphp_patched_ops_entry *oxphp_patched_ops_lookup(const php_stream_ops *table);
static bool oxphp_ops_is_openssl(const php_stream_ops *table);

/* The stream the last "closed while this fiber waited" fatal was raised for. Set
 * on the way into the fatal and read by the one frame that sits between it and the
 * coroutine's zend_try and has something to put back — see the read hook — which
 * must not write into a stream that fatal exists because it was freed. Only
 * compared, never dereferenced. */
static __thread const php_stream *oxphp_stream_gone = NULL;

/* The end of a request whose stream was closed by another fiber while it waited
 * on it: see the read hook for why nothing else is possible. E_ERROR unwinds to
 * the coroutine's own zend_try, so this does not return. `reading` picks the
 * wording: a wait reached from a libc-level poll() is not always a read. */
static void oxphp_raise_stream_closed_while_parked(bool reading, const php_stream *stream)
{
    /* Not with an exception pending, which zend_error() would report first as
     * uncaught — through the exception's __toString(), PHP code where the class
     * defines one. The one found here can be what a wait set aside and put back:
     * a destructor waiting on a socket while the VM unwound towards a catch that
     * will not run now, so the log would blame the end of the request on an
     * exception its code catches. Dropped, as the wait drops it on a drain kill —
     * released rather than cleared: zend_clear_exception() also points the
     * current frame at the opline that threw, and a destructor run as its frame
     * was left has the caller's frame current, whose line the fatal names. */
    if (EG(exception) != NULL) {
        zend_object *pending = EG(exception);
        EG(exception) = NULL;
        OBJ_RELEASE(pending);
    }
    oxphp_stream_gone = stream;
    if (reading) {
        zend_error(E_ERROR,
                   "oxphp: the connection this request was reading from was closed by "
                   "another fiber while this one waited for its reply. One connection "
                   "is shared between concurrent fibers, and the read cannot be "
                   "completed or reported on a connection that no longer exists");
    }
    zend_error(E_ERROR,
               "oxphp: the connection this request was using was closed by another "
               "fiber while this one waited on it. One connection is shared between "
               "concurrent fibers, and the operation cannot be completed or reported "
               "on a connection that no longer exists");
}

/* An operation on a socket stream starts from an empty group and puts back what it
 * found. Not a formality: the operation runs PHP's own code, and that code calls
 * userland — an error handler for the notice a failed send raises, a stream
 * context's notifier for the progress of a transfer, a handler for the warning a
 * connect raises about its bindto — and what runs there can start an operation of its own, on another
 * stream or another connect, while this one is still open. One that took the group
 * over and cleared it when it ended would leave the outer operation without its
 * name for whatever it waits on next, and without a connect that was still going on,
 * and those waits would then stay on the thread.
 *
 * What was found is kept by the caller, in its own frame, and linked from the new
 * group: see oxphp_io_op. That keeps the stream an enclosing operation is inside
 * visible to the close hook while a nested one is under way, and it is what the
 * check at the end of the nested operation relies on. Another fiber can close the
 * stream the enclosing operation is inside while this fiber is parked in the nested
 * one, and the enclosing operation goes on, when it resumes, with the struct that
 * close freed — the frames of PHP's own code that called out to userland read it as
 * soon as the callback returns. Nothing can make that operation safe to continue,
 * so the nested one's end is where it is stopped, the way a parked read is stopped
 * when it wakes. */
static inline void oxphp_io_op_push(oxphp_request_fiber *self, php_stream *stream,
                                    bool tls_loop, oxphp_io_op *outer)
{
    *outer = self->io_op;
    self->io_op = (oxphp_io_op) {.stream = stream, .abort_on_cancel = tls_loop, .outer = outer};
}

static inline void oxphp_io_op_pop(oxphp_request_fiber *self, const oxphp_io_op *outer)
{
    self->io_op = *outer;
    if (self->io_op.stream != NULL && self->io_op.stream_closed) {
        const php_stream *gone = self->io_op.stream;
        /* The frames that would put the rest back are the ones the fatal skips. */
        self->io_op = (oxphp_io_op) {0};
        oxphp_raise_stream_closed_while_parked(false, gone);
        /* not reached */
    }
}

/* Wait, for a write, until the fiber parked on this stream for its reply is no
 * longer parked on it.
 *
 * A write can wait here and a read cannot. Both hold `stream` and its
 * php_netstream_data_t across the wait, and any other fiber can close both
 * meanwhile; the close hook covers that, because this fiber names the stream in
 * its io_op and is listed where the hook finds it, and once told the stream is
 * gone it ends the request instead of touching either struct again. What a read
 * cannot survive is its buffer: on a buffered stream, the default,
 * _php_stream_fill_read_buffer() hands it a pointer into the stream's own read
 * buffer, which the holder's read may fill or reallocate while this fiber sleeps.
 * A write is handed the caller's buffer, which for the writes that get here —
 * oxphp_write_may_wait — stays put while the frames above it are suspended.
 *
 * Bounded by the smaller of the stream's own timeout — what the caller asked a
 * write to take at most — and the bound every claim has. A wait that runs out is
 * refused. */
static oxphp_stream_claim_result oxphp_stream_await_holder(php_stream *stream,
                                                           const php_netstream_data_t *sock,
                                                           oxphp_request_fiber *self)
{
    const int fd = sock->socket;

    /* The close hook is the only thing that can tell this wait its stream is gone,
     * so a stream on a table it was never installed on — the registry was full —
     * cannot wait. */
    if (oxphp_patched_ops_lookup(stream->ops) == NULL) {
        oxphp_stream_claim_refused_log(fd, "it is parked on this connection waiting for a reply");
        return OXPHP_CLAIM_REFUSED;
    }

    int64_t bound_ns = oxphp_claim_budget_ns();
    int64_t timeout_ns = oxphp_sock_timeout_ns(sock);
    if (timeout_ns >= 0 && timeout_ns < bound_ns) bound_ns = timeout_ns;

    struct timespec started;
    clock_gettime(CLOCK_MONOTONIC, &started);

    oxphp_io_op outer;
    oxphp_io_op_push(self, stream, false, &outer);
    oxphp_stream_wait_enter(self);

    oxphp_stream_claim_result result = OXPHP_CLAIM_REFUSED;
    const char *why = NULL;
    uint64_t step_us = OXPHP_STREAM_CLAIM_POLL_US;
    for (;;) {
        int rc = oxphp_fiber_sleep_us(step_us);
        /* Before anything reads `stream` or `sock` again: both may be freed. */
        if (self->io_op.stream_closed) {
            oxphp_stream_wait_leave(self);
            /* The frames that would put the rest back are the ones the fatal skips. */
            self->io_op = (oxphp_io_op) {0};
            oxphp_raise_stream_closed_while_parked(false, stream);
            /* not reached */
        }
        if (rc == 0) {
            /* Nothing to suspend into — a userland fiber scheduler owns the context,
             * or switching is blocked here — and blocking the thread would only wait
             * out the bound: the holder runs on this thread. */
            why = "it is parked on this connection waiting for a reply, and this context "
                  "cannot be suspended to wait for it";
            break;
        }
        if (rc == OXPHP_FIBER_UNWIND) {
            /* An exception is already pending; nothing of ours is added to it. */
            result = OXPHP_CLAIM_THREW;
            break;
        }
        if (rc < 0) {
            oxphp_throw_exception("OxPHP\\Async\\AsyncException", "Async task cancelled", 0);
            result = OXPHP_CLAIM_THREW;
            break;
        }

        oxphp_request_fiber *owner = oxphp_claim_owner(stream);
        if (owner == NULL || owner == self || !oxphp_owner_awaits_fd(owner, fd)) {
            result = OXPHP_CLAIM_OK;
            break;
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t spent_ns = (int64_t) (now.tv_sec - started.tv_sec) * 1000000000
                           + (int64_t) (now.tv_nsec - started.tv_nsec);
        if (spent_ns >= bound_ns) {
            why = "it stayed parked on this connection waiting for a reply for longer than "
                  "this write waits";
            break;
        }

        step_us *= 2;
        if (step_us > OXPHP_STREAM_CLAIM_POLL_MAX_US) step_us = OXPHP_STREAM_CLAIM_POLL_MAX_US;
    }

    oxphp_stream_wait_leave(self);
    oxphp_io_op_pop(self, &outer);
    if (why != NULL) oxphp_stream_claim_refused_log(fd, why);
    return result;
}

/* The original read, with the stream named on the fiber while it runs. Once the
 * wait above has ended, php_sockop_read() polls the descriptor again, and when what
 * the first wait ended on is gone by then — a spurious wake, bytes taken by
 * something outside php_streams — that poll is a second wait, which the "net"
 * category parks. It needs the stream named for the close hook for the reason the
 * first one did, and the name the first one set was cleared when it ended. */
static ssize_t oxphp_orig_read_named(php_stream *stream, char *buf, size_t count)
{
    oxphp_request_fiber *self = oxphp_current_fiber;
    if (!oxphp_net_installed || self == NULL) {
        return oxphp_orig_sockop_read(stream, buf, count);
    }

    oxphp_io_op outer;
    oxphp_io_op_push(self, stream, false, &outer);
    ssize_t nr = oxphp_orig_sockop_read(stream, buf, count);
    oxphp_io_op_pop(self, &outer);
    return nr;
}

/* A read the "net" category parks that the "streams" category never did — one on a
 * transport that is not tcp: unix, udp, udg, a socket pair, an exported socket —
 * stays on the thread once the fiber has been cancelled, as every other wait the
 * category parks does. What runs after a cancellation is cleanup, the pool asks for
 * the cancellation again on every turn while the task is alive, and a cleanup read
 * that parked would be handed it a second time: a rollback sent over a unix socket
 * from a finally block would be thrown out of before it was read. Before the
 * category those reads held the thread, and so they do again. A tcp read keeps what
 * the "streams" category always did. */
static inline bool oxphp_read_holds_thread(const php_stream *stream)
{
    const oxphp_request_fiber *self = oxphp_current_fiber;
    return self != NULL && (self->net_park_off || self->net_park_hold != 0)
           && stream->ops != &php_stream_socket_ops && !oxphp_ops_is_openssl(stream->ops);
}

static ssize_t oxphp_sockop_read_plain(php_stream *stream, char *buf, size_t count)
{
    php_netstream_data_t *sock = (php_netstream_data_t *) stream->abstract;

    /* Before anything else, and for every read rather than only the ones that
     * would wait: bytes already buffered on the stream belong to whichever
     * fiber's exchange put them there, so handing them to another one is the
     * same defect as reading them off the wire. Outside a fiber too: code that
     * runs between requests can reach a connection a parked fiber is reading, and
     * is refused the same way — see oxphp_stream_claim. */
    if (sock != NULL && sock->socket != -1) {
        /* Whichever table this stream carries has to route its close through the
         * hook before the read below can park on it — the close is the only
         * warning a parked fiber gets that the stream is being freed. Only a
         * fiber parks. */
        if (oxphp_current_fiber != NULL) oxphp_note_stream_ops(stream);

        oxphp_stream_claim_result claim =
            oxphp_stream_claim(stream, sock, oxphp_current_fiber, false);
        if (claim == OXPHP_CLAIM_BUSY) {
            /* A read that was never going to wait gets the answer it already has
             * for a descriptor with nothing on it: zero bytes, try again.
             * php_sockop_read() reaches the same value through recv()'s EAGAIN,
             * and its callers stop reading on it. */
            return 0;
        }
        if (claim == OXPHP_CLAIM_REFUSED) {
            /* php_sockop_read()'s own timeout answer with nothing handed over.
             * Not the `has_buffered_data ? 0 : -1` it uses there: those buffered
             * bytes are the holder's, so this read must come away empty either
             * way. */
            sock->timeout_event = true;
            return -1;
        }
    }

    /* The condition under which php_sockop_read() would call
     * php_sock_stream_wait_for_data(): a blocking socket with a nonzero
     * timeout and nothing buffered from a previous read. Every other case it
     * serves without waiting, so it runs unchanged. */
    if (oxphp_current_fiber != NULL && sock != NULL && sock->socket != -1
        && sock->is_blocked && !stream->has_buffered_data
        && !(sock->timeout.tv_sec == 0 && sock->timeout.tv_usec == 0)
        && !oxphp_read_holds_thread(stream)) {
        /* PHP_POLLREADABLE is exactly what php_sock_stream_wait_for_data()
         * waits for; matching it keeps this suspension from ending on an
         * event the delegate would go on to block for. */
        int64_t budget_ns = oxphp_sock_timeout_ns(sock);
        struct timespec started;
        clock_gettime(CLOCK_MONOTONIC, &started);

        struct pollfd pfd = {
            .fd = sock->socket,
            .events = PHP_POLLREADABLE,
            .revents = 0,
        };
        struct oxphp_io_owner owner;

        /* Say which stream this fiber is about to be parked inside an operation
         * on, so the close hook can find it. Kept on the fiber and not here
         * because this frame is not run again on every way out of the wait: a
         * drain kill bails past it. */
        oxphp_request_fiber *self = oxphp_current_fiber;
        oxphp_io_op outer;
        oxphp_io_op_push(self, stream, false, &outer);

        int rc = oxphp_fiber_io_wait(&pfd, &owner, 1, budget_ns);

        /* First, before rc, before `sock`, and before returning anywhere: if the
         * stream was closed while this fiber waited, both it and its
         * php_netstream_data_t have been freed, and so has everything the frames
         * above would go on to read. Returning a value is not an option —
         * php_stream_read() reads the stream again after this hook hands control
         * back — so the only safe exit is the one that does not pass through
         * those frames at all. E_ERROR unwinds to the coroutine's own zend_try:
         * this request ends with a 500, the worker keeps serving.
         *
         * Checked even for an unwind that already has an exception pending, since
         * that one would return through the same freed frames. */
        bool stream_gone = self->io_op.stream_closed;
        if (stream_gone) {
            /* Nothing is put back on this path. The group before the wait names the
             * same stream — the operation that delegated here named it — and it has
             * just been freed; the fatal below skips that operation, which is what
             * would have taken the name and the abort flag back, and both would
             * outlive it for as long as shutdown functions and destructors run. A
             * wait there that nothing names would then pass for one on this stream,
             * and a cancellation of it would shut down whatever descriptor now has
             * the freed stream's number. */
            self->io_op = (oxphp_io_op) {0};
            oxphp_raise_stream_closed_while_parked(true, stream);
            /* not reached */
        }
        /* Back to what it was: a TLS stream that has not started its handshake
         * delegates its reads here from an operation that named the stream itself,
         * and that name has to outlive this wait. */
        oxphp_io_op_pop(self, &outer);

        if (rc == OXPHP_FIBER_UNWIND) {
            /* Unwinding — see OXPHP_FIBER_UNWIND — return the read's error
             * value and add nothing of our own. */
            return -1;
        }
        if (rc == 0) {
            /* Declined the suspension — a userland fiber scheduler owns the
             * context, so nothing was waited for. Step aside completely: with
             * no time spent there is no budget to subtract, and handing the
             * read over untouched is what this case promises. */
            return oxphp_orig_read_named(stream, buf, count);
        }
        if (rc == -1) {
            /* Cancelled, not timed out. php_sock_stream_wait_for_data() clears
             * this flag before every wait, so leaving a previous read's value
             * behind would have stream_get_meta_data() report a timeout that
             * did not happen. */
            sock->timeout_event = false;
            oxphp_throw_exception("OxPHP\\Async\\AsyncException",
                                  "Async task cancelled", 0);
            return -1;
        }
        if (rc == -2) {
            /* Timed out — php_sockop_read's own timeout branch. Nothing is
             * buffered in this branch, so -1 is the value it would return. */
            sock->timeout_event = true;
            return -1;
        }

        /* Ready. The delegate polls the descriptor once more and normally
         * returns from that poll at once — but if the data is gone by then (a
         * spurious wake, or something outside php_streams draining the same
         * descriptor) it would wait the socket's *whole* timeout again, making
         * the worst case twice what the caller asked for. Hand it only what is
         * left of the budget, and
         * put the real value back afterwards. Anything below a microsecond is
         * floored there rather than to zero, which php_sockop_read() reads as
         * "do not wait at all" and answers differently. */
        if (budget_ns > 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t spent_ns = (int64_t)(now.tv_sec - started.tv_sec) * 1000000000
                               + (int64_t)(now.tv_nsec - started.tv_nsec);
            int64_t left_us = (budget_ns - spent_ns) / 1000;
            if (left_us < 1) left_us = 1;

            struct timeval saved = sock->timeout;
            sock->timeout.tv_sec = (time_t)(left_us / 1000000);
            sock->timeout.tv_usec = (suseconds_t)(left_us % 1000000);

            /* php_sockop_read() runs userland code on its way out — a stream
             * context's notification callback — so it can leave through
             * zend_bailout(); a fatal error in that callback is enough. The shortened
             * timeout must not survive that unwind: on a persistent stream the
             * socket outlives the request, and every later read on that
             * connection would inherit whatever fraction of the budget was
             * left here. */
            volatile ssize_t nr = -1;
            oxphp_stream_gone = NULL;
            zend_try {
                nr = oxphp_orig_read_named(stream, buf, count);
            } zend_catch {
                /* Not when the way out is the fatal for a stream closed under a
                 * second wait inside that read: the struct this would write into
                 * is the one that close freed. */
                if (oxphp_stream_gone != stream) {
                    sock->timeout = saved;
                }
                zend_bailout();
            } zend_end_try();
            sock->timeout = saved;

            return nr;
        }
    }

    return oxphp_orig_read_named(stream, buf, count);
}

/* What the plain socket handlers have in common, the read and write below and the
 * stream option handler further down. OpenSSL registers the tcp transport too, so
 * a stream that never had crypto switched on carries its ops table, and the
 * operation OpenSSL's wrapper has bracketed as a TLS loop — see
 * oxphp_net_op_enter — arrives here, at the plain handler, because there is no
 * session to run it through. What waits in there is PHP's own poll(), and a
 * cancellation of it ends the wait by returning, like any other plain wait. The
 * abort flag, which says "the loop of a TLS session would wait again", is false
 * for the length of the call: left up, a cancelled write on an ordinary tcp://
 * connection would shut the connection down for everyone who uses it afterwards,
 * and the owner would read to other fibers as one that waits whatever the stream's
 * own mode says. Put back when the call returns, since a TLS bracket that this
 * call is a step of — the TCP connect inside an ssl:// connect — goes on to its
 * handshake. A fatal out of the call leaves it down, which is the safe side. */
static inline bool oxphp_plain_path_enter(oxphp_request_fiber *self)
{
    bool was = self != NULL && self->io_op.abort_on_cancel;
    if (was) self->io_op.abort_on_cancel = false;
    return was;
}

static inline void oxphp_plain_path_leave(oxphp_request_fiber *self, bool was)
{
    if (was) self->io_op.abort_on_cancel = true;
}

static ssize_t oxphp_hooked_sockop_read(php_stream *stream, char *buf, size_t count)
{
    oxphp_request_fiber *self = oxphp_current_fiber;
    bool abort_was = oxphp_plain_path_enter(self);
    ssize_t nr = oxphp_sockop_read_plain(stream, buf, count);
    oxphp_plain_path_leave(self, abort_was);
    return nr;
}

/* Hooked socket write. Not a readiness hook — write readiness stays with PHP,
 * for the reason set out above the read hook — and when the stream is free or
 * already this fiber's, the call goes straight to the original handler, byte for
 * byte the native path. It exists for the other half of an exchange: writing the
 * command is what starts one, so a second fiber's command landing in the middle
 * of the first one's is what actually breaks the protocol, and no read hook can
 * see that happen. */
static ssize_t (*oxphp_orig_sockop_write)(php_stream *, const char *, size_t) = NULL;

static ssize_t oxphp_sockop_write_plain(php_stream *stream, const char *buf, size_t count)
{
    php_netstream_data_t *sock = (php_netstream_data_t *) stream->abstract;

    if (sock != NULL && sock->socket != -1) {
        /* Here as well as in the read hook: a command written on a connection is
         * normally the first thing a fiber does with it, so this is where a
         * transport's table is usually seen first. Outside a fiber the claim is
         * checked and not taken, as in the read hook. */
        if (oxphp_current_fiber != NULL) oxphp_note_stream_ops(stream);

        /* Not on a stream OpenSSL carries — with OpenSSL loaded, every tcp:// one —
         * because there this hook is OpenSSL's plain branch, chosen before the
         * call: a holder that turned TLS on while this write waited would have it
         * sent unencrypted. Such a write waits in oxphp_hooked_ssl_write instead,
         * ahead of that choice, and is refused here where that hook is not
         * installed. */
        oxphp_stream_claim_result claim = oxphp_stream_claim(
            stream, sock, oxphp_current_fiber, !oxphp_ops_is_openssl(stream->ops));
        if (claim == OXPHP_CLAIM_BUSY) {
            /* Nothing sent, which is what php_sockop_write() reports for a write
             * that cannot proceed and was not going to wait. Costs whatever the
             * refusal below costs, for a client that reads a short write the way
             * mysqlnd does — it tests the count rather than the sign — but it is
             * reached only on a stream that was not going to wait for room, which
             * these clients do not set up. */
            return 0;
        }
        if (claim == OXPHP_CLAIM_REFUSED) {
            /* php_sockop_write()'s own timeout answer: mark the stream and report
             * that nothing was sent. Reached where the write could not wait for the
             * holder, or waited and gave up.
             *
             * Worth knowing what that answer costs, because it is more than the
             * call, and not only on this side of an exchange. A client is free to
             * read a refused operation as something worse than a failed command,
             * and mysqlnd does so for both: a write that sends nothing marks the
             * connection gone and closes it, and a read that comes away empty
             * marks it gone where it stands. Every later command on it is then
             * answered from that state without touching the wire, so what is lost
             * is the connection rather than the call, for as long as anything
             * holds the handle. phpredis built from its development branch closes
             * the connection on a write that fails from commit 48a46c7 on, and on
             * any read that does from 7ad2f79 on; the close wakes the holder parked
             * on it. The read side is reached the same way this one is,
             * through the calls a claim does not stand in front of. That is what
             * makes this the last resort rather than the mechanism — a guarded
             * client's calls from a fiber are kept from reaching here by the claim
             * taken a level up, which waits, and phpredis's from outside every
             * fiber by a refusal taken there, which sends nothing. */
            sock->timeout_event = true;
            return -1;
        }
        if (claim == OXPHP_CLAIM_THREW) {
            /* Cancelled or unwound while waiting, with the exception pending. The
             * stream is still there: a close while waiting does not return here. */
            return -1;
        }
    }

    /* A write that has to wait for room waits in a poll() below this hook, which
     * the "net" category parks. The stream is named for the close hook exactly as
     * a parked read names it, since the same thing can happen to it: another
     * fiber closes the connection while this one is suspended inside it. */
    oxphp_request_fiber *self = oxphp_current_fiber;
    if (oxphp_net_installed && self != NULL && sock != NULL && sock->socket != -1) {
        oxphp_io_op outer;
        oxphp_io_op_push(self, stream, false, &outer);
        ssize_t written = oxphp_orig_sockop_write(stream, buf, count);
        oxphp_io_op_pop(self, &outer);
        return written;
    }

    return oxphp_orig_sockop_write(stream, buf, count);
}

static ssize_t oxphp_hooked_sockop_write(php_stream *stream, const char *buf, size_t count)
{
    oxphp_request_fiber *self = oxphp_current_fiber;
    bool abort_was = oxphp_plain_path_enter(self);
    ssize_t nw = oxphp_sockop_write_plain(stream, buf, count);
    oxphp_plain_path_leave(self, abort_was);
    return nw;
}

/* Hooked socket close, and the one place a fiber parked inside a read on this
 * stream can be told that the memory it is parked on is about to be freed.
 *
 * Two things happen here, and both are about a php_stream address outliving the
 * stream: the claim naming it has to go, because the allocator hands that address
 * to the next stream; and a fiber suspended inside a read on it has to be woken
 * and marked, because everything it would do on resuming — its own frame, and
 * php_stream_read() above it — reads the struct this call is about to free. A
 * write waiting for that fiber holds the struct the same way, and is marked too.
 *
 * Delegation goes through the table the stream carries rather than one saved
 * pointer: this hook is installed on more than one ops table (see the capture
 * below), and each has its own original. */
static int oxphp_hooked_sockop_close(php_stream *stream, int close_handle)
{
    /* Before delegating, so an early return inside the original handler cannot
     * skip either of them. */
    oxphp_request_fiber *owner = oxphp_claim_owner(stream);
    if (owner != NULL) {
        /* Every group of the chain that names it, not only the innermost: the owner
         * can be parked in an operation on another stream that a callback of this
         * one started, and the stream it is still inside is the one being freed.
         * The groups past the first are in the owner's frames; they are marked and
         * read back when the operation that took them ends.
         *
         * Only as far as the claim reaches: this finds the fiber that holds the
         * claim on the stream, and the claim has one holder. An operation of another
         * fiber on the same stream takes it over while this one is parked, and the
         * close then finds that fiber instead — a shared connection is protected
         * from a close under a fiber parked on it, not from every close. */
        bool parked_inside = owner->io_op.stream == stream;
        for (oxphp_io_op *op = &owner->io_op; op != NULL; op = op->outer) {
            if (op->stream == stream) op->stream_closed = true;
        }
        if (parked_inside) {
            /* Closing a descriptor drops it from the readiness instance silently,
             * so nothing else will ever release this fiber: without this it would
             * sit out its stream's timeout — a day, at mysqlnd's default — on a
             * connection that cannot answer. The owner is on this thread by
             * construction: the claim table is thread-local. */
            oxphp_fiber_wake_io(owner);
        }
    }
    /* Not woken: a waiting write sleeps on a timer of a few milliseconds and looks
     * at the mark first when it ends. Found through a list of its own because the
     * claim names the holder, not the fibers waiting for it. */
    oxphp_stream_waiters_mark_closed(stream);
    oxphp_claim_forget(stream);

    int (*orig)(php_stream *, int) = oxphp_orig_close_for(stream->ops);
    if (orig == NULL) {
        /* Unreachable: this handler only sits in tables the capture recorded an
         * original for. Returning "closed" without closing would leak the
         * descriptor, so say what happened instead of pretending. */
        oxphp_log_server("oxphp: no original close handler recorded for a socket stream ops "
                         "table; the connection is left open");
        return EOF;
    }
    return orig(stream, close_handle);
}

/* ─── Waits below the stream layer (category "net") ──────────
 *
 * The hooks above park a read at the ops-table level, before php_sockop_read()
 * would wait. Some waits never pass through a hook that can be reached: the
 * connect, an OpenSSL handshake, the record loops of a TLS stream, a write that
 * has to wait for room. They all end in one poll() call made from libphp, and
 * the bridge library, which defines poll(), hands that call to this function
 * when it is made from a fiber.
 *
 * What makes parking there safe is what makes it safe for a read: the stream the
 * wait is on has to be the parked fiber's alone while it waits, and has to be
 * known to the close hook, which is the only warning the fiber gets that the
 * memory under it is about to be freed. A poll() carries a descriptor, not a
 * stream, so the operations that can reach it on an exposed stream — the TLS read
 * and write, the TLS handshake, and the plain write — name their stream on the
 * fiber before they go in and the park reads it back. A connect has no such
 * stream to name: it runs on one nothing else can see yet. */

/* What a park answers to the bridge: see oxphp_net_park_result. A wait that ends
 * because its fiber was cancelled — or because the request is being unwound — also
 * ends the fiber's parking in libc-level waits for good: whatever runs next is
 * cleanup, and a cleanup that parks again would be handed the cancellation a
 * second time by a loop that has already been told. */
#define OXPHP_NET_INLINE_FDS 8

/* The wait itself, on a private copy of the caller's set. The wait rewrites the
 * set it is given — it mutes an entry nobody asked to hear about — and the
 * caller's array has to reach the real poll() untouched. The copy also asks for
 * errors and hangups by name, which turns the wait's select-style readiness into
 * poll()'s: there, a dead connection ends the wait rather than being ignored.
 * The arrays live in this frame, which outlives the suspension; past the inline
 * size they come from the request arena, which is what an unwound fiber is
 * cleaned up with anyway. Answers as oxphp_fiber_io_wait() does. */
static int oxphp_net_wait_copy(const struct pollfd *fds, unsigned long nfds, int timeout_ms)
{
    struct pollfd inline_fds[OXPHP_NET_INLINE_FDS];
    struct oxphp_io_owner inline_owners[OXPHP_NET_INLINE_FDS];
    struct pollfd *copy = inline_fds;
    struct oxphp_io_owner *owners = inline_owners;
    if (nfds > OXPHP_NET_INLINE_FDS) {
        copy = emalloc(sizeof(*copy) * nfds);
        owners = emalloc(sizeof(*owners) * nfds);
    }
    for (unsigned long i = 0; i < nfds; i++) {
        copy[i] = fds[i];
        copy[i].events |= POLLERR | POLLHUP;
        copy[i].revents = 0;
    }

    int rc = oxphp_fiber_io_wait(copy, owners, (uint32_t) nfds,
                                 timeout_ms < 0 ? -1 : (int64_t) timeout_ms * 1000000);

    if (copy != inline_fds) {
        efree(copy);
        efree(owners);
    }
    return rc;
}

static int oxphp_net_park(struct pollfd *fds, unsigned long nfds, int timeout_ms)
{
    oxphp_request_fiber *self = oxphp_current_fiber;

    /* A wait of the connect itself is one made from the frame the connect began in.
     * The connect calls out to userland — an error handler for the warning about a
     * name it cannot resolve, or about a bindto it cannot bind — and what runs
     * there is on a deeper frame, whatever it waits on: it is not the connect, even
     * though the connect's group is still the one on the fiber. */
    bool own_connect = self != NULL && self->io_op.in_connect
                       && EG(current_execute_data) == self->io_op.connect_frame;

    /* The connect has already been told it was cancelled; the address it goes on
     * to try is not waited for, natively or otherwise. */
    if (own_connect && self->io_op.connect_aborted) return OXPHP_NET_PARK_CANCELLED;

    if (self == NULL || self->net_park_off || self->net_park_hold != 0 || nfds == 0
        || nfds > OXPHP_MAX_WAIT_FDS) {
        return OXPHP_NET_PARK_DECLINED;
    }

    /* A wait that is neither the connect's own nor on the descriptor of the stream an
     * operation has named is not one the claim or the close hook can see — a session
     * of the FTP extension waiting on a descriptor of its own, for one, in a handler
     * the connect called. Another fiber could free what it is waiting on, or start a
     * command on it, and nothing would say so. Such a wait stays on the thread, where it was before the
     * category.
     *
     * Having a name is not enough, and the descriptor is why: the operation that
     * named the stream is running PHP's own code, which calls userland — an error
     * handler for a failed send, a notifier for the progress of a transfer — and
     * whatever waits there waits under that name. The operation's own waits are on
     * one descriptor, the named stream's, and nothing else is let through. */
    if (!own_connect) {
        const php_netstream_data_t *named_sock =
            (self->io_op.stream != NULL && !self->io_op.stream_closed)
                ? (const php_netstream_data_t *) self->io_op.stream->abstract
                : NULL;
        if (named_sock == NULL || nfds != 1 || fds[0].fd != named_sock->socket) {
            return OXPHP_NET_PARK_DECLINED;
        }
    }

    int rc = oxphp_net_wait_copy(fds, nfds, timeout_ms);

    /* First, as in the read hook and for the same reason: if the stream this
     * wait was on was closed in the meantime, the caller's frames are about to
     * read freed memory, and the one exit that avoids them is the fatal. */
    if (self->io_op.stream != NULL && self->io_op.stream_closed) {
        const php_stream *gone = self->io_op.stream;
        self->io_op.stream = NULL;
        self->io_op.stream_closed = false;
        /* The operation that raised it is skipped by the fatal and cannot lower it. */
        self->io_op.abort_on_cancel = false;
        oxphp_raise_stream_closed_while_parked(false, gone);
        /* not reached */
    }

    if (rc == OXPHP_FIBER_UNWIND || rc == -1) {
        self->net_park_off = true;
        if (self->io_op.in_connect) {
            self->io_op.connect_aborted = true;
            /* An unwind that runs outside any fiber — the teardown of the scheduler
             * — takes the connect's next wait past this function: the bridge hands
             * a poll() over only when a fiber is running. Said to it here, and
             * lowered where the connect ends. */
            if (oxphp_current_fiber == NULL) oxphp_bridge_net_set_abort(1);
        }
        /* An unwind has its exception already. A cancellation has none of its
         * own: one it finds pending is what the wait set aside, and PHP chains
         * the cancellation onto it, or keeps it alone if it is an exit(). */
        if (rc == -1) {
            oxphp_throw_exception("OxPHP\\Async\\AsyncException", "Async task cancelled", 0);
        }
        /* Returning from the wait is enough for a caller that gives up on the
         * first answer of zero — the connect, a plain write. An OpenSSL loop does
         * not: it reads the clock, and where its stream has a timeout it would
         * wait out the rest of it before looking at anything else. What stops it
         * is the connection failing, so that is done. The TLS session is not
         * usable after an interrupted exchange in any case. */
        if (self->io_op.abort_on_cancel && self->io_op.stream != NULL) {
            php_netstream_data_t *sock = (php_netstream_data_t *) self->io_op.stream->abstract;
            if (sock != NULL && sock->socket != -1) {
                shutdown(sock->socket, SHUT_RDWR);
            }
        }
        return OXPHP_NET_PARK_CANCELLED;
    }
    if (rc == -2) return OXPHP_NET_PARK_DEADLINE;
    if (rc == 0) return OXPHP_NET_PARK_DECLINED;
    return OXPHP_NET_PARK_WOKE;
}

/* The claim and the bookkeeping every operation that can park below the stream
 * layer starts with, and the undoing of it. `tls_loop` is what tells a cancelled
 * wait that the operation will not return on its own — see oxphp_net_park;
 * `may_wait` is the claim's — see oxphp_stream_claim. What
 * the fiber had in hand when the operation began comes back through `outer`, and
 * goes back with it when the operation ends: see oxphp_io_op_push. */
static oxphp_stream_claim_result oxphp_net_op_enter(oxphp_request_fiber *self,
                                                   php_stream *stream,
                                                   php_netstream_data_t *sock,
                                                   bool tls_loop, bool may_wait,
                                                   oxphp_io_op *outer)
{
    oxphp_stream_claim_result claim = oxphp_stream_claim(stream, sock, self, may_wait);
    if (claim == OXPHP_CLAIM_OK && self != NULL) {
        oxphp_io_op_push(self, stream, tls_loop, outer);
    }
    return claim;
}

static void oxphp_net_op_leave(oxphp_request_fiber *self, const oxphp_io_op *outer)
{
    if (self == NULL) return;
    oxphp_io_op_pop(self, outer);
}

/* The entry a wrapper below delegates through. Missing only if a wrapper were
 * reached through a table nothing recorded, which installing it rules out; said
 * once rather than pretended away, since the operation cannot then be completed. */
static const oxphp_patched_ops_entry *oxphp_net_entry(const php_stream *stream)
{
    const oxphp_patched_ops_entry *entry = oxphp_patched_ops_lookup(stream->ops);
    if (entry == NULL) {
        static atomic_flag warned = ATOMIC_FLAG_INIT;
        if (!atomic_flag_test_and_set(&warned)) {
            oxphp_log_server("oxphp: a socket stream reached a hooked operation through a table "
                             "with no recorded original; the operation fails");
        }
    }
    return entry;
}

/* TLS streams. Once crypto is active a stream's reads and writes belong to
 * OpenSSL's own loop, which waits in poll() and is out of reach of the plain
 * socket hooks. Before that they delegate to those hooks, and the claim taken
 * here is then the claim they would take themselves. */
static ssize_t oxphp_hooked_ssl_read(php_stream *stream, char *buf, size_t count)
{
    const oxphp_patched_ops_entry *entry = oxphp_net_entry(stream);
    if (entry == NULL || entry->orig_read == NULL) return -1;

    php_netstream_data_t *sock = (php_netstream_data_t *) stream->abstract;
    if (sock == NULL || sock->socket == -1) return entry->orig_read(stream, buf, count);

    oxphp_request_fiber *self = oxphp_current_fiber;
    oxphp_io_op outer = {0};
    switch (oxphp_net_op_enter(self, stream, sock, true, false, &outer)) {
    case OXPHP_CLAIM_BUSY:
        return 0;
    case OXPHP_CLAIM_REFUSED:
        sock->timeout_event = true;
        return -1;
    default:
        break;
    }
    ssize_t nr = entry->orig_read(stream, buf, count);
    oxphp_net_op_leave(self, &outer);
    return nr;
}

static ssize_t oxphp_hooked_ssl_write(php_stream *stream, const char *buf, size_t count)
{
    const oxphp_patched_ops_entry *entry = oxphp_net_entry(stream);
    if (entry == NULL || entry->orig_write == NULL) return -1;

    php_netstream_data_t *sock = (php_netstream_data_t *) stream->abstract;
    if (sock == NULL || sock->socket == -1) return entry->orig_write(stream, buf, count);

    oxphp_request_fiber *self = oxphp_current_fiber;
    oxphp_io_op outer = {0};
    switch (oxphp_net_op_enter(self, stream, sock, true, true, &outer)) {
    case OXPHP_CLAIM_BUSY:
        return 0;
    case OXPHP_CLAIM_REFUSED:
        sock->timeout_event = true;
        return -1;
    case OXPHP_CLAIM_THREW:
        return -1;
    default:
        break;
    }
    ssize_t nw = entry->orig_write(stream, buf, count);
    oxphp_net_op_leave(self, &outer);
    return nw;
}

/* The stream options that wait. Everything else goes straight to the original.
 *
 * Enabling crypto on a client stream runs the handshake, a loop of the same kind
 * as a TLS read and guarded the same way; a conflict fails the enable, as it
 * would fail on a connection that was not there. A connect on an ssl:// stream
 * runs the same handshake at its end, inside the one option call, so it is
 * guarded as the enable is.
 *
 * Accepting a connection waits in a poll() on a listening stream, which a
 * fiber could close from under a parked accept just as it could a connection, and
 * which several fibers may legitimately be calling at once: refusing the second
 * would turn a competing-accept loop into a busy one. What was true before the
 * category existed is kept instead — the call waits on the worker thread.
 *
 * Two entry points share the body, for the reason the read and write hooks are
 * not one: OpenSSL's option handler hands whatever it does not do itself to
 * php_stream_socket_ops, so the wrapper sitting in that table is reached with a
 * stream that carries OpenSSL's table. Finding the original by the stream's table
 * would send it straight back to OpenSSL's handler, which delegates again, and
 * the process would die of the recursion. The wrapper in php_stream_socket_ops
 * therefore always answers with that table's own original. */
static int oxphp_set_option_with(const oxphp_patched_ops_entry *entry, bool tcp_slot,
                                 php_stream *stream, int option, int value, void *ptrparam)
{
    if (entry == NULL || entry->orig_set_option == NULL) return PHP_STREAM_OPTION_RETURN_ERR;

    oxphp_request_fiber *self = oxphp_current_fiber;

    if (option == PHP_STREAM_OPTION_XPORT_API && ptrparam != NULL && self != NULL) {
        int op = ((php_stream_xport_param *) ptrparam)->op;

        if (op == STREAM_XPORT_OP_ACCEPT) {
            /* Held, not switched off: a fiber that is cancelled in here — an error
             * handler can suspend on a stream of its own while the accept is under
             * way — has had its parking turned off for good, and the end of this
             * call must not turn it back on. */
            self->net_park_hold++;
            int rv = entry->orig_set_option(stream, option, value, ptrparam);
            self->net_park_hold--;
            return rv;
        }

        php_netstream_data_t *sock = (php_netstream_data_t *) stream->abstract;
        if (op == STREAM_XPORT_OP_CONNECT || op == STREAM_XPORT_OP_CONNECT_ASYNC) {
            /* A persistent stream is entered in the persistent list under its key
             * before it is connected, and until the connect returns it has no
             * descriptor. Another fiber asking for the same key in the meantime finds
             * it there, reads "no descriptor" as a dead connection and closes it —
             * under the fiber that is still connecting it. The wait that would let
             * that happen is the one thing that can be left out: a persistent connect
             * keeps the thread, as it did before the category existed. A stream
             * that is not persistent is reachable from nowhere else while it
             * connects. */
            bool hold = stream->is_persistent;
            if (hold) self->net_park_hold++;

            /* The stream is this fiber's own and nothing else can see it yet, so the
             * claim cannot be refused; what the bracket is for is naming the stream
             * while the handshake at the end of an ssl:// connect waits. */
            bool tls = !tcp_slot && sock != NULL && oxphp_ops_is_openssl(stream->ops);
            oxphp_io_op outer = {0};
            oxphp_stream_claim_result claim = OXPHP_CLAIM_BUSY;
            if (tls) claim = oxphp_net_op_enter(self, stream, sock, true, false, &outer);

            /* The TCP connect proper is the slot-0 wrapper's part of it: for an
             * ssl:// stream the handshake that follows is not inside this window.
             * What the fiber had of its own comes back at the end, not "no connect
             * going on": the engine reports a bindto it cannot bind as a warning in
             * the middle of its address loop, and an error handler that connects
             * somewhere itself would otherwise end the outer connect's window, and
             * the next address of that connect would be waited for on the thread. */
            bool outer_in_connect = self->io_op.in_connect;
            bool outer_aborted = self->io_op.connect_aborted;
            const zend_execute_data *outer_frame = self->io_op.connect_frame;
            if (tcp_slot) {
                self->io_op.in_connect = true;
                self->io_op.connect_aborted = false;
                self->io_op.connect_frame = EG(current_execute_data);
            }
            int rv = entry->orig_set_option(stream, option, value, ptrparam);
            if (tcp_slot) {
                self->io_op.in_connect = outer_in_connect;
                self->io_op.connect_aborted = outer_aborted;
                self->io_op.connect_frame = outer_frame;
                /* The end of the outermost connect is the end of what the flag was
                 * raised for: a connect that an error handler made inside another
                 * one ends while the outer one still has addresses to try. */
                if (!outer_in_connect) oxphp_bridge_net_set_abort(0);
            }

            if (claim == OXPHP_CLAIM_OK) oxphp_net_op_leave(self, &outer);
            /* Only the hold raised above is lowered. The connect's own waits do not
             * park while it is up, but a suspension that is not one of them can still
             * happen in here — the engine reports an unresolvable name as a warning
             * before it ever connects, and an error handler that writes its log to
             * Redis parks — and one that takes a cancellation raises `net_park_off`
             * for good, which is a different field for exactly this reason: with it
             * down, the cleanup that runs next would park again and be handed a
             * cancellation that was already delivered. */
            if (hold) self->net_park_hold--;
            return rv;
        }
    }

    if (option == PHP_STREAM_OPTION_CHECK_LIVENESS) {
        php_netstream_data_t *sock = (php_netstream_data_t *) stream->abstract;
        if (sock != NULL && sock->socket != -1) {
            /* Asked while another fiber is parked on the connection waiting for its
             * reply — by feof(), or by a persistent connect that finds the stream by
             * its key. The check looks at the descriptor, and on a TLS stream peeks
             * into the session: a record it reads is gone from the descriptor, so
             * the parked fiber is never told it arrived, and the session is being
             * used from two frames at once. Answered without touching anything: as
             * far as anyone can tell without reading, a connection in the middle of
             * an exchange is alive. */
            oxphp_request_fiber *holder = oxphp_claim_owner(stream);
            if (holder != NULL && holder != self && oxphp_owner_awaits_fd(holder, sock->socket)) {
                return PHP_STREAM_OPTION_RETURN_OK;
            }

            /* Otherwise the check goes ahead, named and claimed like the other
             * operations that can reach a wait. The engine asks for no wait at all —
             * feof() and the persistent lookup pass a zero timeout — so what it does
             * on a TLS stream is a peek and not a suspension; a caller that asks for
             * more would wait in poll(), which is what the name is for. The handler
             * for the plain table is not a TLS loop, whatever table the stream
             * carries: that is the other entry point's. */
            oxphp_io_op outer = {0};
            if (oxphp_net_op_enter(self, stream, sock,
                                   !tcp_slot && oxphp_ops_is_openssl(stream->ops), false,
                                   &outer)
                == OXPHP_CLAIM_OK) {
                int rv = entry->orig_set_option(stream, option, value, ptrparam);
                oxphp_net_op_leave(self, &outer);
                return rv;
            }
            return PHP_STREAM_OPTION_RETURN_OK;
        }
    }

    if (option == PHP_STREAM_OPTION_CRYPTO_API && ptrparam != NULL) {
        php_stream_xport_crypto_param *cparam = (php_stream_xport_crypto_param *) ptrparam;
        php_netstream_data_t *sock = (php_netstream_data_t *) stream->abstract;
        if (cparam->op == STREAM_XPORT_CRYPTO_OP_ENABLE && cparam->inputs.activate
            && sock != NULL && sock->socket != -1) {
            oxphp_io_op outer = {0};
            switch (oxphp_net_op_enter(self, stream, sock, true, false, &outer)) {
            case OXPHP_CLAIM_BUSY:
            case OXPHP_CLAIM_REFUSED:
                cparam->outputs.returncode = -1;
                return PHP_STREAM_OPTION_RETURN_OK;
            default:
                break;
            }
            int rv = entry->orig_set_option(stream, option, value, ptrparam);
            oxphp_net_op_leave(self, &outer);
            return rv;
        }
    }

    return entry->orig_set_option(stream, option, value, ptrparam);
}

/* For every table but PHP's own: the original is the one recorded for the table
 * the stream carries. */
static int oxphp_hooked_sockop_set_option(php_stream *stream, int option, int value,
                                          void *ptrparam)
{
    return oxphp_set_option_with(oxphp_net_entry(stream), false, stream, option, value,
                                 ptrparam);
}

/* For php_stream_socket_ops, whose original is found by the table and not by the
 * stream in hand — see above. */
static int oxphp_hooked_tcp_set_option(php_stream *stream, int option, int value,
                                       void *ptrparam)
{
    return oxphp_set_option_with(oxphp_patched_ops_lookup(&php_stream_socket_ops), true, stream,
                                 option, value, ptrparam);
}

/* Read a mapping's current protection out of /proc/self/maps. The table is
 * const and normally lands in .data.rel.ro, which the loader maps read-only
 * once relocations are done — but a build without RELRO can leave it on a page
 * it shares with writable data, and blindly restoring PROT_READ there would
 * take write access away from unrelated globals and fault far from the cause.
 * Returns -1 when the mapping cannot be determined. */
static int oxphp_page_protection(uintptr_t addr)
{
    FILE *maps = fopen("/proc/self/maps", "r");
    if (maps == NULL) return -1;

    char line[512];
    int prot = -1;
    while (fgets(line, sizeof(line), maps) != NULL) {
        unsigned long start, end;
        char perms[5];
        if (sscanf(line, "%lx-%lx %4s", &start, &end, perms) != 3) continue;
        if (addr < (uintptr_t) start || addr >= (uintptr_t) end) continue;

        prot = 0;
        if (perms[0] == 'r') prot |= PROT_READ;
        if (perms[1] == 'w') prot |= PROT_WRITE;
        if (perms[2] == 'x') prot |= PROT_EXEC;
        break;
    }
    fclose(maps);

    return prot;
}

static bool oxphp_ops_protect(const php_stream_ops *table, int prot)
{
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) return false;

    uintptr_t addr = (uintptr_t) table;
    uintptr_t start = addr & ~((uintptr_t) page_size - 1);
    size_t len = (addr + sizeof(php_stream_ops)) - start;

    return mprotect((void *) start, len, prot) == 0;
}

/* Restore the protection a table's page was found with. If it could not be read,
 * leave the page writable rather than guess: the patch itself has already
 * succeeded and nothing about correctness depends on the page being read-only
 * again. Both outcomes are logged — a page of function pointers staying writable
 * weakens RELRO, which an operator should learn from the log and not from a
 * memory dump. */
static void oxphp_ops_reprotect(const php_stream_ops *table, int prot)
{
    if (prot < 0) {
        oxphp_log_server("oxphp: could not read the original memory protection of a stream "
                         "ops table (/proc/self/maps unavailable); the page stays writable "
                    "after installing the socket hooks");
    } else if (!oxphp_ops_protect(table, prot)) {
        oxphp_log_server("oxphp: could not restore memory protection on a stream ops "
                         "table after installing the socket hooks; the page stays writable");
    }
}

/* Install the close hook wherever the streams being read actually carry it.
 *
 * PHP's own php_stream_socket_ops is patched at startup, but with ext/openssl
 * loaded — and it always is — the tcp transport belongs to openssl, and a plain
 * tcp:// stream carries openssl's table instead. That table delegates read and
 * write back into php_stream_socket_ops, which is why the read hook is reached at
 * all, but its close does not delegate: it frees the socket itself. So a hook that
 * only sits in PHP's table never learns that any real connection was closed.
 *
 * Openssl's table is `static const` in its own object, so it cannot be named at
 * startup. It can be seen, though, from inside the read and write hooks, where
 * `stream->ops` is whatever the stream really carries — and that is where it is
 * captured, once per table, and patched the same way PHP's own was.
 *
 * The array is fixed and tiny because the set is: PHP's table, and one per
 * transport implementation that delegates into it. */
#define OXPHP_MAX_PATCHED_OPS 8

static oxphp_patched_ops_entry oxphp_patched_ops[OXPHP_MAX_PATCHED_OPS];

/* Written under the mutex, read without one. A reader either sees a table this
 * has not reached yet — the close is then the original, and a parked fiber goes
 * unmarked exactly as it did before any of this existed — or one it has, in which
 * case the entry it needs was published before the slot that leads to it. */
static _Atomic(uint32_t) oxphp_patched_ops_count = 0;
static pthread_mutex_t oxphp_patch_lock = PTHREAD_MUTEX_INITIALIZER;

/* Raised once the array is full, and never lowered: a transport that did not fit
 * will not fit later either. Read on the hot path so those streams stop asking. */
static atomic_bool oxphp_patch_ops_full = false;

/* Look `table` up in the part of the registry the caller has already acquired.
 * The count is passed in rather than read here because that read is what makes
 * the entries below it safe to look at at all: a capture fills its entry before
 * releasing the count, so whoever acquired the count sees a finished entry.
 * Entries at or above it may still be under construction and are not touched. */
static int oxphp_patched_ops_find(const php_stream_ops *table, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (oxphp_patched_ops[i].table == table) return (int) i;
    }
    return -1;
}

static const oxphp_patched_ops_entry *oxphp_patched_ops_lookup(const php_stream_ops *table)
{
    uint32_t n = atomic_load_explicit(&oxphp_patched_ops_count, memory_order_acquire);
    int found = oxphp_patched_ops_find(table, n);
    if (found >= 0) return &oxphp_patched_ops[found];

    /* Nothing yet — which can mean a table nothing ever patched, or one being
     * patched on another thread at this instant: the slot that routes calls here
     * is written inside the lock, so a call arriving between that write and the
     * count that publishes it would find nothing and have to answer without
     * knowing how to delegate. Taking the lock settles which of the two it is,
     * and only ever on this path. An entry is complete once found and never
     * written again until shutdown, so the pointer outlives the lock. */
    pthread_mutex_lock(&oxphp_patch_lock);
    n = atomic_load_explicit(&oxphp_patched_ops_count, memory_order_relaxed);
    found = oxphp_patched_ops_find(table, n);
    const oxphp_patched_ops_entry *entry = found >= 0 ? &oxphp_patched_ops[found] : NULL;
    pthread_mutex_unlock(&oxphp_patch_lock);

    return entry;
}

static int (*oxphp_orig_close_for(const php_stream_ops *table))(php_stream *, int)
{
    const oxphp_patched_ops_entry *entry = oxphp_patched_ops_lookup(table);
    return entry != NULL ? entry->orig_close : NULL;
}

/* Under "net", the tables that carry a socket stream get more than a close hook.
 *
 * PHP's own transports — udp, unix, udg, and the generic table behind
 * stream_socket_pair() — share php_sockop_read() and php_sockop_write() with the
 * tcp table, so the read and write hooks written for it fit as they are.
 * socket_export_stream() hands out streams of these same tables: a TCP socket
 * becomes a tcp:// stream, a UDP, unix or datagram unix socket the stream of that
 * transport, and a socket of any other kind the generic one.
 * OpenSSL's table is recognised by its label and gets wrappers of its own, because
 * its read and write are the TLS loops. Both get the set_option wrapper, which
 * guards the options that wait.
 *
 * Any other table is not shaped like either, so its read and write are left alone;
 * it gets the close hook, which every table gets, and the set_option wrapper too,
 * which hands every option it does not guard to the table's own handler. */
static bool oxphp_ops_is_openssl(const php_stream_ops *table)
{
    return table->label != NULL && strcmp(table->label, "tcp_socket/ssl") == 0;
}

static void oxphp_net_patch_table(php_stream_ops *table, oxphp_patched_ops_entry *entry)
{
    if (table->read == oxphp_orig_sockop_read && table->write == oxphp_orig_sockop_write) {
        entry->orig_read = table->read;
        entry->orig_write = table->write;
        table->read = oxphp_hooked_sockop_read;
        table->write = oxphp_hooked_sockop_write;
    } else if (oxphp_ops_is_openssl(table)) {
        entry->orig_read = table->read;
        entry->orig_write = table->write;
        table->read = oxphp_hooked_ssl_read;
        table->write = oxphp_hooked_ssl_write;
    }
    if (table->set_option != NULL) {
        entry->orig_set_option = table->set_option;
        table->set_option = oxphp_hooked_sockop_set_option;
    }
}

/* Take over `table`'s close slot. Idempotent, and safe to call from any worker
 * thread: the table is shared by every one of them, so the whole read-modify-write
 * runs under the mutex and the count — the only thing a reader consults without
 * it — is published last. */
static void oxphp_capture_ops(const php_stream_ops *table)
{
    php_stream_ops *writable = (php_stream_ops *) (uintptr_t) table;

    pthread_mutex_lock(&oxphp_patch_lock);

    uint32_t n = atomic_load_explicit(&oxphp_patched_ops_count, memory_order_relaxed);
    if (oxphp_patched_ops_find(writable, n) >= 0) {
        pthread_mutex_unlock(&oxphp_patch_lock); /* another thread was first */
        return;
    }

    /* Both failures below are said once for the life of the process, from under
     * the lock: they are reached at most once each, and a log line on a path
     * taken once is not worth a second pair of flags outside it. */
    if (n == OXPHP_MAX_PATCHED_OPS) {
        atomic_store_explicit(&oxphp_patch_ops_full, true, memory_order_relaxed);
        static atomic_flag warned_full = ATOMIC_FLAG_INIT;
        if (!atomic_flag_test_and_set(&warned_full)) {
            oxphp_log_server("oxphp: more socket transports are in use than the close hook has "
                             "room for; on the streams of the transport that did not fit, a "
                             "connection closed while another request is parked reading it frees "
                             "memory that request goes on to use");
        }
    } else {
        int prot = oxphp_page_protection((uintptr_t) writable);
        if (oxphp_ops_protect(writable, PROT_READ | PROT_WRITE)) {
            oxphp_patched_ops[n].table = writable;
            oxphp_patched_ops[n].orig_close = writable->close;
            oxphp_patched_ops[n].prot = prot;
            /* The entry is complete before anything can be routed to it, and the
             * slot is published before the count that makes it visible. */
            writable->close = oxphp_hooked_sockop_close;
            if (oxphp_net_installed) oxphp_net_patch_table(writable, &oxphp_patched_ops[n]);
            atomic_store_explicit(&oxphp_patched_ops_count, n + 1, memory_order_release);

            oxphp_ops_reprotect(writable, prot);
        } else {
            static atomic_flag warned_ro = ATOMIC_FLAG_INIT;
            if (!atomic_flag_test_and_set(&warned_ro)) {
                oxphp_log_server("oxphp: a socket transport's stream ops table could not be made "
                                 "writable; on its streams, a connection closed while another "
                                 "request is parked reading it frees memory that request goes on "
                                 "to use");
            }
        }
    }

    pthread_mutex_unlock(&oxphp_patch_lock);
}

/* Called from the read and write hooks for a stream whose table has not been
 * seen. Split from the capture so the hot path is a load and a walk of the
 * registry, which holds OXPHP_MAX_PATCHED_OPS entries at most, with no lock on it.
 *
 * "Has been seen" is asked of the registry rather than of the table's own close
 * slot, which would be the shorter question: that slot is written on whichever
 * thread captures the table, and reading it here without synchronisation is a
 * data race by the letter of the standard even where no machine reorders an
 * aligned pointer. The registry answers the same question through the count,
 * which is published for exactly this.
 *
 * Once the registry is full it stays full, and the streams of whatever transport
 * did not fit would otherwise take the process-wide patch lock on every read and
 * write for the life of the process — turning a capacity that was exceeded into
 * a point every worker thread queues at. */
static void oxphp_note_stream_ops(php_stream *stream)
{
    uint32_t n = atomic_load_explicit(&oxphp_patched_ops_count, memory_order_acquire);
    if (oxphp_patched_ops_find(stream->ops, n) >= 0) return;
    if (atomic_load_explicit(&oxphp_patch_ops_full, memory_order_relaxed)) return;
    oxphp_capture_ops(stream->ops);
}

static bool oxphp_hook_socket_ops(bool net)
{
    php_stream_ops *ops = (php_stream_ops *) (uintptr_t) &php_stream_socket_ops;

    int prot = oxphp_page_protection((uintptr_t) ops);
    if (!oxphp_ops_protect(ops, PROT_READ | PROT_WRITE)) {
        return false;
    }
    oxphp_orig_sockop_read = ops->read;
    ops->read = oxphp_hooked_sockop_read;
    oxphp_orig_sockop_write = ops->write;
    ops->write = oxphp_hooked_sockop_write;

    /* Through the same table as every later capture, so close has one route out
     * whichever table the call arrived on. Startup is single-threaded, but the
     * count is still published with a release store: the worker threads that read
     * it are started afterwards and only ever see it through this. */
    oxphp_patched_ops[0].table = ops;
    oxphp_patched_ops[0].orig_close = ops->close;
    oxphp_patched_ops[0].orig_read = oxphp_orig_sockop_read;
    oxphp_patched_ops[0].orig_write = oxphp_orig_sockop_write;
    oxphp_patched_ops[0].prot = prot;
    ops->close = oxphp_hooked_sockop_close;
    if (net && ops->set_option != NULL) {
        oxphp_patched_ops[0].orig_set_option = ops->set_option;
        ops->set_option = oxphp_hooked_tcp_set_option;
    }
    atomic_store_explicit(&oxphp_patched_ops_count, 1, memory_order_release);

    oxphp_ops_reprotect(ops, prot);
    return true;
}

static void oxphp_restore_socket_ops(void)
{
    if (oxphp_orig_sockop_read == NULL) return;

    /* Every table this took a slot from, PHP's own included — and PHP's own is in
     * there like any other, so every slot goes back inside the same visit rather
     * than through a second round of mprotect over the same page. Module shutdown
     * runs before any extension is unloaded, so the pages captured from other
     * extensions are still mapped here.
     *
     * Under the same lock the capture holds, because emptying the registry is the
     * one write to it that is not a capture, and the close hook consults it under
     * that lock when its own lock-free scan comes up empty. */
    pthread_mutex_lock(&oxphp_patch_lock);
    uint32_t n = atomic_load_explicit(&oxphp_patched_ops_count, memory_order_relaxed);
    for (uint32_t i = 0; i < n; i++) {
        php_stream_ops *table = oxphp_patched_ops[i].table;
        if (oxphp_ops_protect(table, PROT_READ | PROT_WRITE)) {
            table->close = oxphp_patched_ops[i].orig_close;
            if (oxphp_patched_ops[i].orig_read != NULL) {
                table->read = oxphp_patched_ops[i].orig_read;
            }
            if (oxphp_patched_ops[i].orig_write != NULL) {
                table->write = oxphp_patched_ops[i].orig_write;
            }
            if (oxphp_patched_ops[i].orig_set_option != NULL) {
                table->set_option = oxphp_patched_ops[i].orig_set_option;
            }
            if (oxphp_patched_ops[i].prot >= 0) {
                oxphp_ops_protect(table, oxphp_patched_ops[i].prot);
            }
        }
        memset(&oxphp_patched_ops[i], 0, sizeof(oxphp_patched_ops[i]));
        oxphp_patched_ops[i].prot = -1;
    }
    atomic_store_explicit(&oxphp_patched_ops_count, 0, memory_order_release);
    pthread_mutex_unlock(&oxphp_patch_lock);

    oxphp_orig_sockop_read = NULL;
    oxphp_orig_sockop_write = NULL;
}

/* The tables that carry socket streams are private to PHP: nothing exports the
 * generic one or the udp/unix/udg ones, and OpenSSL's is static in its own
 * object. Waiting for a stream to show one through a read is not an option for
 * the "net" category, because a fiber parks inside the TLS and connect waits
 * before any hook of ours has seen the stream. So each transport is asked for a
 * stream once — the factories only allocate, nothing is connected — and the
 * table it carries is taken over, together with the generic one behind
 * stream_socket_pair(), which socket_export_stream() also falls back to.
 *
 * Needs a request (a stream is a resource), so it runs from the first request
 * any worker starts, and pthread_once holds every other worker back until it is
 * done: no fiber runs userland code against a table that is half patched. */
static pthread_once_t oxphp_net_probe_once = PTHREAD_ONCE_INIT;

static void oxphp_net_capture_tables(void)
{
    static const char *const transports[] = { "tcp", "udp", "unix", "udg", "ssl" };
    HashTable *registered = php_stream_xport_get_hash();

    for (size_t i = 0; i < sizeof(transports) / sizeof(transports[0]); i++) {
        size_t len = strlen(transports[i]);
        php_stream_transport_factory factory = zend_hash_str_find_ptr(registered, transports[i], len);
        if (factory == NULL) continue;

        struct timeval timeout = { 0, 0 };
        php_stream *stream = factory(transports[i], len, NULL, 0, NULL, 0, 0, &timeout, NULL STREAMS_CC);
        if (stream == NULL) continue;
        oxphp_capture_ops(stream->ops);
        php_stream_free(stream, PHP_STREAM_FREE_CLOSE);
    }

    php_stream *generic = php_stream_sock_open_from_socket(-1, NULL);
    if (generic != NULL) {
        oxphp_capture_ops(generic->ops);
        php_stream_free(generic, PHP_STREAM_FREE_CLOSE);
    }
}

/* ─── Claiming a database connection (category "streams") ────
 *
 * The socket claim above keeps the bytes on the wire in order, and for a client
 * that simply writes and reads — phpredis, the HTTP stream wrappers — that is the
 * whole problem. mysqlnd is different: it tracks its own connection state, and
 * from the moment a query is sent until its result has been read a second command
 * is refused from that state (`Commands out of sync`, which pdo_mysql rewords as
 * "unbuffered queries are active") before any I/O. No guard on the stream ops is
 * reached there, so the claim has to be taken one level up, where the connection
 * is named by the client's own object.
 *
 * The hooked calls are the ones that can put a command on the wire: they claim
 * the connection for the running fiber, and a fiber that finds it claimed waits,
 * exactly as the socket hooks do, until the holder's request ends. Which calls
 * those are, and which are deliberately left out, is set out at the table below.
 * One case has no hooked call in front of it either way — a statement object kept
 * across requests — and behaves as it does with no claim at all. Worth being plain
 * about what that costs, because it is more than the call: such a call reaching
 * the socket while any fiber is parked on the connection is refused there, and
 * mysqlnd reads a refusal as the server having gone — the write that sends the
 * command and the read that fetches the next row alike — so what is lost is the
 * connection.
 *
 * What happens when the holder has not released within the bound below depends on
 * what the client does with a command it should not have sent, and is set out at
 * oxphp_db_take(). A PDO or mysqli call goes to the original handler, as it would
 * without this hook, unless the connection has a transaction open that is not
 * the caller's own, or (MySQL) runs with autocommit off or is partway through a
 * query; then it is refused with the client's own exception class, PDOException
 * or mysqli_sql_exception. Such a call, while it runs, and a transaction it
 * begins, which is its own, hold the connection against every other fiber, the
 * holder included, the way a claim does. A phpredis call is
 * always refused, with a RedisException — the class phpredis itself raises when a
 * connection cannot carry a command. */

/* How a wait for claimed keys ended. */
typedef enum {
    OXPHP_CLAIM_WAIT_FREE,          /* no other fiber holds any of the keys */
    OXPHP_CLAIM_WAIT_CANCELLED,     /* the task was cancelled; nothing thrown yet */
    OXPHP_CLAIM_WAIT_UNWOUND,       /* the fiber is being unwound; its exception is pending */
    OXPHP_CLAIM_WAIT_UNSUSPENDABLE, /* this context cannot be suspended */
    OXPHP_CLAIM_WAIT_DEADLOCK,      /* the holder waits in session_start() for this fiber */
    OXPHP_CLAIM_WAIT_BUDGET,        /* the holder kept a key past oxphp_claim_budget_ns() */
} oxphp_claim_wait_end;

/* Wait, without holding any of them, until no fiber but `self` holds any of
 * `keys` or has a transaction of its own recorded on one (oxphp_claim_blocker()),
 * for at most `budget_ns` (oxphp_claim_budget_ns() or what the call has
 * left of it, read by the caller so that what it reports is what was waited for).
 * `*held` is written only with a key a poll found held, so on DEADLOCK and BUDGET
 * it is the key that was still held, and it is left as it was when no poll found
 * one. `on_held`, when given, runs on each poll that finds a key held. Takes
 * nothing: the caller acquires, on FREE.
 *
 * The keys are only ever hashed, never dereferenced, so unlike the socket wait
 * this one cannot be left holding freed memory: an object destroyed while a fiber
 * waits for it makes the wait pointless, not unsafe, and the bound ends it. */
static oxphp_claim_wait_end oxphp_claim_await(void *const *keys, size_t nkeys,
                                              oxphp_request_fiber *self, int64_t budget_ns,
                                              void **held, void (*on_held)(void *ctx),
                                              void *ctx)
{
    struct timespec started;
    clock_gettime(CLOCK_MONOTONIC, &started);

    uint64_t step_us = OXPHP_STREAM_CLAIM_POLL_US;
    for (;;) {
        int rc = oxphp_fiber_sleep_us(step_us);
        /* Cannot park here (see oxphp_in_oxphp_fiber()). Blocking the thread
         * would deadlock against the holder, which needs it. */
        if (rc == 0) return OXPHP_CLAIM_WAIT_UNSUSPENDABLE;
        if (rc == OXPHP_FIBER_UNWIND) return OXPHP_CLAIM_WAIT_UNWOUND;
        if (rc < 0) return OXPHP_CLAIM_WAIT_CANCELLED;

        oxphp_request_fiber *owner = NULL;
        for (size_t i = 0; i < nkeys && owner == NULL; i++) {
            oxphp_request_fiber *o = oxphp_claim_blocker(keys[i], self);
            if (o != NULL) {
                owner = o;
                *held = keys[i];
            }
        }
        if (owner == NULL) return OXPHP_CLAIM_WAIT_FREE;
        if (on_held != NULL) on_held(ctx);

        /* A wait neither side can end: the fiber this one waits for is waiting in
         * session_start() for the session this one has open. Given up now rather
         * than when the bound runs out, with the same outcome. */
        if (oxphp_session_slot_waits_for(owner, self)) return OXPHP_CLAIM_WAIT_DEADLOCK;

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t spent_ns = (int64_t)(now.tv_sec - started.tv_sec) * 1000000000
                           + (int64_t)(now.tv_nsec - started.tv_nsec);
        if (spent_ns >= budget_ns) return OXPHP_CLAIM_WAIT_BUDGET;

        step_us *= 2;
        if (step_us > OXPHP_STREAM_CLAIM_POLL_MAX_US) {
            step_us = OXPHP_STREAM_CLAIM_POLL_MAX_US;
        }
    }
}

/* Wait for the fiber holding this connection to give it up, for a transaction
 * another fiber has recorded on it to end, and for a call another fiber runs on it
 * without the claim to return.
 *
 * OK      — all of that happened, and the caller may take it.
 * REFUSED — one never did, or this context cannot be suspended at all. What
 *           the caller does with that depends on what running
 *           unguarded costs for the client in question, but it must NOT record
 *           a claim either way: the connection still belongs to a fiber that is
 *           mid-exchange on it, and overwriting that would erase the real
 *           holder's protection along with its release.
 * THREW   — cancelled, with an exception pending; the caller returns.
 *
 * `since`, when given, is when the call began waiting for the connections it named
 * before this one: the bound is the call's, not each wait's. */
static oxphp_stream_claim_result oxphp_db_await_owner(void *key, oxphp_request_fiber *self,
                                                      const struct timespec *since)
{
    int64_t budget_ns = oxphp_claim_budget_ns();
    int64_t left_ns = budget_ns;
    if (since != NULL) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        left_ns -= (int64_t)(now.tv_sec - since->tv_sec) * 1000000000
                   + (int64_t)(now.tv_nsec - since->tv_nsec);
    }
    void *held = key;
    switch (oxphp_claim_await(&key, 1, self, left_ns, &held, NULL, NULL)) {
    case OXPHP_CLAIM_WAIT_FREE:
        return OXPHP_CLAIM_OK;
    case OXPHP_CLAIM_WAIT_CANCELLED:
    case OXPHP_CLAIM_WAIT_UNWOUND:
        oxphp_throw_exception("OxPHP\\Async\\AsyncException",
                              "Async task cancelled", 0);
        return OXPHP_CLAIM_THREW;
    case OXPHP_CLAIM_WAIT_UNSUSPENDABLE: {
        static __thread int64_t last_ns = 0;
        if (oxphp_contended_log_ready(&last_ns)) {
            char msg[768];
            snprintf(msg, sizeof(msg),
                     "oxphp: database call on connection %p, which another fiber holds, has "
                     "a transaction of its own open on, or has a call running on without "
                     "holding it, did not wait for that fiber because this context cannot be "
                     "suspended cooperatively (a userland fiber runs here, or switching or "
                     "parking is blocked here). A phpredis call is refused, and so is a PDO "
                     "or mysqli call on a connection with a transaction open that the caller "
                     "did not begin, with autocommit off, or partway through a query unless "
                     "it is a close, and a mysqli close or connect that would free what that "
                     "fiber is still using; any other is handed to the client without "
                     "waiting (logged at most once a second on this thread)", key);
            oxphp_log_server(msg);
        }
        return OXPHP_CLAIM_REFUSED;
    }
    case OXPHP_CLAIM_WAIT_DEADLOCK: {
        static __thread int64_t last_ns = 0;
        if (oxphp_contended_log_ready(&last_ns)) {
            char msg[640];
            snprintf(msg, sizeof(msg),
                     "oxphp: gave up waiting for connection %p at once because the fiber "
                     "holding it, with a transaction of its own open on it, or with a call "
                     "running on it without holding it, is itself waiting in session_start() "
                     "for the session this request has open, so neither could go on. One connection is shared between "
                     "concurrent fibers (logged at most once a second on this thread)", key);
            oxphp_log_server(msg);
        }
        return OXPHP_CLAIM_REFUSED;
    }
    case OXPHP_CLAIM_WAIT_BUDGET:
    default: {
        static __thread int64_t last_ns = 0;
        if (oxphp_contended_log_ready(&last_ns)) {
            char msg[640];
            snprintf(msg, sizeof(msg),
                     "oxphp: gave up waiting for connection %p after %lld s because the "
                     "fiber holding it, with a transaction of its own open on it, or with a "
                     "call running on it without holding it, did not let it go in time. One connection is shared between concurrent "
                     "fibers and one of them kept it for longer than this call's own "
                     "deadline (logged at most once a second on this thread)",
                     key, (long long) (budget_ns / 1000000000));
            oxphp_log_server(msg);
        }
        return OXPHP_CLAIM_REFUSED;
    }
    }
}

/* What a claim on a database connection is keyed by.
 *
 * For PDO it is the driver's own connection handle, not the PHP object: with
 * PDO::ATTR_PERSISTENT one pdo_dbh_t — and so one connection — is shared by
 * every object built from the same DSN, and two objects would otherwise be two
 * keys that never collide on the one connection they both use.
 *
 * For mysqli the object IS the connection: it pools by handing a free connection
 * to one object at a time rather than one connection to two live objects. So does
 * phpredis with connection pooling on (the default). With it off, a phpredis that
 * keeps persistent connections in a ZTS build hands every object opened with the
 * same arguments the one stream it registered for them, and its claims are keyed
 * by that stream instead: see oxphp_redis_conn_key(). */
#ifdef OXPHP_HAVE_PDO_HEADERS
/* For each PDO object on a pooled handle we guard, the request or task that last
 * had a use for it: the one that built it, then each one that makes a claimed
 * call through it. Read once, when the object is destroyed, to tell whether that
 * destruction is the business of whoever holds the connection — see
 * oxphp_pdo_free_obj. Per thread, like the objects; keyed by the object, whose
 * entry its own destruction removes. */
static __thread HashTable *oxphp_pdo_users = NULL;

/* An entry in that table: the last user, and the handle the object is on. The
 * handle is only ever compared, never followed. `reach` is the last request or
 * task to make a call through the object without the connection, past its wait
 * for the holder: it can go on through the object with a transaction of its own,
 * so it counts when another of its objects is dropped
 * (oxphp_pdo_owner_keeps_another()), but the object stays the user's. */
typedef struct {
    oxphp_pdo_teardown user;
    oxphp_pdo_teardown reach;
    const pdo_dbh_t *dbh;
} oxphp_pdo_user;

static void oxphp_pdo_user_dtor(zval *zv)
{
    pefree(Z_PTR_P(zv), 1);
}

static void oxphp_pdo_user_set(zend_object *obj, const oxphp_request_fiber *fiber, bool add)
{
    if (oxphp_pdo_users == NULL) {
        if (!add) return;
        oxphp_pdo_users = pemalloc(sizeof(HashTable), 1);
        zend_hash_init(oxphp_pdo_users, 8, NULL, oxphp_pdo_user_dtor, 1);
    }

    zend_ulong key = (zend_ulong) (uintptr_t) obj;
    oxphp_pdo_user *entry = zend_hash_index_find_ptr(oxphp_pdo_users, key);
    if (entry == NULL) {
        if (!add) return;
        entry = pecalloc(1, sizeof(*entry), 1);
        zend_hash_index_add_new_ptr(oxphp_pdo_users, key, entry);
    }
    if (add) entry->dbh = php_pdo_dbh_fetch_inner(obj);
    entry->user.fiber = fiber;
    entry->user.fiber_id = fiber != NULL ? fiber->fiber_id : 0;
    entry->user.set = true;
}

static void oxphp_pdo_reach_set(zend_object *obj, const oxphp_request_fiber *fiber)
{
    if (oxphp_pdo_users == NULL) return;
    oxphp_pdo_user *entry = zend_hash_index_find_ptr(oxphp_pdo_users,
                                                     (zend_ulong) (uintptr_t) obj);
    if (entry == NULL) return;
    entry->reach.fiber = fiber;
    entry->reach.fiber_id = fiber->fiber_id;
    entry->reach.set = true;
}

/* Hand back and forget the entry for an object being destroyed. The table goes
 * with its last entry: a worker thread comes and goes under dynamic scaling, and
 * one left behind would be lost with it. */
static oxphp_pdo_teardown oxphp_pdo_user_take(zend_object *obj)
{
    oxphp_pdo_teardown found = { 0 };
    if (oxphp_pdo_users == NULL) return found;

    zend_ulong key = (zend_ulong) (uintptr_t) obj;
    oxphp_pdo_user *entry = zend_hash_index_find_ptr(oxphp_pdo_users, key);
    if (entry == NULL) return found;

    found = entry->user;
    zend_hash_index_del(oxphp_pdo_users, key);
    if (zend_hash_num_elements(oxphp_pdo_users) == 0) {
        zend_hash_destroy(oxphp_pdo_users);
        pefree(oxphp_pdo_users, 1);
        oxphp_pdo_users = NULL;
    }
    return found;
}
#endif

static void *oxphp_db_conn_key(zend_object *obj, bool is_pdo)
{
    if (obj == NULL) return NULL;
#ifdef OXPHP_HAVE_PDO_HEADERS
    if (is_pdo) return php_pdo_dbh_fetch_inner(obj);
#else
    (void) is_pdo;
#endif
    return obj;
}

#ifdef OXPHP_HAVE_MYSQLND_HEADERS
/* The mysqlnd connection behind a mysqli object or a pdo_mysql handle, or NULL for
 * any other. Found through the client's own converter, looked up by module name
 * rather than through zval_to_mysqlnd(), which also renegotiates the connection's
 * client API capabilities. pdo_mysql's warns about a handle of another driver and
 * reads the driver's data unchecked (PHP 8.4.28 / 8.5.13 ext/pdo_mysql/pdo_mysql.c),
 * so it is only given a connected one of its own. NULL with an Error pending for a
 * mysqli object already closed: the Error most calls on one raise, and a connect
 * that would have opened it again gets it too. */
static MYSQLND *oxphp_db_mysqlnd(zend_object *conn, void *key, bool is_pdo)
{
    const char *module = "mysqli";
    if (is_pdo) {
#ifdef OXPHP_HAVE_PDO_HEADERS
        const pdo_dbh_t *dbh = key;
        if (dbh->driver == NULL || dbh->driver_data == NULL
            || strcmp(dbh->driver->driver_name, "mysql") != 0) {
            return NULL;
        }
        module = "pdo_mysql";
#else
        (void) key;
        return NULL;
#endif
    }
    const MYSQLND_REVERSE_API *api = zend_hash_str_find_ptr(
        mysqlnd_reverse_api_get_api_list(), module, strlen(module));
    if (api == NULL || api->conversion_cb == NULL) return NULL;
    zval zv;
    ZVAL_OBJ(&zv, conn);
    MYSQLND *mysql = api->conversion_cb(&zv);
    return mysql != NULL && mysql->data != NULL ? mysql : NULL;
}

/* The start of mysqli's private structs, as far as the fields read here, for what
 * no API of mysqli's tells: whether a connection is persistent ("p:"). mysqli
 * keeps that in a flag that moved in PHP 8.6, and in the pool key `hash_key`,
 * which it sets and clears with the flag and which has kept its place. The
 * MYSQLND handle's own `persistent` does not tell, since mysqli_init() makes every
 * handle persistent at that level (PHP 8.4.28 / 8.5.13 / 8.6.0 ext/mysqli:
 * php_mysqli_structs.h, mysqli_nonapi.c, mysqli.c). The end of this file checks
 * the mirror against mysqli's headers. */
typedef struct {
    void *ptr; /* MYSQLI_RESOURCE *, NULL once the object is closed */
    HashTable *prop_handler;
    zend_object zo;
} oxphp_mysqli_object;

typedef struct {
    void *ptr; /* MY_MYSQL * */
} oxphp_mysqli_resource;

typedef struct {
    MYSQLND *mysql;
    zend_string *hash_key;
} oxphp_my_mysql;

/* The connection a mysqli object has, or NULL for an object that is closed, has
 * none, or is not mysqli's. Read past mysqli's converter, which raises an Error
 * for a closed object: a connect on one opens it again. */
static const oxphp_my_mysql *oxphp_mysqli_link(zend_object *conn)
{
    const zend_class_entry *ce = zend_hash_str_find_ptr(CG(class_table), "mysqli",
                                                        sizeof("mysqli") - 1);
    if (ce == NULL || !instanceof_function(conn->ce, ce)) return NULL;
    const oxphp_mysqli_object *obj = (const oxphp_mysqli_object *)
        ((const char *) conn - offsetof(oxphp_mysqli_object, zo));
    const oxphp_mysqli_resource *res = obj->ptr;
    const oxphp_my_mysql *link = res != NULL ? res->ptr : NULL;
    return link != NULL && link->mysql != NULL && link->mysql->data != NULL ? link : NULL;
}

/* How far a connection's stream has got, reads and writes together, plus one so
 * that 0 can mean none; 0 for a connection with no stream. PHP moves a stream's
 * position on every read and write (main/streams/streams.c: _php_stream_read,
 * _php_stream_write_buffer), and mysqlnd talks to the server through those alone
 * (ext/mysqlnd/mysqlnd_vio.c; PHP 8.4.28 / 8.5.13 / 8.6.0), so every exchange on
 * the connection moves it, a statement object's included. */
static uint64_t oxphp_db_stream_at(const MYSQLND *mysql)
{
    const MYSQLND_VIO *vio = mysql->data->vio;
    php_stream *stream = vio != NULL && vio->data != NULL ? vio->data->m.get_stream(vio) : NULL;
    return stream != NULL ? (uint64_t) stream->position + 1 : 0;
}

/* Whether the mark a change of user left on this connection still stands: nothing
 * has been read or sent on it since (oxphp_db_note_status_reset()). */
static bool oxphp_db_status_reset_stands(void *key, const MYSQLND *mysql)
{
    uint64_t at = oxphp_claim_status_reset(key);
    return at != 0 && at == oxphp_db_stream_at(mysql);
}
#endif

/* Whether a statement sent on this connection now would run inside a transaction
 * open there, from the client's own state and without I/O. On MySQL that is also
 * so with autocommit off, before the first statement has opened one: the server
 * reports a transaction only once it is open. So a MySQL connection, through
 * mysqli or pdo_mysql, is read from the status flags mysqlnd kept from the
 * server's last reply — the one before it, when that reply was an error, which
 * carries none — and another PDO driver's from what PDO::inTransaction() answers.
 * False with an Error pending for a mysqli object already closed, as
 * oxphp_db_mysqlnd() leaves it.
 *
 * Those flags are not always a reply's, and cleared they read as autocommit off.
 * A connection never opened, or closed, has none and has no transaction. One
 * partway through a query — sent and not yet read to the end of its last result —
 * counts as having one whatever they say, since what is still to be read can open
 * one: the reply to a query sent asynchronously, the next of several results. No
 * command is sent from there (PHP 8.4.28 / 8.5.13 ext/mysqlnd/mysqlnd_wireprotocol.c,
 * send_command), so a call refused there loses nothing that could have gone; a
 * caller left recorded there keeps the record until its next call through
 * oxphp_db_take(). `mid_query`, when not NULL, says whether that is the case, and
 * the answer is then the flags' alone, for the caller to weigh the two.
 * After a change of user the flags stay cleared until a statement's reply
 * (mysqlnd_auth.c), and are read as no transaction while the mark
 * oxphp_db_note_status_reset() leaves stands. */
static bool oxphp_db_in_transaction(zend_object *conn, void *key, bool is_pdo, bool *mid_query)
{
    if (mid_query != NULL) *mid_query = false;
#ifdef OXPHP_HAVE_MYSQLND_HEADERS
    MYSQLND *mysql = oxphp_db_mysqlnd(conn, key, is_pdo);
    if (mysql != NULL) {
        enum mysqlnd_connection_state state = mysql->data->state.m->get(&mysql->data->state);
        if (state == CONN_ALLOCED || state == CONN_QUIT_SENT) return false;
        if (state != CONN_READY) {
            if (mid_query == NULL) return true;
            *mid_query = true;
        }
        unsigned int status = mysqlnd_get_server_status(mysql);
        if (status == 0 && oxphp_db_status_reset_stands(key, mysql)) return false;
        return (status & SERVER_STATUS_IN_TRANS) != 0
               || (status & SERVER_STATUS_AUTOCOMMIT) == 0;
    }
#else
    (void) conn;
#endif
#ifdef OXPHP_HAVE_PDO_HEADERS
    if (is_pdo) {
        pdo_dbh_t *dbh = key;
        if (dbh->driver_data == NULL || dbh->methods == NULL) return false;
        return dbh->methods->in_transaction != NULL ? dbh->methods->in_transaction(dbh)
                                                    : dbh->in_txn;
    }
#else
    (void) key;
#endif
    return false;
}

/* Whether the transaction open on the connection `key` names is one this fiber
 * began itself without the claim (see oxphp_db_note_own_txn()). */
static bool oxphp_db_own_txn(const oxphp_request_fiber *self, void *key)
{
    return oxphp_claim_own_txn(key) == self;
}

/* Record that `self` is inside a guarded call on `conn`, and that it has left one;
 * see `db_calls` in oxphp_fiber.h. */
static void oxphp_db_call_enter(oxphp_request_fiber *self, zend_object *conn)
{
    if (self->db_call_count < OXPHP_DB_CALLS) {
        self->db_calls[self->db_call_count++] = conn;
    } else {
        self->db_calls_unrecorded++;
    }
}

static void oxphp_db_call_leave(oxphp_request_fiber *self, const zend_object *conn)
{
    for (uint8_t i = self->db_call_count; i-- > 0;) {
        if (self->db_calls[i] == conn) {
            self->db_calls[i] = self->db_calls[--self->db_call_count];
            return;
        }
    }
    if (self->db_calls_unrecorded > 0) self->db_calls_unrecorded--;
}

/* Whether `fiber` is inside a guarded call on `conn`; true for any connection
 * while a call it entered went unrecorded. */
static bool oxphp_db_call_inside(const oxphp_request_fiber *fiber, const zend_object *conn)
{
    if (fiber->db_calls_unrecorded > 0) return true;
    for (uint8_t i = 0; i < fiber->db_call_count; i++) {
        if (fiber->db_calls[i] == conn) return true;
    }
    return false;
}

/* Whether a call that lets go of the connection a mysqli object has
 * (oxphp_db_call_releases()) may go ahead. False, with the exception that says why
 * pending, when another fiber would be left using what it frees:
 *
 * - a persistent connection while another fiber holds it at all: closing one
 *   hands it back for the next request to take over rather than closing it
 *   (PHP 8.4.28 / 8.5.13 / 8.6.0 ext/mysqli/mysqli.c, php_mysqli_close), and the
 *   holder would go on using it, from inside a call on memory freed under it;
 * - any other while another fiber is inside a call on the object and parked
 *   anywhere but in the wait of a read or write on the connection's stream — on
 *   its descriptor while holding the stream, or for the fiber that holds it. The
 *   close of that stream ends a fiber parked there before it returns into the call
 *   (oxphp_hooked_sockop_close()). One parked elsewhere — in an error handler the
 *   call raised, even one OpenSSL raises from inside a TLS read, write or handshake
 *   while the stream is still named — would return into the connection and the
 *   object, freed. (OpenSSL warns whatever flag mysqlnd sets to keep its stream
 *   quiet, and reads the session again once the handler returns: PHP 8.4.28 /
 *   8.5.13 / 8.6.0 ext/openssl/xp_ssl.c, php_openssl_handle_ssl_error and its
 *   callers.) */
static bool oxphp_db_release_allowed(zend_object *conn, void *key,
                                     const oxphp_request_fiber *self)
{
#ifdef OXPHP_HAVE_MYSQLND_HEADERS
    const oxphp_my_mysql *link = oxphp_mysqli_link(conn);
    if (link == NULL) return true;
    bool persistent = link->hash_key != NULL;
    bool refused = persistent && oxphp_claim_blocker(key, self) != NULL;
    php_stream *stream = NULL;
    MYSQLND_VIO *vio = link->mysql->data->vio;
    if (!persistent && vio != NULL && vio->data != NULL) stream = vio->data->m.get_stream(vio);
    /* A TLS stream's data begins with the plain one (ext/openssl/xp_ssl.c). */
    const php_netstream_data_t *sock =
        stream != NULL ? (const php_netstream_data_t *) stream->abstract : NULL;
    for (const oxphp_request_fiber *f = self->owner_sched->fibers_head; f != NULL && !refused;
         f = f->next) {
        if (f == self || !oxphp_db_call_inside(f, conn)) continue;
        refused = sock == NULL || f->io_op.stream != stream
                  || !(f->stream_waiting
                       || (oxphp_claim_owner(stream) == f
                           && oxphp_owner_awaits_fd(f, sock->socket)));
    }
    if (!refused) return true;
    oxphp_throw_exception(
        "mysqli_sql_exception",
        persistent
            ? "oxphp: another fiber is using this persistent (p:) mysqli connection and "
              "this call could not wait for it, so it was refused and the connection left "
              "as it was: a close or reconnect hands a persistent connection back for the "
              "next request to take over rather than closing it, and that fiber would go "
              "on using it"
            : "oxphp: another fiber is in the middle of a call on this mysqli connection, "
              "waiting on something other than the connection (such as an error handler "
              "that call raised), and this call could not wait for it, so it was refused "
              "and the connection left as it was: closing or reconnecting it now would "
              "free it under that call",
        0);
    return false;
#else
    (void) conn;
    (void) key;
    (void) self;
    return true;
#endif
}

/* Make sure the connection `key` names is this fiber's. False when the call must
 * not go ahead, with the exception that says why pending.
 *
 * Once the wait has given up, what the call may still do depends on what running
 * unguarded costs. For phpredis that is each fiber reading the other's reply with
 * no error raised, so `fail_unguarded` refuses it. For PDO and mysqli it depends on
 * where the holder is. mysqlnd refuses a command itself only from the moment a
 * query is sent until its result has been read. One sent while the holder awaits
 * the reply to anything else — a prepare, a ping, a change of database — reaches
 * the socket, whose refusal mysqlnd reads as the connection gone, and one sent
 * between two of the holder's statements runs. Run inside a transaction open
 * there, it is committed or rolled back with it and the caller is never told, so
 * that case is refused here; the rest is left to the client.
 *
 * A transaction such a call begins is its caller's own (oxphp_db_note_own_txn()),
 * and while it is open it holds the connection the way a claim does, against
 * every other fiber, the holder included: they wait for it to end, and are refused
 * as above when they cannot. So does the call itself while it is partway through
 * a query, which leaves nothing else to run on the connection — not even a call
 * the client refuses unsent — while it may be opening one. Its own fiber's calls
 * go ahead at once, and take the claim once nobody else holds it. That leaves no call of
 * anyone else's running inside it, which is what makes the record true. The check
 * is made before the call runs, so a call parked before it sends — in the
 * __toString() of its SQL — sends into whatever is open by then.
 *
 * A close is not refused by that rule for a query partway: mysqlnd sends nothing
 * there and drops the connection instead (PHP 8.4.28 / 8.5.13
 * ext/mysqlnd/mysqlnd_connection.c, send_close), which is how the fiber parked on
 * the reply learns that it will not come. Whether a close or a connect would leave
 * another fiber using what it frees is oxphp_db_release_allowed()'s to say,
 * wherever such a call would go ahead.
 *
 * `closes`: the call is mysqli's close() (oxphp_db_call_closes()). `releases`: it
 * lets go of the connection the object has (oxphp_db_call_releases()). `since`: see
 * oxphp_db_await_owner(). `unclaimed`, when not NULL, is set when the call is let
 * go ahead without the claim, and `marked`, when not NULL, when it is recorded as
 * running so (oxphp_claim_mark_unclaimed()) — the caller clears that once the call
 * returns. */
static bool oxphp_db_take(zend_object *conn, void *key, bool is_pdo, bool fail_unguarded,
                          bool closes, bool releases, const struct timespec *since,
                          bool *unclaimed, bool *marked)
{
    oxphp_request_fiber *self = oxphp_current_fiber;
    ZEND_ASSERT(key != NULL && self != NULL);

    oxphp_request_fiber *txn_owner = oxphp_claim_own_txn(key);
    if (txn_owner != NULL) {
        bool open = oxphp_db_in_transaction(conn, key, is_pdo, NULL);
        if (EG(exception) != NULL) return false; /* mysqli: already closed */
        if (!open) {
            /* Ended by something that did not come through here — a statement
             * object's COMMIT, say — so it holds nothing any more. */
            oxphp_claim_set_own_txn(key, NULL);
        } else if (txn_owner == self) {
            oxphp_request_fiber *owner = oxphp_claim_owner(key);
            if (owner != NULL && owner != self) {
                if (releases && !oxphp_db_release_allowed(conn, key, self)) return false;
                if (unclaimed != NULL) *unclaimed = true;
#ifdef OXPHP_HAVE_PDO_HEADERS
                if (is_pdo) oxphp_pdo_reach_set(conn, self);
#endif
                return true;
            }
            /* Nobody else holds it: claimed below like any free connection, so
             * that the object the call came through counts as this fiber's when
             * another of its objects is dropped (oxphp_pdo_owner_keeps_another()). */
        }
    }

    oxphp_request_fiber *blocker = oxphp_claim_blocker(key, self);
    if (blocker != NULL && blocker != oxphp_claim_owner(key) && blocker != oxphp_claim_own_txn(key)) {
        /* All that stands in the way is another fiber's call out without the claim.
         * It holds the connection while partway through a query, and not while
         * parked in PHP code between two exchanges — an error handler it raised —
         * where waiting would be waiting on that code, which may be waiting for
         * this fiber in turn. A call let in there leaves the parked one unable to
         * record what it opened (oxphp_db_note_own_txn()). */
        bool mid = false;
        (void) oxphp_db_in_transaction(conn, key, is_pdo, &mid);
        if (EG(exception) != NULL) return false; /* mysqli: already closed */
        if (!mid) blocker = NULL;
    }

    bool ours = true;
    if (blocker != NULL) {
        switch (oxphp_db_await_owner(key, self, since)) {
            case OXPHP_CLAIM_THREW:
                return false; /* cancelled; the exception is already pending */
            case OXPHP_CLAIM_OK:
                break;
            default:
                /* Gave up. Either way the holder's claim is left alone — it is
                 * still mid-exchange and overwriting it would erase its
                 * protection along with its release. */
                if (fail_unguarded) {
                    oxphp_throw_exception(
                        "RedisException",
                        "oxphp: another fiber holds this Redis connection and did not give "
                        "it up in time, so the command was not sent. Sending it would have "
                        "landed in the middle of that fiber's exchange, and phpredis reads "
                        "whatever reply comes next — the two would have been swapped with "
                        "no error raised. The server log says which connection and why",
                        0);
                    return false;
                }
                bool mid = false;
                bool open = oxphp_db_in_transaction(conn, key, is_pdo, &mid);
                if (closes) mid = false;
                open = open || mid;
                oxphp_request_fiber *owner = oxphp_claim_owner(key);
                oxphp_request_fiber *txn = oxphp_claim_own_txn(key);
                /* What is open is this fiber's own when it has the transaction
                 * recorded, or holds the connection with none recorded; then only a
                 * query partway — of the call it waited for — stops it. */
                bool held = txn == self || (owner == self && txn == NULL);
                if (held ? mid : open) {
                    oxphp_throw_exception(
                        is_pdo ? "PDOException" : "mysqli_sql_exception",
                        "oxphp: another fiber has a transaction open on this database "
                        "connection, runs it with autocommit off, or is partway through a "
                        "query on it, and this call could not wait for that fiber to "
                        "finish, so it was refused and sent nothing: what it sent would "
                        "have run inside that transaction and been committed or rolled "
                        "back with it. The server log says which connection and why, once "
                        "a second at most",
                        0);
                    return false;
                }
                if (EG(exception) != NULL) return false; /* mysqli: already closed */
                /* Nothing is open, so a record still there is one whose
                 * transaction ended without coming through here. */
                if (!open && txn != NULL) oxphp_claim_set_own_txn(key, NULL);
                ours = owner == NULL || owner == self;
                break; /* delegate; the client answers for itself */
        }
    }

    if (releases && !oxphp_db_release_allowed(conn, key, self)) return false;
    if (!ours) {
        if (unclaimed != NULL) *unclaimed = true;
        if (marked != NULL) *marked = oxphp_claim_mark_unclaimed(key, self);
    }
    /* Failure here means the table could not grow, which the socket path
     * already reports; the call goes ahead either way. */
    if (ours) (void) oxphp_claim_acquire(key, self);
#ifdef OXPHP_HAVE_PDO_HEADERS
    /* Only a call that has the connection: one that went ahead without it
     * changes nothing about whose business this object is, only who else can go
     * on through it. */
    if (ours && is_pdo) oxphp_pdo_user_set(conn, self, false);
    if (!ours && is_pdo) oxphp_pdo_reach_set(conn, self);
#else
    (void) conn;
    (void) is_pdo;
#endif
    return true;
}

/* Whether the call is mysqli's close(), method or function. */
static bool oxphp_db_call_closes(const zend_execute_data *execute_data, bool is_pdo)
{
    const zend_string *name = execute_data->func->common.function_name;
    return !is_pdo && name != NULL
           && (zend_string_equals_literal(name, "close")
               || zend_string_equals_literal(name, "mysqli_close"));
}

/* Whether the call lets go of the connection a mysqli object has: a close, or a
 * connect, which closes a live object's connection before it opens another
 * (PHP 8.4.28 / 8.5.13 / 8.6.0 ext/mysqli/mysqli_nonapi.c, mysqli_common_connect). */
static bool oxphp_db_call_releases(const zend_execute_data *execute_data, bool is_pdo)
{
    const zend_string *fname = execute_data->func->common.function_name;
    if (is_pdo || fname == NULL) return false;
    const char *name = ZSTR_VAL(fname);
    if (strncmp(name, "mysqli_", sizeof("mysqli_") - 1) == 0) name += sizeof("mysqli_") - 1;
    return strcmp(name, "close") == 0 || strcmp(name, "connect") == 0
           || strcmp(name, "real_connect") == 0;
}

/* After a call that went ahead without the claim, whether it left a transaction
 * of this fiber's own open on the connection — begun by it, or one it began
 * earlier and did not end. Not asked when the call threw, so that nothing is
 * raised over its exception, nor once the mysqli object is closed — by the call,
 * or by an error handler it raised — which ends it, and whose connection mysqli's
 * converter answers with an Error the call itself did not raise.
 * `seq` is oxphp_claim_txn_seq() from before the call ran. */
static void oxphp_db_note_own_txn(oxphp_request_fiber *self, zend_object *conn, void *key,
                                  bool is_pdo, uint64_t seq)
{
    if (EG(exception) != NULL) return;
#ifdef OXPHP_HAVE_MYSQLND_HEADERS
    if (!is_pdo && oxphp_mysqli_link(conn) == NULL) {
        oxphp_claim_set_own_txn(key, NULL);
        return;
    }
#endif
    bool open = oxphp_db_in_transaction(conn, key, is_pdo, NULL);
    /* The call was parked partway — in an error handler it raised, in a statement
     * class's constructor — while another call on the connection ran, so what is
     * open now can hold that call's work, or be its transaction. Every guarded
     * call ends with oxphp_claim_touch(), and an entry made again for the key
     * never repeats an earlier one's value, so the holder's calls, another
     * request's after the holder's has ended, and the record being written all
     * show here. */
    if (open && oxphp_claim_txn_seq(key) != seq) return;
    oxphp_claim_set_own_txn(key, open ? self : NULL);
}

#ifdef OXPHP_HAVE_MYSQLND_HEADERS
static bool oxphp_db_name_in(const char *name, const char *const *names)
{
    for (; *names != NULL; names++) {
        if (strcmp(name, *names) == 0) return true;
    }
    return false;
}
#endif

/* Whether the mark a change of user left on a mysqli connection stands before a
 * call, for oxphp_db_note_status_reset() to carry past one that reads no status. */
static bool oxphp_db_status_reset_before(zend_object *conn, void *key)
{
#ifdef OXPHP_HAVE_MYSQLND_HEADERS
    if (oxphp_claim_status_reset(key) == 0) return false;
    const oxphp_my_mysql *link = oxphp_mysqli_link(conn);
    return link != NULL && oxphp_db_status_reset_stands(key, link->mysql);
#else
    (void) conn;
    (void) key;
    return false;
#endif
}

/* Keep oxphp_claim_status_reset() for a mysqli connection in step with mysqlnd's
 * status flags, after a call that returned other than false and left the
 * connection ready; one that returned false read no reply that sets them. Set by
 * a change of user, which clears them, and cleared by a statement, whose reply
 * sets them — to nothing at all after `SET autocommit = 0` on a server that sets
 * no other flag, which is why a cleared set cannot tell itself apart — and by a
 * connect: a fresh connection reads them from the server's greeting, while a
 * persistent "p:" one taken from the pool changes user instead, leaving them
 * cleared and read as autocommit off. The mark stands only while nothing is read
 * or sent on the connection (oxphp_db_status_reset_stands()), since a statement
 * object's execute reads a reply that sets the flags without coming through
 * here; a call that reads no status, such as a ping or a change of database, sets
 * it again past its own exchange when it stood before the call (`stood`). (PHP
 * 8.4.28 / 8.5.13 / 8.6.0: ext/mysqlnd mysqlnd_auth.c, mysqlnd_commands.c,
 * mysqlnd_wireprotocol.c, mysqlnd_ps.c; ext/mysqli mysqli_nonapi.c.) The change of
 * user inside mysqli's constructor does not come through here, and the mark goes
 * with the connection's entry, at the end of the request holding it. Read past
 * mysqli's converter, which raises an Error for an object the call left closed. */
static void oxphp_db_note_status_reset(zend_object *conn, void *key,
                                       const zend_execute_data *execute_data,
                                       const zval *return_value, bool stood)
{
#ifdef OXPHP_HAVE_MYSQLND_HEADERS
    static const char *const resets[] = {"change_user", NULL};
    static const char *const replies[] = {
        "connect", "real_connect", "query", "real_query", "execute_query", "multi_query",
        "store_result", "next_result", "reap_async_query", "begin_transaction", "commit",
        "rollback", "autocommit", "savepoint", "release_savepoint", "set_charset", NULL};

    if (EG(exception) != NULL || Z_TYPE_P(return_value) == IS_FALSE) return;
    const zend_string *fname = execute_data->func->common.function_name;
    if (fname == NULL) return;
    const char *name = ZSTR_VAL(fname);
    if (strncmp(name, "mysqli_", sizeof("mysqli_") - 1) == 0) name += sizeof("mysqli_") - 1;
    bool reset = oxphp_db_name_in(name, resets);
    bool reply = !reset && oxphp_db_name_in(name, replies);
    if (!reset && !reply && !stood) return;

    const oxphp_my_mysql *link = oxphp_mysqli_link(conn);
    if (link == NULL) return;
    MYSQLND *mysql = link->mysql;
    if (mysql->data->state.m->get(&mysql->data->state) != CONN_READY
        || mysqlnd_errno(mysql) != 0) {
        return;
    }
    bool cleared = mysqlnd_get_server_status(mysql) == 0;
    oxphp_claim_set_status_reset(key, !reply && cleared ? oxphp_db_stream_at(mysql) : 0);
#else
    (void) conn;
    (void) key;
    (void) execute_data;
    (void) return_value;
    (void) stood;
#endif
}

/* Make sure the connection `key` names is this fiber's, then run the original
 * handler. NULL means no connection to guard: outside a fiber, or a call that
 * names none. Returns whether the handler ran. */
static bool oxphp_db_guarded_run(zif_handler orig, zend_object *conn, void *key, bool is_pdo,
                                 bool fail_unguarded, INTERNAL_FUNCTION_PARAMETERS)
{
    if (key == NULL) {
        orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        return true;
    }
    bool unclaimed = false;
    bool marked = false;
    if (!oxphp_db_take(conn, key, is_pdo, fail_unguarded,
                       oxphp_db_call_closes(execute_data, is_pdo),
                       oxphp_db_call_releases(execute_data, is_pdo), NULL, &unclaimed,
                       &marked)) {
        return false;
    }

    /* Put back rather than cleared: the handler can run PHP code — an error
     * handler, a serializer — that makes a client call of its own on this fiber. */
    oxphp_request_fiber *self = oxphp_current_fiber;
    const uint64_t self_id = self->fiber_id;
    zend_object *outer = self->db_call_conn;
    uint64_t seq = unclaimed ? oxphp_claim_txn_seq(key) : 0;
    bool reset_stood = !is_pdo && oxphp_db_status_reset_before(conn, key);
    self->db_call_conn = conn;
    oxphp_db_call_enter(self, conn);
    orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    /* A userland Fiber suspended inside the call can be resumed by another request
     * or task. What the call kept on this fiber is then left for the end of its
     * request to clear (oxphp_claim_release_fiber()), which may have come already:
     * the struct can be another's by now, or on the free list with its id
     * unchanged. */
    bool same_fiber = oxphp_current_fiber == self && self->fiber_id == self_id;
    if (same_fiber) {
        oxphp_db_call_leave(self, conn);
        self->db_call_conn = outer;
    }
    /* Ahead of the record, which reads the flags through the mark: a statement
     * that turned autocommit off reads as nothing open until its reply unmarks
     * them, and a change of user as autocommit off until it marks them. */
    if (!is_pdo) oxphp_db_note_status_reset(conn, key, execute_data, return_value, reset_stood);
    if (same_fiber && unclaimed) oxphp_db_note_own_txn(self, conn, key, is_pdo, seq);
    if (same_fiber && marked) oxphp_claim_unmark_unclaimed(key, self);
    oxphp_claim_touch(key);
    return true;
}

/* The body every hooked client entry point shares: find the connection this call
 * is about, then guard it. */
static void oxphp_db_guarded_call(zif_handler orig, bool conn_is_arg1, bool is_pdo,
                                  INTERNAL_FUNCTION_PARAMETERS)
{
    zend_object *conn = NULL;

    if (oxphp_current_fiber != NULL) {
        if (conn_is_arg1) {
            /* The procedural mysqli form, mysqli_query($link, …): the connection
             * is the first argument. Read without touching it — the original
             * handler is still the one that validates and consumes the arguments. */
            if (ZEND_NUM_ARGS() >= 1) {
                zval *arg = ZEND_CALL_ARG(execute_data, 1);
                if (arg != NULL && Z_TYPE_P(arg) == IS_OBJECT) conn = Z_OBJ_P(arg);
            }
        } else if (getThis() != NULL) {
            conn = Z_OBJ_P(getThis());
        }
    }

    (void) oxphp_db_guarded_run(orig, conn, oxphp_db_conn_key(conn, is_pdo), is_pdo, false,
                                INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

/* The hooked entry points, as (id, lowercase class or NULL, lowercase name,
 * connection-is-first-argument, connection-is-a-PDO-handle). Names are lowercase
 * because that is how both Zend tables key them. mysqli's methods and its
 * procedural functions run the same handler but are separate table entries, so
 * both are listed; each wrapper reads the connection from wherever its own form
 * puts it.
 *
 * Every call that can put a command on the wire belongs here, including the ones
 * that look like local bookkeeping: set_charset, stat, kill, dump_debug_info,
 * refresh and autocommit all send one, mysqli::execute_query() prepares and
 * executes in a single step with no other hooked call before it, and PDO's
 * setAttribute/getAttribute reach mysqlnd for the attributes pdo_mysql maps onto
 * connection state — those two filter on the attribute first, since PDO answers
 * many of them out of pdo_dbh_t without the driver being called at all.
 * mysqli::connect() belongs here for the same reason phpredis's connect() does:
 * called on a live object it reconnects that object's link, replacing the socket
 * under whoever is mid-exchange on it (the procedural mysqli_connect() is a
 * different call — it builds a new object, so there is nothing to displace).
 * close() is here too: closing a connection another fiber is mid-exchange on is
 * the same defect as querying it.
 *
 * reap_async_query() is here although query() comes before it: a query sent
 * without the claim and not yet read leaves its caller recorded as having a
 * transaction open (oxphp_db_in_transaction()), and the reap that reads the reply
 * is where that record is put right.
 *
 * Statement and result methods are absent because none is reachable without one
 * of these in front of it *within a request* — `execute()` needs `prepare()`,
 * `fetch()` needs `query()` — so by then the fiber holds the connection. The
 * exception is a statement kept across requests, which has no claimed call in
 * front of it at all and behaves as it does with no claim; that case is out of
 * scope rather than covered here, and its cost is the one named above — for
 * mysqlnd an operation refused at the socket is the connection, not the call,
 * whichever side of the exchange it was on. */
#define OXPHP_DB_ENTRIES(X)                                                      \
    X(pdo_query,                "pdo", "query",                    false, true)  \
    X(pdo_exec,                 "pdo", "exec",                     false, true)  \
    X(pdo_prepare,              "pdo", "prepare",                  false, true)  \
    X(pdo_begin,                "pdo", "begintransaction",         false, true)  \
    X(pdo_commit,               "pdo", "commit",                   false, true)  \
    X(pdo_rollback,             "pdo", "rollback",                 false, true)  \
    X(pdo_lastid,               "pdo", "lastinsertid",             false, true)  \
    X(my_query,              "mysqli", "query",                    false, false) \
    X(my_real_query,         "mysqli", "real_query",               false, false) \
    X(my_execute_query,      "mysqli", "execute_query",            false, false) \
    X(my_multi_query,        "mysqli", "multi_query",              false, false) \
    X(my_prepare,            "mysqli", "prepare",                  false, false) \
    X(my_store_result,       "mysqli", "store_result",             false, false) \
    X(my_use_result,         "mysqli", "use_result",               false, false) \
    X(my_next_result,        "mysqli", "next_result",              false, false) \
    X(my_reap_async_query,   "mysqli", "reap_async_query",         false, false) \
    X(my_ping,               "mysqli", "ping",                     false, false) \
    X(my_begin,              "mysqli", "begin_transaction",        false, false) \
    X(my_commit,             "mysqli", "commit",                   false, false) \
    X(my_rollback,           "mysqli", "rollback",                 false, false) \
    X(my_autocommit,         "mysqli", "autocommit",               false, false) \
    X(my_savepoint,          "mysqli", "savepoint",                false, false) \
    X(my_release_savepoint,  "mysqli", "release_savepoint",        false, false) \
    X(my_select_db,          "mysqli", "select_db",                false, false) \
    X(my_set_charset,        "mysqli", "set_charset",              false, false) \
    X(my_stat,               "mysqli", "stat",                     false, false) \
    X(my_kill,               "mysqli", "kill",                     false, false) \
    X(my_dump_debug_info,    "mysqli", "dump_debug_info",          false, false) \
    X(my_refresh,            "mysqli", "refresh",                  false, false) \
    X(my_stmt_init,          "mysqli", "stmt_init",                false, false) \
    X(my_real_connect,       "mysqli", "real_connect",             false, false) \
    X(my_connect,            "mysqli", "connect",                  false, false) \
    X(my_change_user,        "mysqli", "change_user",              false, false) \
    X(my_close,              "mysqli", "close",                    false, false) \
    X(myf_query,                 NULL, "mysqli_query",             true,  false) \
    X(myf_real_query,            NULL, "mysqli_real_query",        true,  false) \
    X(myf_execute_query,         NULL, "mysqli_execute_query",     true,  false) \
    X(myf_multi_query,           NULL, "mysqli_multi_query",       true,  false) \
    X(myf_prepare,               NULL, "mysqli_prepare",           true,  false) \
    X(myf_store_result,          NULL, "mysqli_store_result",      true,  false) \
    X(myf_use_result,            NULL, "mysqli_use_result",        true,  false) \
    X(myf_next_result,           NULL, "mysqli_next_result",       true,  false) \
    X(myf_reap_async_query,      NULL, "mysqli_reap_async_query",  true,  false) \
    X(myf_ping,                  NULL, "mysqli_ping",              true,  false) \
    X(myf_begin,                 NULL, "mysqli_begin_transaction", true,  false) \
    X(myf_commit,                NULL, "mysqli_commit",            true,  false) \
    X(myf_rollback,              NULL, "mysqli_rollback",          true,  false) \
    X(myf_autocommit,            NULL, "mysqli_autocommit",        true,  false) \
    X(myf_savepoint,             NULL, "mysqli_savepoint",         true,  false) \
    X(myf_release_savepoint,     NULL, "mysqli_release_savepoint", true,  false) \
    X(myf_select_db,             NULL, "mysqli_select_db",         true,  false) \
    X(myf_set_charset,           NULL, "mysqli_set_charset",       true,  false) \
    X(myf_stat,                  NULL, "mysqli_stat",              true,  false) \
    X(myf_kill,                  NULL, "mysqli_kill",              true,  false) \
    X(myf_dump_debug_info,       NULL, "mysqli_dump_debug_info",   true,  false) \
    X(myf_refresh,               NULL, "mysqli_refresh",           true,  false) \
    X(myf_stmt_init,             NULL, "mysqli_stmt_init",         true,  false) \
    X(myf_real_connect,          NULL, "mysqli_real_connect",      true,  false) \
    X(myf_change_user,           NULL, "mysqli_change_user",       true,  false) \
    X(myf_close,                 NULL, "mysqli_close",             true,  false)

/* One wrapper and one saved handler per entry, so a call reaches its own original
 * directly instead of looking itself up in a table on every query. */
#define OXPHP_DB_DEFINE(id, cls, name, arg1, pdo)                             \
    static zif_handler oxphp_db_orig_##id = NULL;                             \
    static ZEND_NAMED_FUNCTION(oxphp_db_hook_##id)                            \
    {                                                                         \
        oxphp_db_guarded_call(oxphp_db_orig_##id, (arg1), (pdo),              \
                              INTERNAL_FUNCTION_PARAM_PASSTHRU);              \
    }
OXPHP_DB_ENTRIES(OXPHP_DB_DEFINE)
#undef OXPHP_DB_DEFINE

/* PDO::getAttribute() and ::setAttribute() are hooked by hand, because only some
 * attributes reach the driver. PHP_METHOD(PDO, getAttribute) answers eight of them
 * straight out of pdo_dbh_t and returns before `dbh->methods->get_attribute` is
 * ever consulted; pdo_dbh_attribute_set() does the same for five. Claiming the
 * connection for those would make `$pdo->getAttribute(PDO::ATTR_DRIVER_NAME)` —
 * which Doctrine and Laravel call constantly, error paths included — wait out
 * whichever fiber holds the connection, for a value that never leaves the process.
 *
 * The two lists differ because PHP's two switches differ, so they are written out
 * separately rather than merged into one "local attributes" set. Anything not
 * listed, including PDO_ATTR_STRINGIFY_FETCHES on the set side (which updates
 * pdo_dbh_t *and* calls into the driver), keeps the claim.
 *
 * Only with PDO's headers: without them the enum has no names here, and the
 * fallback is the conservative one — claim for every attribute. */
static zif_handler oxphp_db_orig_pdo_getattr = NULL;
static zif_handler oxphp_db_orig_pdo_setattr = NULL;

#ifdef OXPHP_HAVE_PDO_HEADERS
static bool oxphp_pdo_attr_answered_locally(zend_long attr, bool setting)
{
    switch (attr) {
        /* Both switches hold these in pdo_dbh_t and never call the driver. */
        case PDO_ATTR_CASE:
        case PDO_ATTR_ERRMODE:
        case PDO_ATTR_ORACLE_NULLS:
        case PDO_ATTR_DEFAULT_FETCH_MODE:
        case PDO_ATTR_STATEMENT_CLASS:
            return true;
        /* Readable from pdo_dbh_t; setting them falls through to the driver. */
        case PDO_ATTR_PERSISTENT:
        case PDO_ATTR_DRIVER_NAME:
        case PDO_ATTR_STRINGIFY_FETCHES:
            return !setting;
        default:
            return false;
    }
}

static bool oxphp_pdo_attr_call_is_local(zend_execute_data *execute_data, bool setting)
{
    if (ZEND_NUM_ARGS() < 1) return false;

    /* Read without touching it: the original handler is still the one that
     * validates the arguments, and a non-int here is its error to raise. */
    zval *arg = ZEND_CALL_ARG(execute_data, 1);
    if (arg == NULL || Z_TYPE_P(arg) != IS_LONG) return false;

    return oxphp_pdo_attr_answered_locally(Z_LVAL_P(arg), setting);
}
#else
static bool oxphp_pdo_attr_call_is_local(zend_execute_data *execute_data, bool setting)
{
    (void) execute_data;
    (void) setting;
    return false;
}
#endif

/* ── Persistent PDO connections ──────────────────────────────
 *
 * PDO::ATTR_PERSISTENT keeps the driver's connection in a pool that outlives the
 * request, and reaches that pool in two steps which are safe apart and not
 * together once fibers share a worker: the constructor looks a pooled connection
 * up before it connects, and registers what it built afterwards.
 *
 * Two constructors overlapping therefore both miss the pool, both connect, and
 * the second registration replaces the first entry — which frees the pdo_dbh_t
 * behind it. That closes the connection under whichever fiber is mid-exchange on
 * it, and leaves the PDO object still holding that handle pointing at freed
 * memory, since a pooled handle is freed without regard to how many objects
 * reference it. Overlapping is the normal case rather than a rare one: a handler
 * beginning `static $pdo ??= new PDO(...)` is reached by every request that
 * arrives before the first connect completes, and a connect is exactly the kind
 * of wait that lets those requests run.
 *
 * The other step goes wrong differently, and quietly. Before handing a pooled
 * connection over, PDO pings it — and a ping sent while the fiber holding that
 * connection is parked on it waiting for its reply is refused, so PDO reads
 * "dead", drops the pool entry and connects again. That step frees nothing and the
 * fiber mid-exchange keeps both its connection and its reply; what is lost is the
 * sharing, since the pool now holds a second connection while the first is still
 * in use and every constructor arriving mid-exchange adds another. It also feeds the step above: a dropped
 * entry stays in the pool with its type cleared, which every constructor reads as
 * a miss, so they all connect and the second of them to register replaces a live
 * entry.
 *
 * Both are answered here. Constructors asking for a persistent connection to one
 * data source run one at a time per worker thread — a thread is the whole width of
 * a pool, since EG(persistent_list) is per-thread — so the second one finds what
 * the first registered. And a pooled connection another fiber holds is reported alive
 * without a ping: sending one would itself be a command landing inside that
 * fiber's exchange, which is what the claim exists to prevent, and a connection
 * being used is the plainest evidence there is that it lives.
 *
 * That second answer is given only to a constructor that would change nothing on
 * the handle, because PDO does not stop at handing a pooled connection over — it
 * writes to it, and on a connection in use those writes are the holder's. The
 * rule below says what counts as changing nothing and why. A constructor that
 * would change something is told the connection is dead, which costs it the
 * sharing and gives it a connection of its own; that is what PDO did with every
 * such constructor before any of this, and it is safe here because the entry it
 * drops is only blanked, while the gate above keeps its own registration from
 * landing on a live one. A connection nobody holds is pinged, so one that really
 * has died is still replaced — under a claim of the ping's own, since the ping is
 * a command on that connection like any other and the fiber it parks is otherwise
 * standing in front of nothing. */
#ifdef OXPHP_HAVE_PDO_HEADERS

/* The keys persistent constructors serialise on.
 *
 * One per data source rather than one for the thread, because a constructor holds
 * its key for as long as it takes to connect, and one to a server that accepts the
 * connection and never answers takes as long as its own read allows — mysqlnd sets
 * its streams to mysqlnd.net_read_timeout, which ships as a day. With one key for
 * the thread every persistent constructor to a healthy source behind it spent its
 * whole wait budget and then went ahead unserialised, which is the race this exists
 * to prevent.
 *
 * What has to share a key is every pair of constructors that can land on the same
 * pool entry, and PDO names that entry "PDO:DBH:DSN=<source>:<user>:<password>",
 * with the caller's own key appended when there is one — the parts joined by
 * colons and nothing escaped. Two different sources therefore meet in the pool
 * when one is the other followed by a colon and the difference is taken up by the
 * credentials: "mysql:host=db" with user "a:b" names the same entry as
 * "mysql:host=db:a" with user "b". So the key is taken from the resolved source only up to the
 * colon after its driver prefix, which both of such a pair share. That is coarser
 * than the pool entry — it ignores the credentials, and a host written with colons
 * of its own shares a key with every other source of that driver written the same
 * way up to there — and coarser is the safe direction: constructors wait for each
 * other when they need not, and none that can meet in the pool is given two keys.
 *
 * The key is that prefix's hash with the low bit set rather than an address, so
 * nothing about it is allocated or has to be freed. Every other key in the claim
 * table is a pointer the allocator handed out, which is never odd, so the two
 * kinds cannot be confused — and the tag is also what lets a constructor with no
 * source ask whether any source is held (below). Two sources hashing to one key
 * wait for each other, a stuck one holding the other up as the single key did, so
 * the hash is FNV-1a and not the engine's own string hash: that one multiplies by
 * 33 per character and mixes nothing, so names differing in two neighbouring
 * characters collide outright — "db-ar" and "db-c0", "tenant_as" and "tenant_c1"
 * — and generated host or database names fall into that all the time. FNV-1a has
 * no such pattern for short differences; it is not keyed, so a pair built against
 * it would still collide, but DSNs are the application's configuration rather
 * than its clients' input.
 *
 * A constructor whose source cannot be read from here takes the wildcard instead,
 * and only at a moment when no source key is held by another fiber; every other
 * constructor waits for the wildcard as well as for its own key. Two spellings
 * are answered that way. A `uri:` DSN names a file or URL PDO reads the real one
 * from — repeating that read would be I/O of our own, and a second read is not
 * guaranteed to see what PDO's sees. And an argument that is not a string yet is
 * one PDO converts, which for an object means calling its __toString(): user code
 * that could run a second time, and differently. Such a constructor waits holding
 * nothing, so the constructors it waits for are not held up behind it; what it
 * cannot avoid is waiting for every source at once, a stuck one included. And
 * once it runs it holds the wildcard for as long as its own connect takes, so one
 * whose source is the stuck server holds every other constructor on the thread
 * up behind it, as the single key did. */
static __thread uint64_t oxphp_pdo_ctor_any;

/* The key a constructor given this DSN argument serialises on, or NULL for the
 * wildcard. Resolved the way PDO resolves it before building its pool key: a name
 * without a colon is an alias PDO looks up as pdo.dsn.<name> in php.ini, through
 * the same lookup and the same 512-byte buffer, and the `uri:` check comes after
 * that. A source PDO will refuse — an alias it cannot find, one with no colon —
 * fails the constructor before the pool is reached, so its key does not matter. */
static uint64_t oxphp_pdo_ctor_source_hash(const char *s, size_t len)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < len; i++) {
        h ^= (unsigned char) s[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

static void *oxphp_pdo_ctor_source_key(zval *dsn)
{
    if (Z_TYPE_P(dsn) == IS_REFERENCE) dsn = Z_REFVAL_P(dsn);
    if (Z_TYPE_P(dsn) != IS_STRING) return NULL;

    const char *source = Z_STRVAL_P(dsn);
    if (strchr(source, ':') == NULL) {
        char alt_dsn[512];
        char *ini_dsn = NULL;
        snprintf(alt_dsn, sizeof(alt_dsn), "pdo.dsn.%s", source);
        if (cfg_get_string(alt_dsn, &ini_dsn) == SUCCESS) source = ini_dsn;
    }
    if (strncmp(source, "uri:", sizeof("uri:") - 1) == 0) return NULL;

    size_t len = strlen(source);
    const char *driver_end = strchr(source, ':');
    if (driver_end != NULL) {
        const char *next = strchr(driver_end + 1, ':');
        if (next != NULL) len = (size_t) (next - source);
    }
    return (void *) (uintptr_t) ((oxphp_pdo_ctor_source_hash(source, len) << 1) | 1);
}

/* Whether this fiber may go ahead with `key` — NULL meaning the wildcard — as far
 * as other fibers' constructors are concerned. */
static bool oxphp_pdo_ctor_gate_clear(oxphp_request_fiber *self, void *key)
{
    oxphp_request_fiber *any = oxphp_claim_owner(&oxphp_pdo_ctor_any);
    if (any != NULL && any != self) return false;
    if (key == NULL) return !oxphp_claim_tagged_held_by_other(self);

    oxphp_request_fiber *owner = oxphp_claim_owner(key);
    return owner == NULL || owner == self;
}

/* Whether these constructor options ask for a persistent connection, read the way
 * PDO reads them: a non-empty non-numeric string names a pool key, anything else
 * is a boolean. Nothing is converted — a value this cannot read is treated as
 * persistent, because being wrong that way costs one constructor a wait, while
 * being wrong the other way costs a connection. */
static bool oxphp_pdo_opts_persistent(zval *opts)
{
    if (opts == NULL) return false;
    if (Z_TYPE_P(opts) == IS_REFERENCE) opts = Z_REFVAL_P(opts);
    if (Z_TYPE_P(opts) != IS_ARRAY) return false;

    zval *attr = zend_hash_index_find_deref(Z_ARRVAL_P(opts), PDO_ATTR_PERSISTENT);
    if (attr == NULL) return false;

    switch (Z_TYPE_P(attr)) {
        case IS_NULL:
        case IS_FALSE:
            return false;
        case IS_TRUE:
            return true;
        case IS_LONG:
            return Z_LVAL_P(attr) != 0;
        case IS_DOUBLE:
            return Z_DVAL_P(attr) != 0.0;
        case IS_STRING:
            if (Z_STRLEN_P(attr) == 0) return false;
            if (!is_numeric_string(Z_STRVAL_P(attr), Z_STRLEN_P(attr), NULL, NULL, 0)) return true;
            return ZEND_STRTOL(Z_STRVAL_P(attr), NULL, 10) != 0;
        default:
            return true;
    }
}

/* Wait for the fiber ahead of us to finish its own persistent constructor.
 *
 * Its own wait rather than the one the client entry points use: what is waited
 * for here is not a connection, and that wait's messages name one — a command
 * that would land in someone's exchange, a client left to answer for itself.
 * Neither is what a constructor queueing behind a constructor is. The budget and
 * the poll are the same, because the reason for them is: a wait inside a request
 * is bounded by that request's own deadline.
 */
static oxphp_stream_claim_result oxphp_pdo_ctor_gate_await(oxphp_request_fiber *self, void *key)
{
    int64_t budget_ns = oxphp_claim_budget_ns();
    struct timespec started;
    clock_gettime(CLOCK_MONOTONIC, &started);

    uint64_t step_us = OXPHP_STREAM_CLAIM_POLL_US;
    for (;;) {
        int rc = oxphp_fiber_sleep_us(step_us);
        if (rc == OXPHP_FIBER_UNWIND) {
            /* Unwinding — see OXPHP_FIBER_UNWIND — the request is being torn
             * down, so return to PHP and add nothing of our own. The caller
             * returns on this the same way it does on a cancellation. */
            return OXPHP_CLAIM_THREW;
        }
        if (rc < 0) {
            oxphp_throw_exception("OxPHP\\Async\\AsyncException",
                                  "Async task cancelled", 0);
            return OXPHP_CLAIM_THREW;
        }
        if (rc > 0) {
            if (oxphp_pdo_ctor_gate_clear(self, key)) return OXPHP_CLAIM_OK;

            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t spent_ns = (int64_t)(now.tv_sec - started.tv_sec) * 1000000000
                               + (int64_t)(now.tv_nsec - started.tv_nsec);
            if (spent_ns < budget_ns) {
                step_us *= 2;
                if (step_us > OXPHP_STREAM_CLAIM_POLL_MAX_US) {
                    step_us = OXPHP_STREAM_CLAIM_POLL_MAX_US;
                }
                continue;
            }
        }

        /* Out of budget, or nothing to suspend into at all — a userland fiber
         * runs here, and blocking the thread would deadlock against the
         * constructor that needs it. (Where switching or parking is blocked, the
         * caller has refused before asking.) Both leave the constructor going
         * ahead unserialised, so both say the same thing. */
        {
            static __thread int64_t last_ns = 0;
            if (oxphp_contended_log_ready(&last_ns)) {
                oxphp_log_server("oxphp: built a persistent PDO connection without waiting for the "
                                 "fiber that was building one to the same data source on this worker — "
                                 "or, where one side's DSN is a uri: or not a string, to any data "
                                 "source — it did not finish in time, or this "
                                 "context cannot be suspended cooperatively. Both may end up with a "
                                 "connection of their own, and the one registered second replaces the "
                                 "first in the pool. That frees the first while a "
                                 "PDO object still points at it: the fiber reading on it is ended by a "
                                 "fatal, and the object left holding the freed handle can take the "
                                 "whole worker down when it is destroyed (logged at most once a second "
                                 "on this thread)");
            }
        }
        return OXPHP_CLAIM_REFUSED;
    }
}

/* What the persistent constructor now running on this fiber would write onto the
 * handle it adopts, for the rule below. Read off the options array before the
 * original handler runs and kept as plain numbers rather than as a pointer into
 * it: a bailout inside the constructor jumps over the restore, and a stale number
 * is a wrong answer while a stale pointer would be freed memory.
 *
 * Tagged with the fiber it was read for and stamped with the call that read it,
 * because saving and restoring around the original handler is a stack discipline
 * over a stretch the fiber can be taken off in — a `uri:` DSN opens a stream
 * before PDO reaches the pool at all. The tag is what stops the fiber that
 * resumes from reading another request's options as its own. The stamp is what
 * stops it from reading its own earlier ones: a constructor finishing inside that
 * window would otherwise put back the snapshot it found on the way in, which is
 * whatever ran last rather than what is running now — and one of its own,
 * restored under a later constructor of the same fiber, passes the tag. So the
 * slot is given back only while it still holds what this call put there. */
typedef struct {
    oxphp_request_fiber *fiber; /* whose constructor this was read for */
    uint64_t call;              /* which call of theirs read it */
    bool present;               /* a guarded constructor is running */
    bool only_stores;           /* every option it visits is stored on the handle, nothing more */
    zend_long auto_commit;      /* written whether asked for or not */
    zend_long error_mode;       /* same */
    bool has_case;
    zend_long desired_case;
    bool has_oracle_nulls;
    zend_long oracle_nulls;
    bool has_fetch_mode;
    zend_long fetch_mode;
} oxphp_pdo_ctor_writes;

static __thread oxphp_pdo_ctor_writes oxphp_pdo_ctor_now = {0};
static __thread uint64_t oxphp_pdo_ctor_calls = 0;

/* Read one option the way PDO's own writes read it, refusing anything that is not
 * already an integer or a bool. PDO converts; converting here as well would run
 * whatever a conversion emits twice, and a value this cannot read is a value this
 * cannot promise anything about. */
static bool oxphp_pdo_opt_long(zval *v, zend_long *out)
{
    if (v == NULL) return false;
    ZVAL_DEREF(v);
    switch (Z_TYPE_P(v)) {
        case IS_LONG:  *out = Z_LVAL_P(v);  return true;
        case IS_TRUE:  *out = 1;            return true;
        case IS_FALSE: *out = 0;            return true;
        default:       return false;
    }
}

static bool oxphp_pdo_opt_long_or(HashTable *opts, unsigned attr, zend_long defval, zend_long *out)
{
    zval *v = zend_hash_index_find(opts, attr);
    if (v == NULL) {
        *out = defval;
        return true;
    }
    return oxphp_pdo_opt_long(v, out);
}

/* Read what this constructor would write, so the rule below can be answered
 * against a handle this one has not seen yet.
 *
 * PDO does not stop at handing a pooled connection over. It writes auto_commit
 * and error_mode onto it from the options — with PDO's own defaults when they are
 * absent, so an options array naming nothing but the pool key still writes both —
 * and then runs every integer option through the same attribute setter on the
 * same handle. On a connection another fiber is using, all of that is that
 * fiber's, and none of it raises anything.
 *
 * Those writes divide in two, and only one half can be answered for. An option
 * PDO's own switch stores on the handle and returns from — the error mode, the
 * case folding, the null handling, the default fetch mode — writes a field and
 * does nothing else, so writing the value the field already holds is genuinely
 * nothing. Every other option is handed to the driver, which does what it likes
 * with it: on pdo_mysql PDO::ATTR_AUTOCOMMIT reaches mysql_autocommit(), which
 * can put a command on the wire; PDO::ATTR_STRINGIFY_FETCHES only reaches
 * mysqlnd's int_and_float_native, a field read once per decoded row; and a
 * driver-private attribute can do anything at all. Which of them does which is
 * the driver's to decide and not answerable from here, so the rule reads where an
 * option goes rather than what some driver does with it once it arrives.
 * pdo_mysql is the worked example of why that distinction has to be the rule: it
 * guards its autocommit call with `dbh->auto_commit ^ bval`, and the constructor
 * has already stored that same option into dbh->auto_commit before its options
 * loop runs, so an ordinary true or false sends nothing there — while an even
 * non-zero integer, stored into that one-bit field as 0 and read back by the
 * driver as true, does. Comparing values would call that pair neutral and let the
 * command land inside the holder's exchange, where a write the claim refuses
 * reads to the client as a server that has gone away — and a field the driver
 * keeps on the connection is no more answerable, since there is nothing on the
 * handle to compare it against. So an option that reaches the driver is not
 * answerable at any value and the adoption is refused outright.
 *
 * PDO::ATTR_PERSISTENT is in the options of every persistent constructor by
 * definition, and PDO's switch has no case for it, so it takes the driver path
 * like any attribute PDO does not know: PDO_DBH_CLEAR_ERR() and then
 * set_attribute. The driver call is answered by the shadow table below instead of
 * being forwarded. What is left of it is PDO_DBH_CLEAR_ERR(), which clears the
 * handle's error code and destroys the statement a failed query() parked on it —
 * nothing at all on a handle whose error state is clean, which is what the rule
 * checks, and the holder's to lose on one whose is not. */
static oxphp_pdo_ctor_writes oxphp_pdo_ctor_reads_opts(zval *opts)
{
    oxphp_pdo_ctor_writes w = {0};
    w.fiber = oxphp_current_fiber;
    if (opts == NULL) return w;
    if (Z_TYPE_P(opts) == IS_REFERENCE) opts = Z_REFVAL_P(opts);
    if (Z_TYPE_P(opts) != IS_ARRAY) return w;
    HashTable *ht = Z_ARRVAL_P(opts);

    w.present = true;
    w.only_stores = true;
    if (!oxphp_pdo_opt_long_or(ht, PDO_ATTR_AUTOCOMMIT, 1, &w.auto_commit) ||
        !oxphp_pdo_opt_long_or(ht, PDO_ATTR_ERRMODE, PDO_ERRMODE_EXCEPTION, &w.error_mode)) {
        w.only_stores = false;
        return w;
    }

    zend_ulong key;
    zend_string *str_key;
    zval *val;
    ZEND_HASH_FOREACH_KEY_VAL(ht, key, str_key, val) {
        /* PDO's own loop skips string keys, so they change nothing. */
        if (str_key != NULL) continue;
        switch (key) {
            case PDO_ATTR_PERSISTENT: /* the pool key itself; see above */
            case PDO_ATTR_ERRMODE:    /* carried in error_mode already */
                continue;
            case PDO_ATTR_CASE:
                w.has_case = oxphp_pdo_opt_long(val, &w.desired_case);
                if (w.has_case) continue;
                break;
            case PDO_ATTR_ORACLE_NULLS:
                w.has_oracle_nulls = oxphp_pdo_opt_long(val, &w.oracle_nulls);
                if (w.has_oracle_nulls) continue;
                break;
            case PDO_ATTR_DEFAULT_FETCH_MODE:
                w.has_fetch_mode = oxphp_pdo_opt_long(val, &w.fetch_mode);
                if (w.has_fetch_mode) continue;
                break;
            default:
                /* PDO_ATTR_STRINGIFY_FETCHES is here on purpose: PDO's switch does
                 * take it, but it calls the driver afterwards whatever the value.
                 * So is PDO_ATTR_STATEMENT_CLASS, which on a persistent handle
                 * raises rather than stores. */
                break;
        }
        w.only_stores = false;
        break;
    } ZEND_HASH_FOREACH_END();

    return w;
}

/* Whether adopting this pooled handle would leave it exactly as it is. */
static bool oxphp_pdo_adoption_is_neutral(pdo_dbh_t *dbh, const oxphp_pdo_ctor_writes *w)
{
    if (!w->only_stores) return false;

    /* The two writes PDO makes whether the options ask for them or not.
     * auto_commit is a single bit, and PDO stores its long straight into it. */
    if ((unsigned)(w->auto_commit & 1) != dbh->auto_commit) return false;
    if (w->error_mode != (zend_long) dbh->error_mode) return false;

    if (w->has_case && w->desired_case != (zend_long) dbh->desired_case) return false;
    if (w->has_oracle_nulls && w->oracle_nulls != (zend_long) dbh->oracle_nulls) return false;
    if (w->has_fetch_mode && w->fetch_mode != (zend_long) dbh->default_fetch_type) return false;

    /* Clean error state, so the trip PDO::ATTR_PERSISTENT makes through the
     * unknown-attribute path clears nothing the holder would miss. */
    if (dbh->query_stmt != NULL) return false;
    return strcmp(dbh->error_code, PDO_ERR_NONE) == 0;
}

/* One shadow method table per driver table, for the life of the process. The copy
 * differs from the driver's in one entry and carries no per-thread state, so
 * threads share it; it has to outlive every pooled handle pointing at it, and a
 * handle lives as long as its thread's pool does, so it is allocated once and
 * never given back. Few enough that a fixed set is the whole story: one entry per
 * PDO driver a process actually opens a persistent connection with. */
#define OXPHP_PDO_SHADOW_MAX 8
static struct {
    const struct pdo_dbh_methods *orig;
    struct pdo_dbh_methods shadow;
} oxphp_pdo_shadows[OXPHP_PDO_SHADOW_MAX];
static size_t oxphp_pdo_shadow_count = 0;
static pthread_mutex_t oxphp_pdo_shadow_lock = PTHREAD_MUTEX_INITIALIZER;

/* The driver table a shadow was copied from, or NULL if this handle carries no
 * shadow of ours. */
static const struct pdo_dbh_methods *oxphp_pdo_shadow_orig(const pdo_dbh_t *dbh)
{
    const struct pdo_dbh_methods *orig = NULL;
    pthread_mutex_lock(&oxphp_pdo_shadow_lock);
    for (size_t i = 0; i < oxphp_pdo_shadow_count; i++) {
        if (&oxphp_pdo_shadows[i].shadow == dbh->methods) {
            orig = oxphp_pdo_shadows[i].orig;
            break;
        }
    }
    pthread_mutex_unlock(&oxphp_pdo_shadow_lock);
    return orig;
}

/* PDO::ATTR_PERSISTENT reaches a driver at all only because PDO's own switch has
 * no case for it while the constructor puts every integer option through that
 * switch. Nothing is being asked of the driver by it — the value is the pool key
 * PDO has already used — so on a connection another fiber is using it is answered
 * here rather than forwarded, where a driver would be free to put something on
 * the wire inside that fiber's exchange. What PDO does with the answer is
 * nothing: a constructor's options ignore it, and `setAttribute(ATTR_PERSISTENT,
 * …)` from userland is refused by the drivers anyway. Every other attribute goes
 * to the driver as before — those arrive through claimed entry points, so the
 * caller already owns the connection. */
static bool oxphp_pdo_set_attribute(pdo_dbh_t *dbh, zend_long attr, zval *val)
{
    if (attr == PDO_ATTR_PERSISTENT) {
        oxphp_request_fiber *owner = oxphp_claim_owner(dbh);
        if (owner != NULL && owner != oxphp_current_fiber) return false;
    }

    const struct pdo_dbh_methods *orig = oxphp_pdo_shadow_orig(dbh);
    if (orig == NULL || orig->set_attribute == NULL) return false;
    return orig->set_attribute(dbh, attr, val);
}

/* Whether the connection under this handle belongs, for now, to a fiber other
 * than the one asking. A fiber holds a connection from its first claimed call on
 * it to the end of its request or task. Outside a fiber the current fiber is
 * NULL, so any holder at all is someone else. */
static bool oxphp_pdo_held_by_other(pdo_dbh_t *dbh)
{
    oxphp_request_fiber *owner = oxphp_claim_owner(dbh);
    return owner != NULL && owner != oxphp_current_fiber;
}

/* Where PDO's destructor, running here, says whose object it is destroying: the
 * running fiber's slot, or the thread's outside any fiber — where nothing
 * suspends, so one slot is enough. */
static __thread oxphp_pdo_teardown oxphp_pdo_teardown_outside;

static oxphp_pdo_teardown *oxphp_pdo_teardown_here(void)
{
    return oxphp_current_fiber != NULL ? &oxphp_current_fiber->pdo_teardown
                                       : &oxphp_pdo_teardown_outside;
}

/* PDO's object destructor calls the two methods below on a pooled handle without
 * asking which request the object belongs to. Before PHP 8.4.27 and 8.5.12 it
 * did not look at how many objects still share the handle either, so dropping
 * any one object reached the driver as if it were the last; those releases send
 * the rollback for the last object only, and still run the cleanup for every
 * one. That is harmless where every object on a handle belongs to one request,
 * as in a classic SAPI, and is not where requests share one: an object dropped
 * by one request would roll back the transaction another has open on the
 * connection, and run the driver's end-of-request cleanup under a request still
 * using it — pdo_mysql's frees the result the holder is parked reading, and
 * pdo_sqlite's unregisters the holder's SQL functions.
 *
 * So while a request or task holds the connection, the destructor reaches the
 * driver only for an object the holder was the last to have a use for — built
 * it, or made a claimed call through it since — and does so whichever fiber the
 * object is destroyed on. That last part matters as much as the first: the
 * cycle collector frees garbage on whatever fiber fills its buffer, and outside
 * every fiber between requests, and a holder's object freed there is still the
 * holder's to clean up; skipped, its transaction would stay open on the pooled
 * connection for whoever takes it next. Any other object is skipped rather than
 * put off: the state on the connection is the holder's, and the holder's own
 * objects still clean up after it — save a transaction another request or task
 * began past its wait for the holder, whose rollback goes by whose transaction it
 * is instead (oxphp_pdo_txn_is_dyings()). On a connection nobody holds, no object is
 * skipped for being someone else's. From PHP 8.4.27 and 8.5.12 on, how many
 * objects share the handle matters too: see oxphp_pdo_rollback_beside_others.
 *
 * Not covered: a holder parked inside a call through one of its objects while
 * another of its objects is freed elsewhere gets the cleanup under that call —
 * as it would with none of this. And an object of a request that has ended,
 * collected while another request holds the connection, is not the holder's: a
 * transaction it left open stays until a holder's object rolls back, with the
 * holder's own statements inside it — where without this the rollback would
 * have come at the collection instead, no sooner than the holder took over. */
static bool oxphp_pdo_teardown_is_holders(pdo_dbh_t *dbh)
{
    const oxphp_request_fiber *holder = oxphp_claim_owner(dbh);
    if (holder == NULL) return true;

    const oxphp_pdo_teardown *dying = oxphp_pdo_teardown_here();
    return dying->set && dying->fiber == holder && dying->fiber_id == holder->fiber_id;
}

/* Whether this rollback is PDO::rollBack() on this handle rather than the
 * destructor — the only two callers PDO has. Told apart by the running frame:
 * the method's own, on an object sharing this handle. Recognised by name and
 * class rather than by handler, because a call through a closure —
 * `$pdo->rollBack(...)`, Closure::fromCallable() — runs a copy of the function
 * whose handler is the closure trampoline, and a wrapper another extension put
 * on the method would hide ours the same way; the copy keeps name and class.
 * The destructor pushes no frame, so it sees whatever frame let go of the
 * object — which can be that method's, if the cycle collector runs inside it,
 * and then a rollback is sent that the caller had asked for anyway. */
static bool oxphp_pdo_called_by_rollback(pdo_dbh_t *dbh)
{
    const zend_execute_data *ex = EG(current_execute_data);
    return ex != NULL && ex->func != NULL && ex->func->type == ZEND_INTERNAL_FUNCTION
        && ex->func->common.scope != NULL && ex->func->common.function_name != NULL
        && zend_string_equals_literal_ci(ex->func->common.function_name, "rollback")
        && instanceof_function(ex->func->common.scope, php_pdo_get_dbh_ce())
        && Z_TYPE(ex->This) == IS_OBJECT
        && php_pdo_dbh_fetch_inner(Z_OBJ(ex->This)) == dbh;
}

/* Whether the transaction open on this handle is for the request or task whose
 * object is being destroyed to roll back. One a fiber began after its wait for the
 * holder gave up (see oxphp_db_take()) is that fiber's alone, whoever holds the
 * connection: nothing else may run inside it or end it, and a destructor cannot
 * wait for it. Any other is the holder's (oxphp_pdo_teardown_is_holders()). Both
 * the destructor's rollback and the one oxphp_pdo_rollback_beside_others() sends
 * go by this. An object whose request or task is not known has none of its own. */
static bool oxphp_pdo_txn_is_dyings(pdo_dbh_t *dbh, const oxphp_pdo_teardown *dying)
{
    const oxphp_request_fiber *txn = oxphp_claim_own_txn(dbh);
    if (txn == NULL) return oxphp_pdo_teardown_is_holders(dbh);
    return dying->set && dying->fiber == txn && dying->fiber_id == txn->fiber_id;
}

/* PDO::rollBack() goes to the driver when the caller holds the connection or
 * nobody does. With someone else holding it, the transaction open there is the
 * holder's, so nothing is sent and the call returns false; PDO then reports, by
 * the error mode, whatever error the shared handle already records, which can
 * be the holder's. Only code outside any fiber gets here that way: in a fiber
 * whose wait gave up, oxphp_db_take() refuses the call on a connection with the
 * holder's transaction open, and PDO itself refuses it on one without. What a
 * fiber does get here with is a transaction of its own, begun after such a wait
 * (oxphp_claim_set_own_txn()), and that one it rolls back. The destructor rolls
 * back only a transaction of the request or task whose object it destroys
 * (oxphp_pdo_txn_is_dyings()).
 *
 * The destructor ignores what it gets back and clears the handle's transaction
 * flag either way. For pdo_odbc and pdo_dblib that flag is the only record of
 * the transaction, so a skipped rollback would leave the holder's open on the
 * server with nothing on the handle saying so: its commit() would throw, its own
 * destructor would not roll back, and the pool would hand the open transaction to
 * whoever came next. So the flag is noted here and put back by
 * oxphp_pdo_persistent_shutdown, the next thing the destructor does — nothing
 * runs in between, PHP code included. */
static bool oxphp_pdo_rollback(pdo_dbh_t *dbh)
{
    if (oxphp_pdo_called_by_rollback(dbh)) {
        bool own = oxphp_current_fiber != NULL && oxphp_db_own_txn(oxphp_current_fiber, dbh);
        if (!own && oxphp_pdo_held_by_other(dbh)) return false;
    } else if (!oxphp_pdo_txn_is_dyings(dbh, oxphp_pdo_teardown_here())) {
        oxphp_pdo_teardown *dying = oxphp_pdo_teardown_here();
        dying->rollback_skipped = true;
        dying->in_txn = dbh->in_txn;
        return false;
    }

    const struct pdo_dbh_methods *orig = oxphp_pdo_shadow_orig(dbh);
    if (orig == NULL || orig->rollback == NULL) return false;
    return orig->rollback(dbh);
}

/* Installed on every guarded handle, the drivers without a cleanup of their own
 * included — it is where a skipped rollback's transaction flag is put back. PDO
 * calls this method from its destructor and from nowhere else. */
static void oxphp_pdo_persistent_shutdown(pdo_dbh_t *dbh)
{
    oxphp_pdo_teardown *dying = oxphp_pdo_teardown_here();
    if (dying->rollback_skipped) {
        dbh->in_txn = dying->in_txn;
        dying->rollback_skipped = false;
    }

    if (!oxphp_pdo_teardown_is_holders(dbh)) return;

    const struct pdo_dbh_methods *orig = oxphp_pdo_shadow_orig(dbh);
    if (orig != NULL && orig->persistent_shutdown != NULL) orig->persistent_shutdown(dbh);
}

/* PDO's own object handlers with the destructor wrapped, for the objects on a
 * guarded pooled handle. PDO has one handler table for all of them, driver
 * subclasses included. An object carrying some other — another extension's
 * swap — is left unwrapped, and its destruction then counts as nobody's: on a
 * held connection it skips both steps, even when it was the holder's. If the
 * first object seen carries such a table, every later one is left unwrapped. */
static zend_object_handlers oxphp_pdo_obj_handlers;
static const zend_object_handlers *oxphp_pdo_obj_orig = NULL;

/* Whether the running PHP holds the destructor's rollback back while other
 * objects share a pooled handle, as 8.4.27 and 8.5.12 on do. Asked of the library
 * at run time rather than of the headers at build time: an extension built
 * against an earlier patch release loads into a later one unchanged. */
static bool oxphp_pdo_engine_holds_rollback_back(void)
{
    unsigned int id = php_version_id();
    return id >= 80512 || (id >= 80427 && id < 80500);
}

/* Whether the request or task an object being destroyed belongs to keeps another
 * object on the same handle, through which it can go on with a transaction open
 * there. Kept means built by that request or task, or reached by a call of its
 * since, one let through past its wait for the holder included (`reach`): an
 * object an earlier request left in a static property counts
 * once such a call goes through it, so one that opens a transaction through a
 * local object and means to finish it through such a property loses it when the
 * local object goes.
 *
 * A fiber that holds nothing and has no transaction of its own recorded on the
 * connection cannot go on. Short of a statement prepared in an earlier request, a
 * call let through unclaimed — which records the transaction it opens
 * (oxphp_db_note_own_txn()) — or one made when the claim table could not grow, a
 * transaction is opened through a claimed call, and a fiber holds what it has
 * claimed to the end of its request or task; so one open on a connection nobody
 * holds is not its own unless recorded so. Code outside every fiber takes no
 * claims, so for it a connection nobody holds says nothing. */
static bool oxphp_pdo_owner_keeps_another(pdo_dbh_t *dbh, const oxphp_pdo_teardown *dying)
{
    if (!dying->set || oxphp_pdo_users == NULL) return false;
    if (dying->fiber != NULL && oxphp_claim_owner(dbh) == NULL) {
        const oxphp_request_fiber *txn = oxphp_claim_own_txn(dbh);
        if (txn == NULL || txn != dying->fiber || txn->fiber_id != dying->fiber_id) return false;
    }

    oxphp_pdo_user *entry;
    ZEND_HASH_FOREACH_PTR(oxphp_pdo_users, entry) {
        if (entry->dbh != dbh) continue;
        if ((entry->user.fiber == dying->fiber && entry->user.fiber_id == dying->fiber_id)
            || (entry->reach.set && entry->reach.fiber == dying->fiber
                && entry->reach.fiber_id == dying->fiber_id)) {
            return true;
        }
    } ZEND_HASH_FOREACH_END();
    return false;
}

/* PHP 8.4.27 and 8.5.12 hold the destructor's rollback back while other objects
 * share the pooled handle: the persistent list keeps one reference, and the rest
 * are taken to be the same script's, which goes on with the transaction through
 * them. Under a worker they are as often objects an earlier request left in a
 * static property, and the transaction of the request whose object went would
 * stay open on the connection for whoever takes it next. So the rollback is sent
 * here, ahead of PDO's destructor and the way PDO sent it before those releases,
 * for an object whose request or task the open transaction is for to roll back
 * (oxphp_pdo_txn_is_dyings()) and which keeps no other object on the handle. */
static void oxphp_pdo_rollback_beside_others(zend_object *obj, const oxphp_pdo_teardown *dying)
{
    if (!oxphp_pdo_engine_holds_rollback_back()) return;

    pdo_dbh_t *dbh = php_pdo_dbh_fetch_inner(obj);
    if (dbh == NULL || dbh->refcount <= 2 || dbh->driver_data == NULL
        || dbh->methods == NULL || dbh->methods->rollback == NULL) {
        return;
    }
    bool in_txn = dbh->methods->in_transaction != NULL ? dbh->methods->in_transaction(dbh)
                                                        : dbh->in_txn;
    if (!in_txn || !oxphp_pdo_txn_is_dyings(dbh, dying)
        || oxphp_pdo_owner_keeps_another(dbh, dying)) {
        return;
    }
    dbh->methods->rollback(dbh);
    dbh->in_txn = false;
}

/* Says whose object this is for the two methods above, which the destructor
 * calls first, and, from PHP 8.4.27 and 8.5.12 on, for the rollback sent ahead
 * of it. They can run PHP code — a warning from a failed rollback reaches the
 * application's error handler — and that code can drop another object here, so
 * the slot is put back as it was rather than cleared. A bailout out of the
 * destructor leaves it standing; every wrapped object sets it before the two
 * methods run, so only an unwrapped one could read it. */
static void oxphp_pdo_free_obj(zend_object *obj)
{
    oxphp_pdo_teardown *dying = oxphp_pdo_teardown_here();
    oxphp_pdo_teardown outer = *dying;
    *dying = oxphp_pdo_user_take(obj);
    oxphp_pdo_rollback_beside_others(obj, dying);
    oxphp_pdo_obj_orig->free_obj(obj);
    *dying = outer;
}

static bool oxphp_pdo_wrap_obj(zend_object *obj)
{
    if (obj->handlers == &oxphp_pdo_obj_handlers) return true;

    pthread_mutex_lock(&oxphp_pdo_shadow_lock);
    if (oxphp_pdo_obj_orig == NULL) {
        oxphp_pdo_obj_handlers = *obj->handlers;
        oxphp_pdo_obj_handlers.free_obj = oxphp_pdo_free_obj;
        oxphp_pdo_obj_orig = obj->handlers;
    }
    bool ours = (oxphp_pdo_obj_orig == obj->handlers);
    pthread_mutex_unlock(&oxphp_pdo_shadow_lock);

    if (ours) obj->handlers = &oxphp_pdo_obj_handlers;
    return ours;
}

static zend_result oxphp_pdo_check_liveness(pdo_dbh_t *dbh)
{
    /* Held by another fiber, or with a transaction or a call of another fiber's
     * that goes ahead without the claim recorded on it (oxphp_claim_blocker()):
     * alive, and not ours to ask. The ping is a command like any other, so sending
     * it here would land in the middle of that fiber's exchange — and PDO's answer
     * to a ping that cannot go is to drop the pooled connection and open another,
     * which leaves that fiber's reply alone but ends the sharing the application
     * asked for.
     *
     * Said only to a constructor that would leave the handle as it is. One that
     * would write to it is told the connection is dead, and PDO gives it a
     * connection of its own rather than letting it change one in use; the entry it
     * drops on the way is blanked rather than freed, and the gate keeps the
     * registration that follows from landing on a live one.
     *
     * With no options read for this fiber, this is not a constructor of ours — PDO
     * asks for a liveness check nowhere else, and a snapshot belonging to some
     * other fiber says nothing about this one — so nothing can be promised and the
     * sharing answer is not given.
     *
     * Outside a fiber none of this is said and the driver's ping runs as it always
     * did. Such a constructor holds no claim and cannot wait for one, and the
     * snapshot's fiber does not tell it apart from anything else: with no current
     * fiber that tag is NULL and matches every snapshot written outside a fiber
     * as well as its own, so an answer given here would hand a connection a
     * parked fiber is holding to code that cannot wait for it. The ping itself is
     * checked only at the socket. mysqlnd either refuses it from its own state,
     * when the holder's exchange moved the connection out of ready, or sends it;
     * while the holder is parked on this descriptor for its reply that write is
     * refused, and mysqlnd answers a failed write by closing the connection — the
     * holder's request fails with it instead of reading the ping's reply as its
     * own.
     *
     * None of it applies where nothing but the pool holds the handle, which is
     * usually a claim outliving the object it was taken for: a claim is given up at
     * the end of the request, an object can be dropped long before that, and such a
     * claim names a connection nobody can start a call on. Usually rather than
     * always — the claim taken below for the ping's own sake is on a connection
     * with a call in flight and no object yet, since PDO adopts only after the
     * check returns. Reaching this line while one of those stands takes a second
     * constructor past the gate that serialises them, by either of two routes:
     * that gate's own wait refused or spent, or the gate given up early, since a
     * constructor nested inside another on the same fiber takes it as its own and
     * clears it on the way out while the outer one is still inside PDO's. Neither
     * can be told apart from the common case here, and waiting for that one would
     * stall a constructor for the length of somebody else's request. The driver's
     * ping runs there as it always did — it is the only thing that notices a
     * connection that has really died, and answering in its place would cost more
     * here than a refusal costs PDO anywhere else, since
     * `pdbh->refcount--` takes the count to zero on a connection that is alive
     * while the entry it drops is only blanked, leaving it open with nothing left
     * that could ever close it. */
    oxphp_request_fiber *self = oxphp_current_fiber;
    if (self != NULL && oxphp_claim_blocker(dbh, self) != NULL && dbh->refcount > 1) {
        const oxphp_pdo_ctor_writes *w = &oxphp_pdo_ctor_now;
        if (w->present && w->fiber == self && oxphp_pdo_adoption_is_neutral(dbh, w)) {
            return SUCCESS;
        }

        static __thread int64_t last_ns = 0;
        if (oxphp_contended_log_ready(&last_ns)) {
            oxphp_log_server("oxphp: opened a second connection rather than share the pooled one "
                             "another fiber is using, because adopting it would not have left it as "
                             "it is. PDO writes a constructor's options onto the handle it adopts, "
                             "and on a connection in use those writes are the holder's — an error "
                             "mode or fetch mode changing under it, or, for an option the driver has "
                             "to be told about such as PDO::ATTR_AUTOCOMMIT or "
                             "PDO::ATTR_STRINGIFY_FETCHES, whatever that driver does with it, up to "
                             "a command sent inside its exchange. To share one connection, construct "
                             "it with the same values everywhere and with no option the driver has to "
                             "be told about (logged at most once a second on this thread)");
        }
        return FAILURE;
    }

    const struct pdo_dbh_methods *orig = oxphp_pdo_shadow_orig(dbh);

    /* No original to consult — unreachable, since this function is only ever
     * installed together with its entry. Answering "alive" is the harmless half
     * of being wrong: a dead connection reports itself on its first query, while
     * a live one reported dead is dropped from under whoever is using it. */
    if (orig == NULL || orig->check_liveness == NULL) return SUCCESS;

    /* The ping is going on the wire, so it is claimed like every other command on
     * this connection — and it is the one command on it that nothing else claims
     * for us. PDO asks for it from inside the constructor, straight through the
     * driver's method table, so it passes through none of the hooked entry points
     * that take the claim; and it is asked for in the state a pooled connection
     * spends most of its life in, live and held by nobody, because a claim runs
     * from a request's first query to the end of that request.
     *
     * Unclaimed, the ping's reply parks this fiber inside a socket read with
     * nothing standing in front of the connection: a query arriving from another
     * request finds it free, takes it, and writes into the middle of the exchange.
     * The socket refuses that write, and for mysqlnd a refused write is not a
     * failed call — it marks the connection gone and closes it, after which every
     * command on it is answered "server has gone away" from that state alone,
     * without touching the wire, for as long as anything holds the handle. An
     * application keeping one connection per worker never gets it back.
     *
     * Claimed, that query waits for the ping instead, inside the same bounded wait
     * every other contended call uses. Given up only where it was taken: a claim
     * already this fiber's belongs to the request, not to this call, and forgetting
     * it here would leave the rest of that request unguarded. Nothing else can have
     * taken this key in between — every acquirer of a pdo_dbh_t key records the
     * claim only after finding it free or its own — so the release needs no owner
     * check of its own; that is an invariant of the acquirers, and a new one that
     * broke it would have to give this its own check back. One held by another
     * fiber is left alone — this is only reached with no live object on the
     * connection, where the claim has almost always outlived the object it was
     * taken for; the block above says what the exception is and why it is not
     * waited on. A bailout out of the driver skips the release, and the claim is
     * then given up at the end of the request like any other. Not taken over a
     * recorded transaction either: forgetting the claim erases the entry, and the
     * record with it, and the record already holds every other call off. */
    bool claimed = (self != NULL && oxphp_claim_owner(dbh) == NULL
                    && oxphp_claim_own_txn(dbh) == NULL && oxphp_claim_acquire(dbh, self));

    zend_result live = orig->check_liveness(dbh);

    if (claimed) oxphp_claim_forget(dbh);

    return live;
}

/* Put the shadow table on a pooled handle, so the next constructor's liveness
 * check goes through the rule above. On the handle rather than on the driver,
 * because the driver's own table is shared by every connection it opens, is
 * const, and is not ours to change.
 *
 * Installed whether or not the driver has a liveness check of its own. A driver
 * that has none — pdo_sqlite and pdo_dblib are the two in the tree — is the case
 * that needs the rule most rather than least: PDO asks nothing at all before
 * handing a pooled connection over, so a constructor's options are written onto a
 * handle another fiber is using with nothing in between. The rule answers "alive"
 * where there is no original to consult, so a connection nobody is using is
 * adopted exactly as it was before. */
static void oxphp_pdo_install_shadow(pdo_dbh_t *dbh)
{
    if (dbh == NULL || !dbh->is_persistent || dbh->methods == NULL) return;
    if (dbh->methods->check_liveness == oxphp_pdo_check_liveness) return;

    const struct pdo_dbh_methods *shadow = NULL;
    bool full = false;

    pthread_mutex_lock(&oxphp_pdo_shadow_lock);
    for (size_t i = 0; i < oxphp_pdo_shadow_count; i++) {
        if (oxphp_pdo_shadows[i].orig == dbh->methods) {
            shadow = &oxphp_pdo_shadows[i].shadow;
            break;
        }
    }
    if (shadow == NULL) {
        if (oxphp_pdo_shadow_count < OXPHP_PDO_SHADOW_MAX) {
            size_t i = oxphp_pdo_shadow_count;
            oxphp_pdo_shadows[i].orig = dbh->methods;
            oxphp_pdo_shadows[i].shadow = *dbh->methods;
            oxphp_pdo_shadows[i].shadow.check_liveness = oxphp_pdo_check_liveness;
            /* A driver with no setter of its own keeps none: PDO's unknown-attribute
             * path checks for one and goes to its failure branch before it clears
             * the handle's error state, which is one less thing to answer for. */
            if (dbh->methods->set_attribute != NULL) {
                oxphp_pdo_shadows[i].shadow.set_attribute = oxphp_pdo_set_attribute;
            }
            /* Likewise only where the driver has one. The end-of-request cleanup
             * is installed regardless — see oxphp_pdo_persistent_shutdown. */
            if (dbh->methods->rollback != NULL) {
                oxphp_pdo_shadows[i].shadow.rollback = oxphp_pdo_rollback;
            }
            oxphp_pdo_shadows[i].shadow.persistent_shutdown = oxphp_pdo_persistent_shutdown;
            oxphp_pdo_shadow_count = i + 1;
            shadow = &oxphp_pdo_shadows[i].shadow;
        } else {
            full = true;
        }
    }
    pthread_mutex_unlock(&oxphp_pdo_shadow_lock);

    if (full) {
        /* More PDO drivers opening persistent connections than there is room for.
         * The connection works; what it loses is the rule above, so say so once
         * rather than leave a silently unprotected handle. */
        static atomic_flag warned = ATOMIC_FLAG_INIT;
        if (!atomic_flag_test_and_set(&warned)) {
            oxphp_log_server("oxphp: too many PDO drivers with persistent connections to guard them "
                             "all; a pooled connection opened through this driver is handed to the "
                             "next constructor the way PDO hands it over — pinged while another "
                             "fiber is mid-exchange on it and so read as dead and replaced rather "
                             "than shared, or, where the driver has no ping of its own, adopted and "
                             "written to while that fiber is using it");
        }
        return;
    }

    if (shadow != NULL) dbh->methods = shadow;
}

/* The body PDO::__construct and PDO::connect() share. `built` is where the object
 * PDO makes ends up — ZEND_THIS for the constructor, the return value for
 * connect() — and is read only after the original has run. */
static void oxphp_pdo_construct_guarded(zif_handler orig, zval *built,
                                        INTERNAL_FUNCTION_PARAMETERS)
{
    oxphp_request_fiber *self = oxphp_current_fiber;
    /* Read without touching it: the original handler is still the one that
     * validates and consumes the arguments. */
    zval *opts = ZEND_NUM_ARGS() >= 4 ? ZEND_CALL_ARG(execute_data, 4) : NULL;
    void *gate = NULL;

    if (self != NULL && oxphp_pdo_opts_persistent(opts)) {
        /* Argument 1 exists: the options above are argument 4. */
        void *key = oxphp_pdo_ctor_source_key(ZEND_CALL_ARG(execute_data, 1));
        void *take = key != NULL ? key : (void *) &oxphp_pdo_ctor_any;
        bool ours = oxphp_pdo_ctor_gate_clear(self, key);

        /* Where switching or parking is blocked, the fiber ahead is parked on this
         * thread and cannot finish before this code returns, so a wait only
         * spends the budget, and going ahead is the race in the pool the gate
         * exists to prevent. */
        if (!ours && oxphp_in_oxphp_fiber() == OXPHP_IN_FIBER_PARK_REFUSED) {
            oxphp_throw_exception(
                "PDOException",
                "persistent connection not built: another fiber on this worker is inside "
                "a persistent constructor this one has to wait for, and the code running "
                "here cannot be suspended, so it can neither wait nor go ahead",
                0);
            return;
        }

        if (!ours) {
            switch (oxphp_pdo_ctor_gate_await(self, key)) {
                case OXPHP_CLAIM_THREW:
                    return; /* cancelled; the exception is already pending */
                case OXPHP_CLAIM_OK:
                    ours = true;
                    break;
                default:
                    /* Gave up: out of budget, or inside a Fiber the application
                     * started, where no wait can help either. Not refused as
                     * above: out of budget, that would fail this request for the
                     * stall of the one ahead, and a Fiber is where an application
                     * on a scheduler of its own builds every connection, where
                     * the callbacks above are an odd place to build one. The
                     * constructor goes ahead unserialised. A key another fiber
                     * holds is left with it, since that fiber is still inside its
                     * own constructor and still has to be able to release it. Its
                     * own key is taken if nobody holds it — the wait may have
                     * been for the wildcard or, for the wildcard, for some other
                     * source — so that constructors arriving after it still
                     * queue behind it rather than join it. */
                    {
                        oxphp_request_fiber *owner = oxphp_claim_owner(take);
                        ours = (owner == NULL || owner == self);
                    }
                    break;
            }
        }

        /* Checked and taken with nothing in between that could suspend, so no
         * other fiber's constructor can come between the two. Failure means the
         * claim table could not grow, which the socket path already reports; the
         * constructor goes ahead either way. */
        if (ours && oxphp_claim_acquire(take, self)) gate = take;
    }

    uint64_t call = ++oxphp_pdo_ctor_calls;
    oxphp_pdo_ctor_writes prev = oxphp_pdo_ctor_now;
    oxphp_pdo_ctor_now = oxphp_pdo_ctor_reads_opts(opts);
    oxphp_pdo_ctor_now.call = call;
    orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    /* Only what this call put there is this call's to take back. Anything else in
     * the slot was written by a constructor that started later and has not
     * finished — on this fiber, nested inside this one, or on another fiber this
     * one was suspended for — and putting an older snapshot over it would answer
     * that constructor with options that are not its own. Left alone, it is
     * cleared by whoever wrote it. */
    if (oxphp_pdo_ctor_now.call == call) oxphp_pdo_ctor_now = prev;

    /* A bailout inside the constructor jumps over this, and over the install
     * below. What it leaves in the slot is read by no one: every constructor
     * writes its own snapshot on the way in, and a liveness check is asked for
     * nowhere else. The gate is released at the end of the request either way —
     * every claim this fiber holds is — so what a bailout costs is the rest of
     * that one request's unwind, during which another constructor waits. */
    if (gate != NULL) oxphp_claim_forget(gate);

    if (built != NULL && Z_TYPE_P(built) == IS_OBJECT) {
        zend_object *obj = Z_OBJ_P(built);
        pdo_dbh_t *dbh = php_pdo_dbh_fetch_inner(obj);
        oxphp_pdo_install_shadow(dbh);
        /* On a guarded handle, the object is this request's until a claimed
         * call through it says otherwise. */
        if (dbh != NULL && dbh->methods != NULL
            && dbh->methods->check_liveness == oxphp_pdo_check_liveness
            && oxphp_pdo_wrap_obj(obj)) {
            oxphp_pdo_user_set(obj, self, true);
        }
    }
}
#endif

static zif_handler oxphp_db_orig_pdo_ctor = NULL;
static zif_handler oxphp_db_orig_pdo_connect = NULL;

static ZEND_NAMED_FUNCTION(oxphp_db_hook_pdo_ctor)
{
#ifdef OXPHP_HAVE_PDO_HEADERS
    oxphp_pdo_construct_guarded(oxphp_db_orig_pdo_ctor, ZEND_THIS,
                                INTERNAL_FUNCTION_PARAM_PASSTHRU);
#else
    oxphp_db_orig_pdo_ctor(INTERNAL_FUNCTION_PARAM_PASSTHRU);
#endif
}

static ZEND_NAMED_FUNCTION(oxphp_db_hook_pdo_connect)
{
#ifdef OXPHP_HAVE_PDO_HEADERS
    oxphp_pdo_construct_guarded(oxphp_db_orig_pdo_connect, return_value,
                                INTERNAL_FUNCTION_PARAM_PASSTHRU);
#else
    oxphp_db_orig_pdo_connect(INTERNAL_FUNCTION_PARAM_PASSTHRU);
#endif
}

static ZEND_NAMED_FUNCTION(oxphp_db_hook_pdo_getattr)
{
    if (oxphp_pdo_attr_call_is_local(execute_data, false)) {
        oxphp_db_orig_pdo_getattr(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        return;
    }
    oxphp_db_guarded_call(oxphp_db_orig_pdo_getattr, false, true,
                          INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static ZEND_NAMED_FUNCTION(oxphp_db_hook_pdo_setattr)
{
    if (oxphp_pdo_attr_call_is_local(execute_data, true)) {
        oxphp_db_orig_pdo_setattr(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        return;
    }
    oxphp_db_guarded_call(oxphp_db_orig_pdo_setattr, false, true,
                          INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

struct oxphp_db_hook {
    const char *cls;      /* NULL for a plain function */
    const char *name;
    zif_handler hook;
    zif_handler *orig;
};

static const struct oxphp_db_hook oxphp_db_hooks[] = {
#define OXPHP_DB_ROW(id, cls, name, arg1, pdo) \
    { (cls), (name), oxphp_db_hook_##id, &oxphp_db_orig_##id },
    OXPHP_DB_ENTRIES(OXPHP_DB_ROW)
#undef OXPHP_DB_ROW
    { "pdo", "getattribute", oxphp_db_hook_pdo_getattr, &oxphp_db_orig_pdo_getattr },
    { "pdo", "setattribute", oxphp_db_hook_pdo_setattr, &oxphp_db_orig_pdo_setattr },
    /* Not calls on a connection but the two that reach the pool of them: which
     * connection a persistent constructor ends up on is decided inside these. */
    { "pdo", "__construct", oxphp_db_hook_pdo_ctor, &oxphp_db_orig_pdo_ctor },
    { "pdo", "connect", oxphp_db_hook_pdo_connect, &oxphp_db_orig_pdo_connect },
};

/* Point every internal copy of one method's handler at `to`, wherever a class
 * inheriting from `base` holds one, and report how many were changed.
 *
 * The copies are the reason this is not a single assignment. Internal-class
 * inheritance duplicates the whole zend_internal_function struct
 * (zend_duplicate_internal_function in Zend/zend_inheritance.c), so a subclass
 * registered before this runs — PHP 8.4 registers Pdo\Mysql and its siblings in
 * pdo_mysql's own module startup, and module startup order is not fixed relative
 * to ours — carries its own handler field that patching PDO does not reach.
 * Classes declared afterwards are fine either way: they copy whatever the parent
 * has at that point, which is the hook.
 *
 * Matching on the handler value is what keeps this to copies of THIS function: a
 * subclass that overrides the method with an implementation of its own has a
 * different handler and must keep it. */
static uint32_t oxphp_retarget_inherited(zend_class_entry *base, const char *method,
                                         zif_handler from, zif_handler to)
{
    uint32_t changed = 0;
    zend_class_entry *sub;

    ZEND_HASH_FOREACH_PTR(CG(class_table), sub) {
        if (sub == NULL || sub == base) continue;
        if (sub->type != ZEND_INTERNAL_CLASS) continue;
        if (!instanceof_function(sub, base)) continue;

        zend_function *fn = zend_hash_str_find_ptr(&sub->function_table, method, strlen(method));
        if (fn != NULL && fn->type == ZEND_INTERNAL_FUNCTION
            && fn->internal_function.handler == from) {
            fn->internal_function.handler = to;
            changed++;
        }
    } ZEND_HASH_FOREACH_END();

    return changed;
}

/* Swap one method handler in a class's own function table and in every internal
 * subclass that inherited a copy of it. A missing class is not an error and not
 * logged: PDO, pdo_mysql and mysqli are optional extensions, and a build without
 * one simply has nothing to guard there. A class that IS there without the method
 * we expect is different — it means this table no longer matches the extension —
 * and that is reported, because a silently unguarded entry point looks exactly
 * like a guarded one until data crosses between requests. */
static bool oxphp_hook_method_swap(const char *cls, const char *method,
                                   zif_handler hook, zif_handler *orig_out)
{
    zend_class_entry *ce = zend_hash_str_find_ptr(CG(class_table), cls, strlen(cls));
    if (ce == NULL) return false;

    zend_function *fn = zend_hash_str_find_ptr(&ce->function_table, method, strlen(method));
    if (fn == NULL || fn->type != ZEND_INTERNAL_FUNCTION) {
        char msg[240];
        snprintf(msg, sizeof(msg),
                 "oxphp: %s::%s is not an internal method in this build, so calls to it are not "
                 "kept apart between concurrent fibers sharing one connection", cls, method);
        oxphp_log_server(msg);
        return false;
    }

    zif_handler orig = fn->internal_function.handler;
    *orig_out = orig;
    fn->internal_function.handler = hook;
    (void) oxphp_retarget_inherited(ce, method, orig, hook);
    return true;
}

static void oxphp_hook_method_restore(const char *cls, const char *method, zif_handler orig)
{
    if (orig == NULL) return;

    zend_class_entry *ce = zend_hash_str_find_ptr(CG(class_table), cls, strlen(cls));
    if (ce == NULL) return;

    zend_function *fn = zend_hash_str_find_ptr(&ce->function_table, method, strlen(method));
    if (fn != NULL && fn->type == ZEND_INTERNAL_FUNCTION) {
        zif_handler hook = fn->internal_function.handler;
        fn->internal_function.handler = orig;
        (void) oxphp_retarget_inherited(ce, method, hook, orig);
    }
}

/* Defined below, next to the rest of the phpredis handling. */
static void oxphp_hook_redis_entries(void);
static void oxphp_restore_redis_entries(void);

/* The client classes with entry points of their own, and which of them existed when
 * the hooks went in — the second is what tells a class that turned up late apart
 * from one whose methods did not match, which is reported per method at the time. */
static const char *const oxphp_db_guarded_classes[] = {"pdo", "mysqli", "redis"};
static bool oxphp_db_class_seen[sizeof(oxphp_db_guarded_classes)
                                / sizeof(*oxphp_db_guarded_classes)];

static void oxphp_hook_db_entries(void)
{
    for (size_t i = 0; i < sizeof(oxphp_db_guarded_classes) / sizeof(*oxphp_db_guarded_classes);
         i++) {
        const char *cls = oxphp_db_guarded_classes[i];
        oxphp_db_class_seen[i] =
            zend_hash_str_find_ptr(CG(class_table), cls, strlen(cls)) != NULL;
    }

    for (size_t i = 0; i < sizeof(oxphp_db_hooks) / sizeof(oxphp_db_hooks[0]); i++) {
        const struct oxphp_db_hook *h = &oxphp_db_hooks[i];
        if (h->cls != NULL) {
            oxphp_hook_method_swap(h->cls, h->name, h->hook, h->orig);
        } else {
            oxphp_hook_swap(h->name, strlen(h->name), h->hook, h->orig);
        }
    }

    oxphp_hook_redis_entries();

#ifndef OXPHP_HAVE_PDO_HEADERS
    /* Said once, at startup, rather than per call: without PDO's headers a claim
     * can only name the PDO object, and one persistent connection reached through
     * several objects is then several keys that never collide. */
    if (zend_hash_str_find_ptr(CG(class_table), "pdo", sizeof("pdo") - 1) != NULL) {
        oxphp_log_server("oxphp: built without PDO's headers, so a claim on a PDO connection names "
                         "the PDO object rather than the connection itself; a connection opened "
                         "with PDO::ATTR_PERSISTENT and reached through more than one object is "
                         "not kept apart between concurrent fibers");
    }
#endif
}

/* ── phpredis, hooked wholesale ──────────────────────────────
 *
 * PDO and mysqli have a short list of calls that begin an exchange, so they are
 * named one at a time. phpredis does not: every one of its two hundred-odd methods
 * sends its own command, and a name left out of a list would be a command with no
 * guard on it and nothing to say so. So every internal method of the Redis class
 * is wrapped except the ones that never reach the wire, and each call finds its
 * original by name — by name rather than by function pointer, because a userland
 * subclass inherits a copy that is a different struct with the same name.
 *
 * Redis only, not RedisCluster or RedisArray: keying originals by name is sound
 * exactly while one name means one implementation, and those classes bring names
 * of their own with different handlers. They keep the socket-level answer, which
 * is a refusal in the window where a command would otherwise land mid-exchange. */
static HashTable oxphp_redis_origs;
static bool oxphp_redis_hooked = false;

/* Methods that must not take the connection: they never reach the wire, or they
 * are what an application calls to find out whether it can, or they run on an
 * object no other fiber can be in the middle of using — a constructor's object has
 * no other referent yet, and a destructor's is being freed, so a wait in either
 * would suspend inside object lifecycle for a conflict that cannot exist.
 *
 * connect/pconnect are deliberately NOT here: they do reach the wire, and one
 * called on an object another fiber is mid-exchange on replaces the socket under
 * it, which is the same defect as sending a command into that exchange. */
static const char *const oxphp_redis_local[] = {
    "__construct", "__destruct",
    "isConnected", "getLastError", "clearLastError", "getOption", "setOption",
    "getHost", "getPort", "getDbNum", "getTimeout", "getReadTimeout",
    /* Counters the client keeps for itself. Measured rather than assumed: with a
     * connection of their own they move no bytes, while serverName() — which reads
     * like their neighbour — sends and is therefore not here. */
    "getTransferredBytes", "clearTransferredBytes",
    "getPersistentID", "getAuth", "getMode", "_prefix", "_serialize",
    "_unserialize", "_pack", "_unpack", "_compress", "_uncompress",
};

/* Redis object → the persistent id phpredis registers its stream under when
 * connection pooling is off, for the objects opened persistently with arguments
 * the id can be built from. Weakly keyed, so an entry goes in its object's own
 * destruction; in the request's arena, like the cURL tables. */
static __thread HashTable *oxphp_redis_binds = NULL;

/* The same for an object the constructor configured and nothing has connected
 * yet: whether it is bound under the id is up to the pooling setting its first
 * command connects under — see oxphp_redis_settle(). */
static __thread HashTable *oxphp_redis_unconnected = NULL;

static void oxphp_redis_bind_dtor(zval *zv)
{
    zend_string_release(Z_PTR_P(zv));
}

/* Takes `id`; NULL drops the object's entry. */
static void oxphp_redis_put(HashTable **table, zend_object *obj, zend_string *id)
{
    if (*table == NULL) {
        if (id == NULL) return;
        ALLOC_HASHTABLE(*table);
        zend_hash_init(*table, 8, NULL, oxphp_redis_bind_dtor, 0);
    }
    /* zend_weakrefs_hash_add() does not replace an entry. */
    (void) zend_weakrefs_hash_del(*table, obj);
    if (id != NULL) (void) zend_weakrefs_hash_add_ptr(*table, obj, id);
}

/* Before the executor frees the objects, for the reason oxphp_curl_members_destroy()
 * gives. */
static void oxphp_redis_table_destroy(HashTable **table)
{
    if (*table == NULL) return;

    zend_ulong key;
    ZEND_HASH_FOREACH_NUM_KEY(*table, key) {
        zend_weakrefs_hash_del(*table, zend_weakref_key_to_object(key));
    } ZEND_HASH_FOREACH_END();
    zend_hash_destroy(*table);
    FREE_HASHTABLE(*table);
    *table = NULL;
}

static void oxphp_redis_binds_destroy(void)
{
    oxphp_redis_table_destroy(&oxphp_redis_binds);
    oxphp_redis_table_destroy(&oxphp_redis_unconnected);
}

/* The id redis_sock_connect_impl() (library.c, phpredis 6.3.0 and develop) gives a
 * persistent stream when pooling is off, from the same inputs and by the same
 * steps. The id is the whole of what makes two objects share a stream, so a step
 * missed here is two objects on one connection that never wait for each other. */
static zend_string *oxphp_redis_persistent_id(const char *address, int port, double timeout,
                                              const char *pid, bool tls)
{
    char host[1024], scheme[8];
    const char *pos = strstr(address, "://");
    if (pos == NULL) {
        strcpy(scheme, tls ? "ssl" : "tcp");
    } else {
        snprintf(scheme, sizeof(scheme), "%.*s", (int) (pos - address), address);
        address = pos + sizeof("://") - 1;
    }

    if (address[0] == '/' && port < 1) {
        snprintf(host, sizeof(host), "unix://%s", address);
    } else {
        if (port == 0) port = 6379;
        bool bracket = false;
#ifdef HAVE_IPV6
        bracket = strchr(address, ':') != NULL && strchr(address, '[') == NULL;
#endif
        snprintf(host, sizeof(host), bracket ? "%s://[%s]:%d" : "%s://%s:%d", scheme, address,
                 port);
    }

    /* strpprintf(), as phpredis does, decimal point included: %f takes it from the
     * locale. An id built before setlocale() changes it names nothing phpredis
     * registers after that. */
    return pid != NULL ? strpprintf(0, "phpredis:%s:%s", host, pid)
                       : strpprintf(0, "phpredis:%s:%f", host, timeout);
}

/* The id for a pconnect()/popen() call, from its arguments as redis_connect()
 * reads them. A numeric string is read as ZPP reads it, since that conversion is
 * plain parsing and a port taken from the environment arrives as one; a port only
 * when written as a whole number. NULL for an argument ZPP would convert in any
 * other way: a host that is not a string would run its __toString() a second
 * time. */
static zend_string *oxphp_redis_pconnect_id(zend_execute_data *execute_data)
{
    uint32_t argc = ZEND_NUM_ARGS();
    if (argc < 1) return NULL;

    zval *zhost = ZEND_CALL_ARG(execute_data, 1);
    if (Z_TYPE_P(zhost) != IS_STRING) return NULL;

    zend_long port = -1;
    if (argc >= 2) {
        zval *zv = ZEND_CALL_ARG(execute_data, 2);
        if (Z_TYPE_P(zv) == IS_LONG) {
            port = Z_LVAL_P(zv);
        } else if (Z_TYPE_P(zv) != IS_STRING
                   || is_numeric_string(Z_STRVAL_P(zv), Z_STRLEN_P(zv), &port, NULL, false)
                          != IS_LONG) {
            return NULL;
        }
    }

    double timeout = 0.0;
    if (argc >= 3) {
        zval *zv = ZEND_CALL_ARG(execute_data, 3);
        zend_long ltimeout;
        if (Z_TYPE_P(zv) == IS_DOUBLE) {
            timeout = Z_DVAL_P(zv);
        } else if (Z_TYPE_P(zv) == IS_LONG) {
            timeout = (double) Z_LVAL_P(zv);
        } else if (Z_TYPE_P(zv) != IS_STRING) {
            return NULL;
        } else {
            switch (is_numeric_string(Z_STRVAL_P(zv), Z_STRLEN_P(zv), &ltimeout, &timeout, false)) {
            case IS_LONG: timeout = (double) ltimeout; break;
            case IS_DOUBLE: break;
            default: return NULL;
            }
        }
    }

    const char *pid = NULL;
    if (argc >= 4) {
        zval *zv = ZEND_CALL_ARG(execute_data, 4);
        if (Z_TYPE_P(zv) == IS_STRING) {
            pid = Z_STRVAL_P(zv);
        } else if (Z_TYPE_P(zv) != IS_NULL) {
            return NULL;
        }
    }

    /* TLS when the context carries a "stream" array, looked up without
     * dereferencing, as redis_sock_set_context_zval() takes it. */
    bool tls = false;
    if (argc >= 7) {
        zval *zv = ZEND_CALL_ARG(execute_data, 7);
        if (Z_TYPE_P(zv) == IS_ARRAY) {
            zval *stream = zend_hash_str_find(Z_ARRVAL_P(zv), "stream", sizeof("stream") - 1);
            tls = stream != NULL && Z_TYPE_P(stream) == IS_ARRAY;
        } else if (Z_TYPE_P(zv) != IS_NULL) {
            return NULL;
        }
    }

    const char *host = Z_STRVAL_P(zhost);
    size_t host_len = Z_STRLEN_P(zhost);
    bool af_unix = (host_len > 0 && host[0] == '/')
        || (host_len > 6 && (strncasecmp(host, "unix://", sizeof("unix://") - 1) == 0
                             || strncasecmp(host, "file://", sizeof("file://") - 1) == 0));
    if (port == -1 && !af_unix) port = 6379;

    return oxphp_redis_persistent_id(host, (int) port, timeout, pid, tls);
}

/* The id for an object the constructor configured, from its options as
 * redis_sock_configure() reads them, which connects lazily inside the first
 * command. NULL when it is not persistent. Only called once the constructor has
 * returned without an exception, so every option it reads has the type
 * redis_sock_configure() accepted. */
static zend_string *oxphp_redis_ctor_id(zend_execute_data *execute_data)
{
    if (ZEND_NUM_ARGS() < 1) return NULL;
    zval *opts = ZEND_CALL_ARG(execute_data, 1);
    if (Z_TYPE_P(opts) != IS_ARRAY) return NULL;

    const char *host = "127.0.0.1";
    zend_long port = 6379;
    double timeout = 0.0;
    const char *pid = NULL;
    bool persistent = false, tls = false;

    zend_string *zkey;
    zval *val;
    ZEND_HASH_FOREACH_STR_KEY_VAL(Z_ARRVAL_P(opts), zkey, val) {
        if (zkey == NULL) continue;
        ZVAL_DEREF(val);
        if (zend_string_equals_literal_ci(zkey, "host")) {
            if (Z_TYPE_P(val) != IS_STRING) return NULL;
            host = Z_STRVAL_P(val);
        } else if (zend_string_equals_literal_ci(zkey, "port")) {
            if (Z_TYPE_P(val) != IS_LONG) return NULL;
            port = Z_LVAL_P(val);
        } else if (zend_string_equals_literal_ci(zkey, "connectTimeout")) {
            if (Z_TYPE_P(val) != IS_LONG && Z_TYPE_P(val) != IS_DOUBLE) return NULL;
            timeout = zval_get_double(val);
        } else if (zend_string_equals_literal_ci(zkey, "persistent")) {
            if (Z_TYPE_P(val) == IS_STRING) {
                pid = Z_STRVAL_P(val);
                persistent = true;
            } else {
                persistent = zend_is_true(val);
            }
        } else if (zend_string_equals_literal_ci(zkey, "ssl")) {
            if (Z_TYPE_P(val) != IS_ARRAY) return NULL;
            tls = true;
        }
    } ZEND_HASH_FOREACH_END();

    return persistent ? oxphp_redis_persistent_id(host, (int) port, timeout, pid, tls) : NULL;
}

/* The stream registered under `id`, or else `obj`. A stream is the key the socket
 * level claims it by, so a call through any object on it waits for an exchange
 * started through another — including one started by the call that connected it,
 * before that call's own key could name the stream. Looked up on every call rather
 * than kept: phpredis closes the stream on an error and the next connect registers
 * a new one under the same id. */
static void *oxphp_redis_id_key(zend_string *id, zend_object *obj)
{
    if (id != NULL) {
        zend_resource *le = zend_hash_find_ptr(&EG(persistent_list), id);
        if (le != NULL && le->type == php_file_le_pstream() && le->ptr != NULL) return le->ptr;
    }
    return obj;
}

static void *oxphp_redis_conn_key(zend_object *obj)
{
    if (obj == NULL) return NULL;
    zend_string *id = oxphp_redis_binds != NULL
        ? zend_hash_index_find_ptr(oxphp_redis_binds, zend_object_to_weakref_key(obj))
        : NULL;
    return oxphp_redis_id_key(id, obj);
}

/* Asked from outside every fiber, where nothing can wait: whether the fiber holding
 * `key` is inside a Redis call on that connection, and so suspended in the middle
 * of its exchange. A holder that is not still has the claim, to the end of its
 * request, with nothing of its own on the wire. */
static bool oxphp_redis_mid_exchange(void *key)
{
    if (key == NULL) return false;
    oxphp_request_fiber *owner = oxphp_claim_owner(key);
    return owner != NULL && owner->db_call_conn != NULL
           && oxphp_redis_conn_key(owner->db_call_conn) == key;
}

static zif_handler oxphp_redis_orig(zend_execute_data *execute_data)
{
    zend_string *name = execute_data->func->common.function_name;
    zif_handler orig = name != NULL
        ? zend_hash_str_find_ptr(&oxphp_redis_origs, ZSTR_VAL(name), ZSTR_LEN(name))
        : NULL;

    if (orig == NULL) {
        /* Only reachable if a method was renamed between the swap and the call,
         * which nothing does. Reported rather than silently skipped: calling
         * nothing would return null from a command that never ran. */
        zend_throw_error(NULL, "oxphp: no original handler recorded for Redis::%s",
                         name != NULL ? ZSTR_VAL(name) : "?");
    }
    return orig;
}

/* phpredis reads it as it connects. With pooling on, every persistent stream it opens
 * carries an id of its own, and no two live objects share it. */
static bool oxphp_redis_pooling_off(void)
{
    return zend_ini_long(ZEND_STRL("redis.pconnect.pooling_enabled"), 0) == 0;
}

/* Binds an object the constructor configured at its first hooked call: a command
 * connects an object that is not yet connected before it builds anything
 * (redis_sock_get(), phpredis 6.3.0 and develop), under the pooling setting of that
 * moment. Read at the constructor instead, an object built with pooling on and
 * first used with it off would be on a shared stream with nothing to say so. The
 * getters in oxphp_redis_local connect it as well, without passing through here. */
static void oxphp_redis_settle(zend_object *obj)
{
    if (oxphp_redis_unconnected == NULL || zend_hash_num_elements(oxphp_redis_unconnected) == 0) {
        return;
    }
    zend_string *id =
        zend_hash_index_find_ptr(oxphp_redis_unconnected, zend_object_to_weakref_key(obj));
    if (id == NULL) return;

    zend_string_addref(id);
    oxphp_redis_put(&oxphp_redis_unconnected, obj, NULL);
    if (oxphp_redis_pooling_off()) {
        oxphp_redis_put(&oxphp_redis_binds, obj, id);
    } else {
        zend_string_release(id);
    }
}

/* Whether this phpredis keeps a pconnect() connection persistent in a ZTS build.
 * 6.3.0 does not — redis_connect() turns persistence off under ZTS (redis.c) — so
 * its pconnect() opens a plain socket even where a constructor's `persistent`
 * option registered a stream under the same id; the development branch does from
 * commit b37b231 on. The version string cannot tell those builds apart — the
 * 6.3.0RC1 release and that branch on either side of the commit all report
 * 6.3.0RC1 — so it is learned: yes from a pconnect() that registers the stream it
 * opened, or that phpredis reports persistent; no only from one phpredis reports
 * plain. A report replaces what was learned either way: under ZTS the answer is
 * fixed when phpredis is built, so a report contradicts only a yes taken from a
 * stream that another fiber's connect registered under the id meanwhile. Nothing
 * registered under the id after a pconnect() says nothing: a wrong id looks the
 * same, and a no learned from it would leave every later pconnect() phpredis is not
 * asked about unguarded. Until it is known, one phpredis is not asked about that
 * finds a stream already registered is taken to be on it — a wait it may not need
 * rather than none where it does. */
enum { OXPHP_REDIS_PERSISTS_UNKNOWN, OXPHP_REDIS_PERSISTS_NO, OXPHP_REDIS_PERSISTS_YES };
static _Atomic(int) oxphp_redis_pconnect_persists = OXPHP_REDIS_PERSISTS_UNKNOWN;

/* Redis::getPersistentID() as the Redis class declares it, so that a subclass's
 * override, which is userland, is not what answers. */
static zend_function *oxphp_redis_persistent_id_fn = NULL;

/* What phpredis reports for the pconnect() that just succeeded: getPersistentID()
 * answers the id it was given for a persistent connection and null for a plain
 * one. Asked only of a call given an id — without one it answers null either way —
 * and no `auth`: on the socket pconnect() leaves, not yet authenticated, the
 * question would send the AUTH itself. */
static int oxphp_redis_reported_persists(zend_object *obj, zend_execute_data *execute_data)
{
    if (oxphp_redis_persistent_id_fn == NULL || EG(exception) != NULL || ZEND_NUM_ARGS() < 4
        || Z_TYPE_P(ZEND_CALL_ARG(execute_data, 4)) != IS_STRING) {
        return OXPHP_REDIS_PERSISTS_UNKNOWN;
    }
    if (ZEND_NUM_ARGS() >= 7) {
        zval *context = ZEND_CALL_ARG(execute_data, 7);
        if (Z_TYPE_P(context) == IS_ARRAY
            && zend_hash_str_exists(Z_ARRVAL_P(context), ZEND_STRL("auth"))) {
            return OXPHP_REDIS_PERSISTS_UNKNOWN;
        }
    }

    zval reported;
    zend_call_known_function(oxphp_redis_persistent_id_fn, obj, obj->ce, &reported, 0, NULL, NULL);
    int persists = Z_TYPE(reported) == IS_STRING ? OXPHP_REDIS_PERSISTS_YES
                   : Z_TYPE(reported) == IS_NULL ? OXPHP_REDIS_PERSISTS_NO
                                                 : OXPHP_REDIS_PERSISTS_UNKNOWN;
    zval_ptr_dtor(&reported);
    return persists;
}

static ZEND_NAMED_FUNCTION(oxphp_redis_hook)
{
    zif_handler orig = oxphp_redis_orig(execute_data);
    if (orig == NULL) return;

    zend_object *obj = getThis() != NULL ? Z_OBJ_P(getThis()) : NULL;
    zend_string *name = execute_data->func->common.function_name;

    /* Every call is keyed by the connection the object is on, connect() included:
     * it lets go of that one first. pconnect() lets go of it too, and is keyed as
     * well by the connection it opens, whose read timeout it sets inside the call
     * when given one, under any fiber reading a reply from it. */
    bool persistent_open = zend_string_equals_literal_ci(name, "pconnect")
                           || zend_string_equals_literal_ci(name, "popen");
    bool plain_open = zend_string_equals_literal_ci(name, "connect")
                      || zend_string_equals_literal_ci(name, "open");
    if (obj != NULL && !persistent_open && !plain_open) oxphp_redis_settle(obj);
    void *key = oxphp_redis_conn_key(obj);
    zend_string *id = persistent_open && obj != NULL && oxphp_redis_pooling_off()
                          ? oxphp_redis_pconnect_id(execute_data)
                          : NULL;
    void *opened = persistent_open ? oxphp_redis_id_key(id, obj) : key;

    void *busy = NULL;
    if (oxphp_current_fiber == NULL) {
        if (oxphp_redis_mid_exchange(key)) {
            busy = key;
        } else if (opened != key && oxphp_redis_mid_exchange(opened)) {
            busy = opened;
        }
    }

    bool ran = true;
    if (oxphp_current_fiber != NULL) {
        /* A take that waits lets other fibers run, and what a key names can change
         * meanwhile: the stream is closed, which frees its claim, and the object's
         * next call opens another under the same id, or another object opens the
         * stream pconnect() goes on to reuse. So both are named again on each pass,
         * until a pass changes neither — a take that did not wait runs nothing
         * else, so the first such pass ends it. Every take counts against the one
         * bound the call has: a holder that keeps replacing the connection would
         * otherwise hand the waiter a fresh one each time. */
        struct timespec started;
        clock_gettime(CLOCK_MONOTONIC, &started);
        void *took = NULL, *took_opened = NULL;
        while (obj != NULL) {
            key = oxphp_redis_conn_key(obj);
            opened = persistent_open ? oxphp_redis_id_key(id, obj) : key;
            if (key == took && opened == took_opened) break;
            took = key;
            took_opened = opened;
            if (!oxphp_db_take(obj, key, false, true, false, false, &started, NULL, NULL)
                || (opened != key
                    && !oxphp_db_take(obj, opened, false, true, false, false, &started, NULL,
                                      NULL))) {
                ran = false;
                break;
            }
        }
        ran = ran && oxphp_db_guarded_run(orig, obj, opened, false, true,
                                          INTERNAL_FUNCTION_PARAM_PASSTHRU);
    } else if (busy != NULL) {
        /* Not sent, and not thrown either: an exception raised out here surfaces
         * in whichever fiber is resumed next. false is what phpredis answers for a
         * command it could not write. */
        static __thread int64_t last_ns = 0;
        if (oxphp_contended_log_ready(&last_ns)) {
            char msg[400];
            snprintf(msg, sizeof(msg),
                     "oxphp: Redis::%s on connection %p was not sent and returned false: it "
                     "was called outside any request fiber, where nothing can wait, while "
                     "the fiber holding the connection was in the middle of a command on it "
                     "(logged at most once a second on this thread)", ZSTR_VAL(name), busy);
            oxphp_log_server(msg);
        }
        RETVAL_FALSE;
        ran = false;
    } else {
        orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        ran = true;
    }

    if (!ran || obj == NULL || !(persistent_open || plain_open)) {
        if (id != NULL) zend_string_release(id);
        return;
    }

    /* An Error — ZPP's, or a ValueError for a timeout or retry interval out of
     * range — is thrown before phpredis lets go of the connection the object is
     * on, so the object is still on it. A connect that fails after that leaves it
     * on none, with a RedisException or with nothing thrown. */
    if (EG(exception) != NULL && instanceof_function(EG(exception)->ce, zend_ce_error)) {
        if (id != NULL) zend_string_release(id);
        return;
    }
    oxphp_redis_put(&oxphp_redis_unconnected, obj, NULL);

    bool bound = false;
    if (id != NULL && Z_TYPE_P(return_value) == IS_TRUE) {
        void *before = opened != obj ? opened : NULL;
        void *after = oxphp_redis_id_key(id, NULL);
        int persists = oxphp_redis_reported_persists(obj, execute_data);
        if (persists != OXPHP_REDIS_PERSISTS_UNKNOWN) {
            atomic_store_explicit(&oxphp_redis_pconnect_persists, persists, memory_order_relaxed);
        } else {
            persists = atomic_load_explicit(&oxphp_redis_pconnect_persists, memory_order_relaxed);
        }

        if (after == NULL) {
            bound = false;
        } else if (persists != OXPHP_REDIS_PERSISTS_UNKNOWN) {
            bound = persists == OXPHP_REDIS_PERSISTS_YES;
        } else if (after != before) {
            /* Registered by this call, unless a lazy connect on another fiber did it
             * while this one was parked in its own: that fiber's first command
             * claimed it. Asked only while persistence is unknown: a persistent
             * pconnect() is on the stream under its id, whoever registered it. */
            oxphp_request_fiber *owner = oxphp_claim_owner(after);
            if (owner == NULL || owner == oxphp_current_fiber) {
                atomic_store_explicit(&oxphp_redis_pconnect_persists, OXPHP_REDIS_PERSISTS_YES,
                                      memory_order_relaxed);
                bound = true;
            }
        } else {
            bound = true;
        }
    }
    if (!bound && id != NULL) zend_string_release(id);
    oxphp_redis_put(&oxphp_redis_binds, obj, bound ? id : NULL);
}

/* Leaves the object it built to be bound by its first command; never takes the
 * connection — see oxphp_redis_local. */
static ZEND_NAMED_FUNCTION(oxphp_redis_ctor_hook)
{
    zif_handler orig = oxphp_redis_orig(execute_data);
    if (orig == NULL) return;

    orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    if (EG(exception) == NULL && getThis() != NULL) {
        zend_object *obj = Z_OBJ_P(getThis());
        oxphp_redis_put(&oxphp_redis_binds, obj, NULL);
        oxphp_redis_put(&oxphp_redis_unconnected, obj, oxphp_redis_ctor_id(execute_data));
    }
}

static bool oxphp_redis_is_local(const char *name)
{
    for (size_t i = 0; i < sizeof(oxphp_redis_local) / sizeof(*oxphp_redis_local); i++) {
        if (strcasecmp(name, oxphp_redis_local[i]) == 0) return true;
    }
    return false;
}

static void oxphp_hook_redis_entries(void)
{
    zend_class_entry *ce = zend_hash_str_find_ptr(CG(class_table), "redis", sizeof("redis") - 1);
    if (ce == NULL) return; /* phpredis not installed: nothing to guard */

    zend_hash_init(&oxphp_redis_origs, 256, NULL, NULL, 1);
    oxphp_redis_hooked = true;
    oxphp_redis_persistent_id_fn =
        zend_hash_str_find_ptr(&ce->function_table, ZEND_STRL("getpersistentid"));

    zend_string *table_key;
    zend_function *fn;
    ZEND_HASH_FOREACH_STR_KEY_PTR(&ce->function_table, table_key, fn) {
        if (table_key == NULL || fn == NULL || fn->type != ZEND_INTERNAL_FUNCTION) continue;

        zend_string *name = fn->common.function_name;
        if (name == NULL || oxphp_redis_is_local(ZSTR_VAL(name))) continue;

        zif_handler orig = fn->internal_function.handler;
        if (orig == oxphp_redis_hook) continue;

        /* A name already recorded means two methods answer to it, which would make
         * the lookup ambiguous; that one keeps the socket-level answer instead. */
        if (zend_hash_str_add_ptr(&oxphp_redis_origs, ZSTR_VAL(name), ZSTR_LEN(name),
                                  (void *) orig) == NULL) {
            continue;
        }

        fn->internal_function.handler = oxphp_redis_hook;
        /* The table key is the lowercase form the function tables are keyed by. */
        (void) oxphp_retarget_inherited(ce, ZSTR_VAL(table_key), orig, oxphp_redis_hook);
    } ZEND_HASH_FOREACH_END();

    fn = zend_hash_str_find_ptr(&ce->function_table, ZEND_STRL("__construct"));
    if (fn != NULL && fn->type == ZEND_INTERNAL_FUNCTION && fn->common.function_name != NULL
        && fn->internal_function.handler != oxphp_redis_ctor_hook) {
        zif_handler orig = fn->internal_function.handler;
        zend_string *name = fn->common.function_name;
        if (zend_hash_str_add_ptr(&oxphp_redis_origs, ZSTR_VAL(name), ZSTR_LEN(name),
                                  (void *) orig) != NULL) {
            fn->internal_function.handler = oxphp_redis_ctor_hook;
            (void) oxphp_retarget_inherited(ce, "__construct", orig, oxphp_redis_ctor_hook);
        }
    }
}

static void oxphp_restore_redis_entries(void)
{
    if (!oxphp_redis_hooked) return;

    zend_class_entry *ce = zend_hash_str_find_ptr(CG(class_table), "redis", sizeof("redis") - 1);
    if (ce != NULL) {
        zend_string *table_key;
        zend_function *fn;
        ZEND_HASH_FOREACH_STR_KEY_PTR(&ce->function_table, table_key, fn) {
            if (table_key == NULL || fn == NULL || fn->type != ZEND_INTERNAL_FUNCTION) continue;
            zif_handler hook = fn->internal_function.handler;
            if (hook != oxphp_redis_hook && hook != oxphp_redis_ctor_hook) continue;

            zend_string *name = fn->common.function_name;
            zif_handler orig = name != NULL
                ? zend_hash_str_find_ptr(&oxphp_redis_origs, ZSTR_VAL(name), ZSTR_LEN(name))
                : NULL;
            if (orig == NULL) continue;

            fn->internal_function.handler = orig;
            (void) oxphp_retarget_inherited(ce, ZSTR_VAL(table_key), hook, orig);
        } ZEND_HASH_FOREACH_END();
    }

    zend_hash_destroy(&oxphp_redis_origs);
    oxphp_redis_hooked = false;
    oxphp_redis_persistent_id_fn = NULL;
}

static void oxphp_restore_db_entries(void)
{
    oxphp_restore_redis_entries();

    for (size_t i = 0; i < sizeof(oxphp_db_hooks) / sizeof(oxphp_db_hooks[0]); i++) {
        const struct oxphp_db_hook *h = &oxphp_db_hooks[i];
        if (h->cls != NULL) {
            oxphp_hook_method_restore(h->cls, h->name, *h->orig);
        } else {
            oxphp_hook_restore(h->name, strlen(h->name), *h->orig);
        }
        *h->orig = NULL;
    }
}

/* Whether any entry point of a client class was actually hooked. */
static bool oxphp_db_class_guarded(const char *cls)
{
    if (strcmp(cls, "redis") == 0) return oxphp_redis_hooked;

    for (size_t i = 0; i < sizeof(oxphp_db_hooks) / sizeof(oxphp_db_hooks[0]); i++) {
        const struct oxphp_db_hook *h = &oxphp_db_hooks[i];
        if (h->cls != NULL && strcmp(h->cls, cls) == 0 && *h->orig != NULL) return true;
    }
    return false;
}

/* Report client classes that turned up after the hooks went in.
 *
 * Asked once every module has started rather than from our own module startup,
 * because a class that is absent when our MINIT runs is indistinguishable there
 * from an extension that is not installed. An extension loaded at startup under one
 * of these names is not what this finds: oxphp_sapi_deps has PHP start this module
 * after it, wherever its ini file sorts. What is left is a class of one of these
 * names registered by something that ordering does not place — an extension under
 * another module name, or a Zend extension, which PHP starts only once every module
 * has. Present and unguarded once all of them have started, such a class is worth a
 * line, because an unguarded entry point looks exactly like a guarded one until data
 * crosses between requests.
 *
 * Diagnostic only: it names what module startup could not guard and installs
 * nothing. */
static void oxphp_db_report_late_classes(void)
{
    for (size_t i = 0; i < sizeof(oxphp_db_guarded_classes) / sizeof(*oxphp_db_guarded_classes);
         i++) {
        const char *cls = oxphp_db_guarded_classes[i];
        if (oxphp_db_class_seen[i]) continue; /* was there; any gap is already reported */
        if (zend_hash_str_find_ptr(CG(class_table), cls, strlen(cls)) == NULL) continue;
        if (oxphp_db_class_guarded(cls)) continue;

        char msg[400];
        snprintf(msg, sizeof(msg),
                 "oxphp: the %s class was registered after oxphp started, so calls to its "
                 "methods are not kept apart between concurrent fibers sharing one "
                 "connection. oxphp starts after an extension named %s whenever one is "
                 "loaded at startup, so this class came from somewhere else, such as an "
                 "extension under another name or a Zend extension",
                 cls, cls);
        oxphp_log_server(msg);
    }
}

/* PHP calls zend_post_startup_cb once per process, from php_module_startup() after
 * every module and zend_extension has started — before the first request and, in
 * this server, before any PHP worker thread exists. Chained the way OPcache chains
 * it: whatever held the slot before us runs first. */
static zend_result (*oxphp_orig_post_startup_cb)(void) = NULL;

static zend_result oxphp_hooks_post_startup(void)
{
    if (oxphp_orig_post_startup_cb) {
        zend_result (*cb)(void) = oxphp_orig_post_startup_cb;

        oxphp_orig_post_startup_cb = NULL;
        if (cb() != SUCCESS) {
            return FAILURE;
        }
    }
    oxphp_db_report_late_classes();
    return SUCCESS;
}

/* ─── Hooked stream_select() (category "streams") ────────────
 * stream_select() waits on descriptors directly and never reaches ops->read, so
 * the socket read hook does nothing for it: a select loop pins the worker thread
 * for its whole timeout. This hook reproduces only the wait. Everything the
 * function is actually specified to do — rewriting the three arrays down to the
 * ready streams, the return count, the warnings, the argument errors — stays
 * with the original handler, which is called afterwards with the timeout forced
 * to zero.
 *
 * Anything this hook does not fully understand delegates unchanged, so the worst
 * case is exactly today's behaviour. */

static zif_handler oxphp_orig_stream_select = NULL;

/* Collect the descriptors one stream array contributes to the wait set, merging
 * a descriptor that appears in two arrays into a single entry carrying both
 * events. Returns false when the array holds something this hook must not try
 * to represent, in which case the caller delegates and native behaviour is
 * preserved exactly:
 *
 *   - an element that is not a live stream resource, because native's answer to
 *     that is an exception rather than a wait;
 *   - a read stream with buffered data, because stream_select() answers from
 *     the buffer without looking at any descriptor and a hook that parked
 *     instead would sleep through data the caller already has;
 *   - a stream that does not cast to a descriptor, because native emits its own
 *     warning and selects on the remainder, which is not ours to reproduce;
 *   - a descriptor at or past FD_SETSIZE. Native does not wait on those at all:
 *     it warns and returns false immediately. Parking a fiber on one would
 *     delay an answer that is already decided, and on a null timeout would
 *     never produce it;
 *   - more descriptors than the buffer the caller sized from the arrays.
 *
 * The cast asks for no error output (last argument 0) — native will do the same
 * cast with output enabled, and a warning printed twice is a behaviour change. */
static bool oxphp_select_collect(zval *arr, short events, bool buffered_is_ready,
                                 struct pollfd *fds, uint32_t cap, uint32_t *nfds)
{
    if (arr == NULL || Z_TYPE_P(arr) == IS_NULL) return true;
    if (Z_TYPE_P(arr) != IS_ARRAY) return false;

    zval *elem;
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(arr), elem) {
        ZVAL_DEREF(elem);
        /* The fetch php_stream_from_zval_no_verify() performs, minus the type
         * name that makes it raise a TypeError. Native raises exactly one for an
         * element that is not a live stream and then follows its own error path;
         * a second one from here would chain onto it, and a fiber parked with it
         * pending would wait out a call native fails at once. */
        php_stream *stream = (php_stream *) zend_fetch_resource2_ex(
            elem, NULL, php_file_le_stream(), php_file_le_pstream());
        if (stream == NULL) return false;

        if (buffered_is_ready && (stream->writepos - stream->readpos) > 0) {
            return false;
        }

        /* The cast can reach a userland wrapper's stream_cast(), which is PHP
         * code and may throw; the rule above applies to that exception too. */
        php_socket_t sock_fd;
        if (php_stream_cast(stream,
                            PHP_STREAM_AS_FD_FOR_SELECT | PHP_STREAM_CAST_INTERNAL,
                            (void *) &sock_fd, 0) != SUCCESS || sock_fd == -1
            || EG(exception) != NULL) {
            return false;
        }
        if ((int) sock_fd >= FD_SETSIZE) {
            return false;
        }

        uint32_t i = 0;
        for (; i < *nfds; i++) {
            if (fds[i].fd == (int) sock_fd) {
                fds[i].events |= events;
                break;
            }
        }
        if (i == *nfds) {
            if (*nfds == cap) return false;
            fds[*nfds].fd = (int) sock_fd;
            fds[*nfds].events = events;
            fds[*nfds].revents = 0;
            (*nfds)++;
        }
    } ZEND_HASH_FOREACH_END();

    return true;
}

/* Call the original handler with the timeout arguments forced to zero, so its
 * own select() answers from the readiness we have already waited for instead of
 * waiting for it a second time — which is what would make the worst case twice
 * the timeout the caller asked for.
 *
 * Dereferenced first, so this writes the same slot the caller's arguments were
 * read from — a by-value parameter holding a reference would otherwise be read
 * through the wrapper and written over it. After the dereference both are longs
 * or nulls taken by value, so the substitution lives in this call frame, is
 * invisible to the caller's variables, and holds nothing refcounted: a
 * zend_bailout out of the delegate leaks nothing and the restore below is
 * hygiene rather than a correctness requirement. */
static void oxphp_select_delegate_now(zend_execute_data *execute_data,
                                      zval *return_value, uint32_t argc)
{
    zval *sec = ZEND_CALL_ARG(execute_data, 4);
    ZVAL_DEREF(sec);
    zval saved_sec = *sec;
    ZVAL_LONG(sec, 0);

    zval *usec = NULL;
    zval saved_usec;
    if (argc >= 5) {
        usec = ZEND_CALL_ARG(execute_data, 5);
        ZVAL_DEREF(usec);
        saved_usec = *usec;
        ZVAL_LONG(usec, 0);
    }

    oxphp_orig_stream_select(execute_data, return_value);

    *sec = saved_sec;
    if (usec != NULL) *usec = saved_usec;
}

static void oxphp_hooked_stream_select(zend_execute_data *execute_data, zval *return_value)
{
    /* Outside a fiber there is nothing to suspend; on a userland fiber's context
     * suspending would store the continuation in the wrong handle and corrupt
     * both schedulers — the same guard every other suspend point carries. */
    if (oxphp_current_fiber == NULL
        || !oxphp_fiber_owns_current_context(oxphp_current_fiber)) {
        oxphp_orig_stream_select(execute_data, return_value);
        return;
    }

    /* Four required parameters, one optional timeout fraction — the whole
     * signature on every supported version. Anything else is either the error
     * native raises for the wrong argument count, which it must raise at once
     * rather than after a wait, or a later PHP whose extra parameter this hook
     * has not been taught to read. Both are native's to answer. */
    uint32_t argc = ZEND_CALL_NUM_ARGS(execute_data);
    if (argc < 4 || argc > 5) {
        oxphp_orig_stream_select(execute_data, return_value);
        return;
    }

    zval *r = ZEND_CALL_ARG(execute_data, 1);
    zval *w = ZEND_CALL_ARG(execute_data, 2);
    zval *e = ZEND_CALL_ARG(execute_data, 3);
    zval *sec = ZEND_CALL_ARG(execute_data, 4);
    zval *usec = argc >= 5 ? ZEND_CALL_ARG(execute_data, 5) : NULL;
    ZVAL_DEREF(r); ZVAL_DEREF(w); ZVAL_DEREF(e);
    ZVAL_DEREF(sec);
    if (usec != NULL) ZVAL_DEREF(usec);

    /* Native builds the timeval from these two and throws on a negative one.
     * A shape this hook does not read the same way is not a shape it may wait
     * on. Ten years stands in for "longer than anyone means"; both arguments
     * are clamped to it, because the nanosecond arithmetic below overflows on
     * either one left unbounded, and a signed overflow that lands on a negative
     * total reads as "wait forever". */
    int64_t timeout_ns = -1;
    if (Z_TYPE_P(sec) == IS_LONG) {
        zend_long s = Z_LVAL_P(sec);
        zend_long us = (usec != NULL && Z_TYPE_P(usec) == IS_LONG) ? Z_LVAL_P(usec) : 0;
        if (s < 0 || us < 0 || (usec != NULL && Z_TYPE_P(usec) != IS_LONG
                                && Z_TYPE_P(usec) != IS_NULL)) {
            oxphp_orig_stream_select(execute_data, return_value);
            return;
        }
        if (s > 315360000) s = 315360000;
        if (us > 315360000000000LL) us = 315360000000000LL;
        timeout_ns = (int64_t) s * 1000000000 + (int64_t) us * 1000;
    } else if (Z_TYPE_P(sec) != IS_NULL) {
        oxphp_orig_stream_select(execute_data, return_value);
        return;
    } else if (usec != NULL && Z_TYPE_P(usec) != IS_NULL
               && !(Z_TYPE_P(usec) == IS_LONG && Z_LVAL_P(usec) == 0)) {
        /* A null $seconds with a non-zero $microseconds is an argument error
         * native raises before waiting at all. Waiting forever on a call that is
         * specified to throw is the one way this hook could hang a fiber that
         * native would not, so it declines instead. */
        oxphp_orig_stream_select(execute_data, return_value);
        return;
    }

    /* A zero timeout is the non-blocking probe idiom, and native answers it from
     * a select() that does not wait at all. Parking for it would hold the caller
     * to the next scheduler tick to learn something already known, making the
     * idiom slower with the hook than without it. */
    if (timeout_ns == 0) {
        oxphp_orig_stream_select(execute_data, return_value);
        return;
    }

    /* Sized from the arrays rather than from OXPHP_MAX_WAIT_FDS: the cap is the
     * ceiling PHP's own select enforces, and a frame reserving all of it would
     * be 24 KiB for a call that almost always watches one or two descriptors.
     * do_alloca keeps the small case on the stack and spills the large one to
     * the request heap; either way the buffer outlives the suspension, which is
     * all oxphp_fiber_io_wait() asks of it. */
    uint32_t cap = 0;
    if (Z_TYPE_P(r) == IS_ARRAY) cap += zend_hash_num_elements(Z_ARRVAL_P(r));
    if (Z_TYPE_P(w) == IS_ARRAY) cap += zend_hash_num_elements(Z_ARRVAL_P(w));
    if (Z_TYPE_P(e) == IS_ARRAY) cap += zend_hash_num_elements(Z_ARRVAL_P(e));
    if (cap == 0 || cap > OXPHP_MAX_WAIT_FDS) {
        oxphp_orig_stream_select(execute_data, return_value);
        return;
    }

    ALLOCA_FLAG(use_heap)
    struct pollfd *fds = do_alloca(
        cap * (sizeof(struct pollfd) + sizeof(struct oxphp_io_owner)), use_heap);
    /* One allocation for both arrays: they are created together, handed to the
     * wait together and released together. The second half starts a whole
     * number of 8-byte pollfds in, which is the alignment an owner needs. */
    struct oxphp_io_owner *owners = (struct oxphp_io_owner *) (fds + cap);
    uint32_t nfds = 0;
    /* One event mask per array, each matching what PHP's own select() reports
     * that array from: a hangup and a socket error to the read set, a socket
     * error to the write set, and out-of-band data alone to the exception set.
     * Waking on more than the array's own mask would resume a caller its
     * delegate then tells nothing happened; see oxphp_io_entry_ready(). */
    if (!oxphp_select_collect(r, PHP_POLLREADABLE, true, fds, cap, &nfds)
        || !oxphp_select_collect(w, POLLOUT | POLLERR, false, fds, cap, &nfds)
        || !oxphp_select_collect(e, POLLPRI, false, fds, cap, &nfds)
        || nfds == 0) {
        free_alloca(fds, use_heap);
        oxphp_orig_stream_select(execute_data, return_value);
        return;
    }

    /* Native rewrites all three arrays down to the streams that were ready, and
     * does so on every select that succeeds — including one that reports
     * nothing. A second delegation would therefore see three empty arrays and
     * raise the error native raises for a caller who passed none. Hold the
     * originals and put them back before any retry; the caller is suspended
     * inside this call and cannot observe the intermediate state. */
    zval saved_r, saved_w, saved_e;
    ZVAL_COPY(&saved_r, r);
    ZVAL_COPY(&saved_w, w);
    ZVAL_COPY(&saved_e, e);

    struct timespec started;
    clock_gettime(CLOCK_MONOTONIC, &started);

    /* Every exit from here on releases the buffer and the saved arrays through
     * the one label. A drain bails out of oxphp_fiber_io_wait() with
     * zend_bailout and skips it, which leaks nothing: the stack form of the
     * buffer has nothing to release, the heap form is emalloc, and the arrays
     * are the caller's own — all three go with the request. */
    /* A caller's own timeout ends the loop on its own. A null one does not, so
     * something has to bound the case where waking and delegating never makes
     * progress. The one way to reach it is the scheduler releasing every waiter
     * because its readiness wait failed outright: the delegate then reports
     * nothing, the fiber parks again, and the same failure releases it again.
     * That path already promises in the log that hooked waits fall back to
     * blocking the worker thread — this is what makes the promise true here
     * instead of spinning. The bound is far above any number of lost races a
     * shared connection can produce, since each of those follows a real wake-up
     * rather than a failed wait. */
    const int max_barren_retries = 64;
    int barren_retries = 0;

    for (;;) {
        int64_t left_ns = -1;
        if (timeout_ns >= 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t spent = (int64_t)(now.tv_sec - started.tv_sec) * 1000000000
                            + (int64_t)(now.tv_nsec - started.tv_nsec);
            left_ns = timeout_ns - spent;
            if (left_ns < 0) left_ns = 0;
        }

        int rc = oxphp_fiber_io_wait(fds, owners, nfds, left_ns);
        if (rc == OXPHP_FIBER_UNWIND) {
            /* Unwinding — see OXPHP_FIBER_UNWIND — leave the return value alone
             * and add nothing of our own. */
            goto done;
        }
        if (rc == 0) {
            /* Declined — nothing was waited for, so the call is handed over
             * untouched, arrays included. */
            goto delegate;
        }
        if (rc == -1) {
            oxphp_throw_exception("OxPHP\\Async\\AsyncException",
                                  "Async task cancelled", 0);
            RETVAL_FALSE;
            goto done;
        }

        /* Ready, or the deadline passed. Either way native decides what to
         * report, without being allowed to wait again. */
        oxphp_select_delegate_now(execute_data, return_value, argc);
        if (EG(exception) != NULL) goto done;
        if (Z_TYPE_P(return_value) != IS_LONG || Z_LVAL_P(return_value) != 0) goto done;
        if (rc == -2) goto done;   /* the caller's timeout really did elapse */

        /* Zero with budget left: the readiness we woke on did not survive to
         * the delegate's own select — another fiber sharing this connection
         * drained it. Restore what the delegate consumed and wait out the
         * remainder rather than report a timeout that has not happened. */
        zval_ptr_dtor(r); ZVAL_COPY(r, &saved_r);
        zval_ptr_dtor(w); ZVAL_COPY(w, &saved_w);
        zval_ptr_dtor(e); ZVAL_COPY(e, &saved_e);

        if (++barren_retries >= max_barren_retries) goto delegate;
    }

delegate:
    oxphp_orig_stream_select(execute_data, return_value);
done:
    zval_ptr_dtor(&saved_r);
    zval_ptr_dtor(&saved_w);
    zval_ptr_dtor(&saved_e);
    free_alloca(fds, use_heap);
}

static const char *const oxphp_hook_categories[] = { "sleep", "streams", "net", "curl" };

/* A category name that matches nothing disables the hook the operator asked
 * for, silently and identically to not setting the variable at all. Name the
 * unrecognised ones at startup; the boolean spellings carry no category list
 * and are left alone.
 *
 * This warns where the rest of the configuration would abort — a malformed
 * ASYNC_WORKERS is a startup error, deliberately. The difference is that this
 * value is a list of names whose vocabulary grows between releases: a config
 * naming a category a newer build understands would stop an older binary from
 * starting at all, which turns a rollback into an outage. A typo and a
 * from-the-future name are indistinguishable here, so the failure mode that
 * keeps the server up is the right one to pick. */
static void oxphp_hooks_report_unknown_categories(void)
{
    size_t env_len = 0;
    const char *env = oxphp_hooks_env(&env_len);
    if (env == NULL) return;

    if (oxphp_hooks_token_is(env, env_len, "0")
        || oxphp_hooks_token_is(env, env_len, "false")
        || oxphp_hooks_token_is(env, env_len, "1")
        || oxphp_hooks_token_is(env, env_len, "true")
        || oxphp_hooks_token_is(env, env_len, "all")) {
        return;
    }

    const char *p = env;
    const char *end = env + env_len;
    while (p < end) {
        const char *comma = memchr(p, ',', (size_t)(end - p));
        size_t len = comma ? (size_t)(comma - p) : (size_t)(end - p);
        const char *tok = p;
        p = comma ? comma + 1 : end;

        oxphp_hooks_trim_token(&tok, &len);
        if (len == 0) continue;

        bool known = false;
        for (size_t i = 0; i < sizeof(oxphp_hook_categories) / sizeof(oxphp_hook_categories[0]); i++) {
            if (oxphp_hooks_token_is(tok, len, oxphp_hook_categories[i])) {
                known = true;
                break;
            }
        }
        if (!known) {
            /* Plain buffer rather than zend_strpprintf: MINIT has no request
             * arena to lean on, and the message is bounded anyway. */
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "oxphp: RUNTIME_HOOKS lists an unknown category \"%.*s\", which enables "
                     "nothing; known categories are sleep, streams, net and curl", (int) len, tok);
            oxphp_log_server(msg);
        }
    }
}

/* ─── filter_input_array() must not be suspended mid-call ────
 * Installed always, unlike the hooks above, and for a reason that has nothing to
 * do with them: ext/filter keeps a request's input in its module globals, and
 * oxphp_fiber.c takes it off them whenever the request is not running.
 *
 * php_filter_array_handler() reads that storage through the module-globals slot
 * itself — `zval *input = &IF_G(get_array)` — and re-reads Z_ARRVAL_P(input) for
 * every key of the definition array, with a userland call in between whenever a
 * key asks for FILTER_CALLBACK. An application's Fiber suspended in such a
 * callback can go on under another request, or be unwound once its own has ended:
 * the frame would come back to that request's input, or to a slot whose value word
 * still points at freed memory.
 *
 * So that form of the call is made unable to be suspended. Every suspend point of
 * ours checks zend_fiber_switch_blocked() and takes its blocking path
 * (oxphp_fiber_sleep_us and the three beside it), and a userland
 * Fiber::suspend() throws under the block, which is the engine's own answer
 * inside a tick handler. A callback that does I/O therefore holds the worker
 * thread for its duration instead of multiplexing — the price of doing I/O from
 * inside a filter callback, paid by the call that does it and by nothing else.
 *
 * Every other way in reaches the original untouched, because a block it does not
 * need is not free: it costs a setjmp, and it takes a suspension point away from
 * a userland scheduler for the length of the call. filter_has_var() runs no
 * userland at all. filter_input() and filter_input_array() without a definition
 * array copy what they read before any filter runs — ZVAL_DUP of the slot is the
 * only read either makes, so no frame of theirs is holding it when a callback
 * runs. And outside a fiber there is nothing to park, so no other mode — and no
 * CLI script — sees the wrapper at all. */
static zif_handler oxphp_orig_filter_input_array = NULL;

/* True only for filter_input_array($type, [...]) — the one form that re-reads
 * the storage slot per field. The second argument is array|int and the original
 * handler validates it; anything else here is simply not the guarded form. */
static bool oxphp_filter_input_array_has_definition(zend_execute_data *execute_data)
{
    if (ZEND_NUM_ARGS() < 2) return false;

    zval *definition = ZEND_CALL_ARG(execute_data, 2);
    if (definition == NULL) return false;
    ZVAL_DEREF(definition);

    return Z_TYPE_P(definition) == IS_ARRAY;
}

static ZEND_NAMED_FUNCTION(oxphp_guarded_filter_input_array)
{
    if (oxphp_current_fiber == NULL
        || !oxphp_filter_input_array_has_definition(execute_data)) {
        oxphp_orig_filter_input_array(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        return;
    }

    zend_fiber_switch_block();
    zend_try {
        oxphp_orig_filter_input_array(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    } zend_catch {
        /* Any bailout inside the call jumps over the unwind below. exit() and
         * memory_limit throw instead (8.4.27, 8.5.12, 8.6.0), so the call
         * returns and the unwind runs. Left up, the block would keep this worker
         * from ever parking again. zend_catch has already put the outer bailout
         * target back, so re-raising here lands where it would have landed. */
        zend_fiber_switch_unblock();
        zend_bailout();
    } zend_end_try();
    zend_fiber_switch_unblock();
}

/* Swapped on the startup thread, like the hooks below and for the same ZTS
 * reason. A build without ext/filter has no such function, the swap reports it,
 * and the guard is then never installed — which is correct, since there is no
 * storage to protect either. */
static void oxphp_filter_guard_install(void)
{
    oxphp_hook_swap("filter_input_array", sizeof("filter_input_array") - 1,
                    oxphp_guarded_filter_input_array, &oxphp_orig_filter_input_array);
}

static void oxphp_filter_guard_restore(void)
{
    oxphp_hook_restore("filter_input_array", sizeof("filter_input_array") - 1,
                       oxphp_orig_filter_input_array);
    oxphp_orig_filter_input_array = NULL;
}

#if PHP_VERSION_ID >= 80600
/* ─── A FILTER_CALLBACK resolved through self, static or parent ───
 * On 8.6.0 php_filter_callback() resolves its callback with the deprecation
 * suppressed and calls what it resolved (ext/filter/callback_filter.c:22,29), so
 * the observer that refuses such a callable on a thread lacking the calling
 * class never sees it. These wrappers refuse it before the original runs. They
 * check every callback the arguments name, whether or not the input a filter
 * would run on is there; one a filter can rewrite before PHP calls it is refused
 * on that thread whatever it holds now. */

/* filter_private.h is not installed. */
#define OXPHP_FILTER_CALLBACK 0x0400

/* Whether a filter id selects FILTER_CALLBACK. One that is not an int is not
 * converted, which for an object can raise a warning into a user error handler;
 * it is taken to select it. */
static bool oxphp_filter_id_is_callback(const zval *id)
{
    return Z_TYPE_P(id) != IS_LONG || Z_LVAL_P(id) == OXPHP_FILTER_CALLBACK;
}

/* The callback of a filter spec, NULL for none, read as php_filter_call() reads
 * it (8.6.0 ext/filter/filter.c:527-540): a "filter" entry overrides the id given
 * outside the spec.
 * Code a filter runs (a callback, __toString() of a value, an error handler) can
 * write through a reference to what PHP has yet to read: php_filter_array_handler()
 * reads an entry's id when it reaches the entry, and php_filter_callback() resolves
 * the callback again for every value. So an id held through a reference is taken
 * to select FILTER_CALLBACK, and `may_change` is set when the callback or a part of
 * it is held through one; what it holds then does not matter, so it is not
 * dereferenced. */
static zval *oxphp_filter_spec_callback(HashTable *spec, bool callback, bool *may_change)
{
    zval *id = zend_hash_str_find(spec, "filter", sizeof("filter") - 1);
    if (id) {
        callback = Z_ISREF_P(id) || oxphp_filter_id_is_callback(id);
    }
    zval *options = callback ? zend_hash_str_find(spec, "options", sizeof("options") - 1) : NULL;
    if (!options) {
        return NULL;
    }
    *may_change = Z_ISREF_P(options);
    if (Z_TYPE_P(options) == IS_ARRAY) {
        zval *part;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(options), part) {
            *may_change = *may_change || Z_ISREF_P(part);
        } ZEND_HASH_FOREACH_END();
    }
    return options;
}

/* filter_var() and filter_input(): the filter id at `filter_arg`, the spec after it. */
static bool oxphp_filter_args_refuse(zend_execute_data *execute_data, uint32_t filter_arg)
{
    if (ZEND_NUM_ARGS() <= filter_arg) {
        return false;
    }
    zval *spec = ZEND_CALL_ARG(execute_data, filter_arg + 1);
    ZVAL_DEREF(spec);
    if (Z_TYPE_P(spec) != IS_ARRAY) {
        return false;
    }
    zval *id = ZEND_CALL_ARG(execute_data, filter_arg);
    ZVAL_DEREF(id);
    bool may_change = false;
    zval *callback = oxphp_filter_spec_callback(Z_ARRVAL_P(spec), oxphp_filter_id_is_callback(id),
                                                &may_change);
    return callback && oxphp_scope_callable_refuse(callback, may_change);
}

/* filter_var_array() and filter_input_array(): a definition array is the second
 * argument. php_filter_array_handler() takes an entry that is not an array, a
 * reference included, as a filter id with no options, so neither is dereferenced. */
static bool oxphp_filter_definition_refuse(zend_execute_data *execute_data)
{
    if (ZEND_NUM_ARGS() < 2) {
        return false;
    }
    zval *definition = ZEND_CALL_ARG(execute_data, 2);
    ZVAL_DEREF(definition);
    if (Z_TYPE_P(definition) != IS_ARRAY) {
        return false;
    }
    zval *spec;
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(definition), spec) {
        bool may_change = false;
        zval *callback = Z_TYPE_P(spec) == IS_ARRAY
            ? oxphp_filter_spec_callback(Z_ARRVAL_P(spec), false, &may_change)
            : NULL;
        if (callback && oxphp_scope_callable_refuse(callback, may_change)) {
            return true;
        }
    } ZEND_HASH_FOREACH_END();
    return false;
}

enum {
    OXPHP_FILTER_CHECK_var,
    OXPHP_FILTER_CHECK_input,
    OXPHP_FILTER_CHECK_var_array,
    OXPHP_FILTER_CHECK_input_array,
    OXPHP_FILTER_CHECK_COUNT
};

static struct {
    const char *name;
    size_t name_len;
    zif_handler orig;
} oxphp_filter_checks[OXPHP_FILTER_CHECK_COUNT] = {
    [OXPHP_FILTER_CHECK_var] = {"filter_var", sizeof("filter_var") - 1, NULL},
    [OXPHP_FILTER_CHECK_input] = {"filter_input", sizeof("filter_input") - 1, NULL},
    [OXPHP_FILTER_CHECK_var_array] = {"filter_var_array", sizeof("filter_var_array") - 1, NULL},
    [OXPHP_FILTER_CHECK_input_array] = {"filter_input_array", sizeof("filter_input_array") - 1, NULL},
};

static ZEND_NAMED_FUNCTION(oxphp_checked_filter_var)
{
    if (oxphp_filter_args_refuse(execute_data, 2)) {
        RETURN_THROWS();
    }
    oxphp_filter_checks[OXPHP_FILTER_CHECK_var].orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static ZEND_NAMED_FUNCTION(oxphp_checked_filter_input)
{
    if (oxphp_filter_args_refuse(execute_data, 3)) {
        RETURN_THROWS();
    }
    oxphp_filter_checks[OXPHP_FILTER_CHECK_input].orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static ZEND_NAMED_FUNCTION(oxphp_checked_filter_var_array)
{
    if (oxphp_filter_definition_refuse(execute_data)) {
        RETURN_THROWS();
    }
    oxphp_filter_checks[OXPHP_FILTER_CHECK_var_array].orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

/* Over the guard above: a refused call never enters it. */
static ZEND_NAMED_FUNCTION(oxphp_checked_filter_input_array)
{
    if (oxphp_filter_definition_refuse(execute_data)) {
        RETURN_THROWS();
    }
    oxphp_filter_checks[OXPHP_FILTER_CHECK_input_array].orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static const zif_handler oxphp_filter_check_handlers[OXPHP_FILTER_CHECK_COUNT] = {
    [OXPHP_FILTER_CHECK_var] = oxphp_checked_filter_var,
    [OXPHP_FILTER_CHECK_input] = oxphp_checked_filter_input,
    [OXPHP_FILTER_CHECK_var_array] = oxphp_checked_filter_var_array,
    [OXPHP_FILTER_CHECK_input_array] = oxphp_checked_filter_input_array,
};

/* After oxphp_filter_guard_install(), on the startup thread like it. */
static void oxphp_filter_checks_install(void)
{
    for (size_t i = 0; i < OXPHP_FILTER_CHECK_COUNT; i++) {
        oxphp_hook_swap(oxphp_filter_checks[i].name, oxphp_filter_checks[i].name_len,
                        oxphp_filter_check_handlers[i], &oxphp_filter_checks[i].orig);
    }
}

static void oxphp_filter_checks_restore(void)
{
    for (size_t i = 0; i < OXPHP_FILTER_CHECK_COUNT; i++) {
        oxphp_hook_restore(oxphp_filter_checks[i].name, oxphp_filter_checks[i].name_len,
                           oxphp_filter_checks[i].orig);
        oxphp_filter_checks[i].orig = NULL;
    }
}
#endif

/* ─── request_parse_body() ───────────────────────────────
 *
 * A worker POST body is normally parsed before the script runs, so the script's
 * request_parse_body() is a second parse in the same request, as is any second
 * call, and php-src puts its body and content-type copy in place of the
 * earlier parse's without freeing them, and up to 8.4.28 / 8.5.13 / 8.6.0 its
 * upload hash as well; later releases add the call's uploads to the hash
 * standing (main/rfc1867.c). The body and hash are kept for the end of the
 * request (struct oxphp_superseded_parse), the copy is freed below.
 *
 * Switching is blocked for the whole call in every mode, as for the request's
 * own parse (oxphp_fiber_loop_handler): the parse runs the application's error
 * handler for a body over a limit, and post_entry, content_type_dup, the rfc1867
 * protected-variable table and the record of the body being read
 * (oxphp_body_parse) are one per thread. None of them travels with a parked
 * request, and two parses a Fiber switch interleaved would not end in the order
 * they began.
 *
 * In every mode the call first lets go of a claim on a body that has been
 * closed (oxphp_forget_closed_body()), which SG() can go on naming: the parse
 * reads what SG() names when its reader refuses the body for post_max_size.
 *
 * Outside a request fiber it does not supersede: the classic mode and the CLI
 * have a request shutdown of their own, and an async task has no body.
 * That shutdown closes every body with the resource list but unlinks the files
 * of the last upload hash only, so a hash a call parses in place of, up to
 * 8.4.28 / 8.5.13 / 8.6.0, is kept for the module's post-deactivate. A worker
 * runs that once, so there a call made as a request ends — from a filter's
 * onClose() — keeps it with that request's parses instead, and one made with
 * no request at all keeps none.
 *
 * In every mode a call made inside a multipart parse — from the application's
 * error handler, which the parse's own warnings reach — is refused: it would
 * initialize rfc1867's table of upload names over the live one and destroy it
 * under the parse it interrupted, which goes on using it. And in every mode a
 * bailout out of a call is caught on its way through, because what the call
 * leaves on the thread is read by whatever PHP runs on it before the next
 * request starts: the shutdown functions of the request that fatalled, the
 * requests parked on a worker. */
static zif_handler oxphp_orig_request_parse_body = NULL;

/* Undo what a call ended by a bailout leaves on the thread: the options and
 * exception mode it parses under, which stand until the next request starts,
 * and rfc1867's table of upload names, which the parse destroys only at its own
 * end. A parse still open is the call's own, since the call is refused while
 * one is open. */
static void oxphp_request_parse_body_unwound(void)
{
    oxphp_reset_request_parse_body_context();
    oxphp_multipart_parse_abandon();
}

/* The content-type copy a running call has taken on to free. */
static __thread char *oxphp_parse_type_copy_taken = NULL;

static void oxphp_settle_parse_type_copy(char *before, bool taken, char *outer_taken)
{
    oxphp_parse_type_copy_taken = outer_taken;
    if (taken && SG(request_info).content_type_dup != before) {
        efree(before);
    }
}

static ZEND_NAMED_FUNCTION(oxphp_guarded_request_parse_body)
{
    if (oxphp_multipart_parse_running()) {
        zend_throw_error(zend_ce_request_parse_body_exception,
                         "request_parse_body() cannot be called while a multipart body is "
                         "being parsed");
        RETURN_THROWS();
    }

    /* sapi_read_post_data() writes its copy of the whole Content-Type header
     * over the previous one, and a worker's heap outlives the request. The
     * previous copy is freed only once the call has put another in its place:
     * until then it can be the one an enclosing parse — the error handler runs
     * inside one — has still to hand to sapi_handle_post(). Once replaced it is
     * not read again: in php-src 8.4.27 / 8.5.12 sapi_read_post_data() is done
     * with it before its readers run, and none of the post handlers php-src
     * registers reads its argument after running userland. A call made while
     * the enclosing one is still reading its options finds the copy that one
     * has taken; only one of them may free it. */
    char *outer_taken = oxphp_parse_type_copy_taken;
    char *before = SG(request_info).content_type_dup;
    bool taken = before != NULL && before != outer_taken;
    if (taken) {
        oxphp_parse_type_copy_taken = before;
    }

    oxphp_request_fiber *self = oxphp_current_fiber;
    bool in_request = self != NULL && !self->task_mode;
    oxphp_body_parse parse;

    zend_fiber_switch_block();
    oxphp_body_parse_enter(&parse);
    zend_try {
        oxphp_forget_closed_body();
        if (in_request) {
            oxphp_supersede_request_body_parse();
        } else {
            oxphp_keep_classic_parse_files();
        }
        oxphp_orig_request_parse_body(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        if (in_request) {
            oxphp_keep_request_body_parse_files();
        }
    } zend_catch {
        /* A fatal error in the error handler, a timeout among them, jumps over
         * the unblock and the free below, and a block left up keeps this worker
         * from ever parking again. */
        oxphp_body_parse_leave(&parse);
        zend_fiber_switch_unblock();
        oxphp_settle_parse_type_copy(before, taken, outer_taken);
        oxphp_request_parse_body_unwound();
        zend_bailout();
    } zend_end_try();
    oxphp_body_parse_leave(&parse);
    zend_fiber_switch_unblock();
    oxphp_settle_parse_type_copy(before, taken, outer_taken);
}

static void oxphp_request_parse_body_guard_install(void)
{
    oxphp_hook_swap("request_parse_body", sizeof("request_parse_body") - 1,
                    oxphp_guarded_request_parse_body, &oxphp_orig_request_parse_body);
}

static void oxphp_request_parse_body_guard_restore(void)
{
    oxphp_hook_restore("request_parse_body", sizeof("request_parse_body") - 1,
                       oxphp_orig_request_parse_body);
    oxphp_orig_request_parse_body = NULL;
}

/* ─── fclose() and pclose() of a body or an enclosed stream ─
 *
 * php://temp encloses a second stream — php://memory, until it spills to a file
 * — and the request body is a php://temp. get_resources() hands a script that
 * inner stream as a resource of its own. On 8.4 and 8.5 fclose() frees what it
 * is given: _php_stream_free() redirects to the enclosing stream only for a
 * close from the resource destructor (main/streams/streams.c, 8.4.28 /
 * 8.5.13). The enclosing stream then goes on using the freed one, and frees it
 * a second time when it is closed itself. So fclose() of an enclosed stream
 * closes the stream that encloses it, as the resource destructor and pclose()
 * already do. From 8.6.0 php_stream_encloses() marks every enclosed stream
 * PHP_STREAM_FLAG_NO_FCLOSE, and fclose() refuses it.
 *
 * Neither call frees a stream a user filter's callback runs on, by closing it
 * or the stream that encloses it. A callback marks the stream it runs on
 * (ext/standard/user_filters.c) — the enclosing stream too while its own close
 * flushes it, its resource closed by then (Zend/zend_list.c
 * zend_resource_dtor()) — and fclose() refuses a stream so marked; pclose()
 * does only from 8.4.29 / 8.5.14 / 8.6.1 (ext/standard/file.c), after what is
 * done below for a closing body would already be done. The mark is not put on
 * the enclosing stream by a callback on the enclosed one, so the enclosed
 * stream is looked at (oxphp_enclosed_stream_busy()). Nor do they free one a
 * filter is being attached to, which stream_filter_append() and
 * stream_filter_prepend() go on to link the filter into once its onCreate()
 * has run (oxphp_attach_filter_marked()). Each close is refused before
 * anything is done for it, with fclose()'s warning for a marked stream and
 * false, -1 from pclose().
 *
 * And the stream either call closes can be the request body, which PHP goes on
 * naming in SG(request_info).request_body and which every php://input stream
 * opened on it reads through a bare pointer (ext/standard/php_fopen_wrapper.c):
 * the next php://input opened would rewind the freed stream, and one already
 * open would read it. oxphp_body_closing() takes the body out of SG() and
 * retires those readers before the close. Not while the request's resource
 * list is being closed, when _php_stream_free() closes a stream only from its
 * own resource's destructor: fclose() closes nothing then, and neither does
 * pclose() of an enclosed stream.
 *
 * Neither closes a body a parse running on the thread reads
 * (oxphp_body_parse_holds()): php-src reads it on once the application's error
 * handler returns, through SG() or a pointer of its own. That close is refused
 * the way fclose() refuses a stream marked PHP_STREAM_FLAG_NO_FCLOSE, with a
 * warning and false — -1 from pclose().
 *
 * Every internal function whose handler is fclose()'s or pclose()'s is
 * covered, gzclose() (ext/zlib) among them. Any other argument passes straight
 * through. */
static zif_handler oxphp_orig_fclose = NULL;
static zif_handler oxphp_orig_pclose = NULL;
/* fclose()'s warning for a stream it must not close (ext/standard/file.c,
 * 8.4.28 / 8.5.13 / 8.6.0), which pclose() gives too from 8.4.29 / 8.5.14 /
 * 8.6.1. */
static void oxphp_refuse_close(const php_stream *stream)
{
#if PHP_VERSION_ID >= 80500
    (void) stream;
    php_error_docref(NULL, E_WARNING, "cannot close the provided stream, as it must not be manually closed");
#else
    php_error_docref(NULL, E_WARNING, ZEND_LONG_FMT " is not a valid stream resource", stream->res->handle);
#endif
}

/* The stream a php://temp or data: stream encloses, or NULL for any other
 * stream or once it has none. php-src encloses a stream only there, and keeps
 * it in the first field of the stream's private data (main/streams/memory.c
 * php_stream_temp_data, 8.4.28 / 8.5.13 / 8.6.0); data: is a php://temp under
 * ops of its own. */
static const php_stream *oxphp_enclosed_stream(const php_stream *stream)
{
    if (stream->ops != &php_stream_temp_ops && stream->ops != &php_stream_rfc2397_ops) {
        return NULL;
    }
    return *(php_stream *const *) stream->abstract;
}

#if PHP_VERSION_ID >= 80600
/* A user filter holds its object in `abstract`, a filter of C code a bare
 * pointer (main/streams/filter.c, ext/standard/user_filters.c). */
static bool oxphp_stream_has_filter(const php_stream *stream, const zend_object *obj)
{
    const php_stream_filter *filter;
    for (filter = stream->readfilters.head; filter != NULL; filter = filter->next) {
        if (Z_TYPE(filter->abstract) == IS_OBJECT && Z_OBJ(filter->abstract) == obj) {
            return true;
        }
    }
    for (filter = stream->writefilters.head; filter != NULL; filter = filter->next) {
        if (Z_TYPE(filter->abstract) == IS_OBJECT && Z_OBJ(filter->abstract) == obj) {
            return true;
        }
    }
    return false;
}

/* Whether a user filter's object holds `stream` in its "stream" property,
 * which userfilter_filter() and userfilter_seek() set to the stream they run on
 * for the call and to null after it, when the object has one
 * (ext/standard/user_filters.c, 8.6.0) — php_user_filter declares it. Read
 * from the slot or the object's own table, never through a handler, which can
 * run PHP. */
static bool oxphp_filter_object_holds(const zend_object *obj, const php_stream *stream)
{
    const zval *prop = NULL;
    const zend_property_info *info = zend_hash_str_find_ptr(&obj->ce->properties_info, ZEND_STRL("stream"));
    if (info != NULL) {
        if (!(info->flags & (ZEND_ACC_STATIC | ZEND_ACC_VIRTUAL))) {
            prop = OBJ_PROP((zend_object *) obj, info->offset);
        }
    } else if (obj->properties != NULL) {
        prop = zend_hash_str_find_ind(obj->properties, ZEND_STRL("stream"));
    }
    if (prop == NULL) {
        return false;
    }
    ZVAL_DEREF(prop);
    return Z_TYPE_P(prop) == IS_RESOURCE && Z_RES_P(prop) == stream->res;
}

/* Whether a callback of a user filter on `stream` runs: one that holds it in
 * its property, wherever it runs, or one whose object is $this of a frame on
 * this fiber's stack. */
static bool oxphp_filter_callback_runs(const php_stream *stream)
{
    bool user_filters = false;
    const php_stream_filter *filter;
    for (filter = stream->readfilters.head; filter != NULL; filter = filter->next) {
        if (Z_TYPE(filter->abstract) == IS_OBJECT) {
            user_filters = true;
            if (oxphp_filter_object_holds(Z_OBJ(filter->abstract), stream)) {
                return true;
            }
        }
    }
    for (filter = stream->writefilters.head; filter != NULL; filter = filter->next) {
        if (Z_TYPE(filter->abstract) == IS_OBJECT) {
            user_filters = true;
            if (oxphp_filter_object_holds(Z_OBJ(filter->abstract), stream)) {
                return true;
            }
        }
    }
    if (!user_filters) {
        return false;
    }
    for (const zend_execute_data *ex = EG(current_execute_data); ex != NULL; ex = ex->prev_execute_data) {
        if (Z_TYPE(ex->This) == IS_OBJECT && oxphp_stream_has_filter(stream, Z_OBJ(ex->This))) {
            return true;
        }
    }
    return false;
}
#endif

/* Whether closing `stream` would free, under code still running on it, the
 * stream it encloses: one being freed itself — its filters' onClose() run
 * there, inside a write or cast of `stream` that goes on with it
 * (main/streams/memory.c php_stream_temp_write(), php_stream_temp_cast()) — or
 * one a user filter's callback runs on. */
static bool oxphp_enclosed_stream_busy(const php_stream *stream)
{
    const php_stream *inner = oxphp_enclosed_stream(stream);
    if (inner == NULL) {
        return false;
    }
    if (inner->in_free) {
        return true;
    }
#if PHP_VERSION_ID >= 80600
    /* php_stream_encloses() marks every enclosed stream (main/streams/streams.c,
     * 8.6.0), so the mark tells nothing. Missed: a callback of an object without
     * the property that a Fiber or another request has suspended, or that is a
     * static method. */
    return oxphp_filter_callback_runs(inner);
#else
    /* Before 8.6 nothing but a filter's callback and the attach below marks
     * an enclosed stream, and a callback does for any filter class, on any
     * stack. */
    return (inner->flags & PHP_STREAM_FLAG_NO_FCLOSE) != 0;
#endif
}

/* The open stream a call was given first, or NULL. */
static php_stream *oxphp_first_arg_stream(zend_execute_data *execute_data)
{
    if (ZEND_NUM_ARGS() < 1) {
        return NULL;
    }
    zval *arg = ZEND_CALL_ARG(execute_data, 1);
    if (Z_TYPE_P(arg) != IS_RESOURCE || Z_RES_P(arg)->ptr == NULL
        || (Z_RES_TYPE_P(arg) != php_file_le_stream()
            && Z_RES_TYPE_P(arg) != php_file_le_pstream())) {
        return NULL;
    }
    return (php_stream *) Z_RES_P(arg)->ptr;
}

/* The open stream a one-argument call was given, or NULL. */
static php_stream *oxphp_close_call_stream(zend_execute_data *execute_data)
{
    return ZEND_NUM_ARGS() == 1 ? oxphp_first_arg_stream(execute_data) : NULL;
}

static ZEND_NAMED_FUNCTION(oxphp_fclose_hooked)
{
    php_stream *stream = oxphp_close_call_stream(execute_data);
    if (stream == NULL || (stream->flags & PHP_STREAM_FLAG_NO_FCLOSE)
        || (EG(flags) & EG_FLAGS_IN_RESOURCE_SHUTDOWN)) {
        oxphp_orig_fclose(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        return;
    }

    php_stream *target = stream->enclosing_stream != NULL ? stream->enclosing_stream : stream;
    if ((target->flags & PHP_STREAM_FLAG_NO_FCLOSE) || oxphp_enclosed_stream_busy(target)) {
        oxphp_refuse_close(stream);
        RETURN_FALSE;
    }
    if (oxphp_body_parse_holds(target)) {
        php_error_docref(NULL, E_WARNING, "Cannot close the request body while it is being parsed");
        RETURN_FALSE;
    }
    oxphp_body_closing(target);
    if (target == stream) {
        oxphp_orig_fclose(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        return;
    }

    /* The argument slot is the call's own and is released with the call, so it
     * is given the enclosing stream's resource with a reference of its own, and
     * the reference it held is let go of once the call has returned — or a
     * bailout out of the close (a filter's onClose() that fatals) has gone
     * through, which does not release what the call holds. */
    zval *arg = ZEND_CALL_ARG(execute_data, 1);
    zval enclosed;
    ZVAL_COPY_VALUE(&enclosed, arg);
    GC_ADDREF(target->res);
    ZVAL_RES(arg, target->res);
    zend_try {
        oxphp_orig_fclose(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    } zend_catch {
        zval_ptr_dtor(&enclosed);
        zend_bailout();
    } zend_end_try();
    zval_ptr_dtor(&enclosed);
}

static ZEND_NAMED_FUNCTION(oxphp_pclose_hooked)
{
    /* pclose() closes through the resource destructor, which goes to the
     * enclosing stream itself. */
    php_stream *stream = oxphp_close_call_stream(execute_data);
    if (stream != NULL) {
        php_stream *target = stream->enclosing_stream != NULL ? stream->enclosing_stream : stream;
        if (((stream->flags | target->flags) & PHP_STREAM_FLAG_NO_FCLOSE)
            || oxphp_enclosed_stream_busy(target)) {
            oxphp_refuse_close(stream);
            RETURN_LONG(-1);
        }
        if (oxphp_body_parse_holds(target)) {
            php_error_docref(NULL, E_WARNING, "Cannot close the request body while it is being parsed");
            RETURN_LONG(-1);
        }
        if (target == stream || !(EG(flags) & EG_FLAGS_IN_RESOURCE_SHUTDOWN)) {
            oxphp_body_closing(target);
        }
    }
    oxphp_orig_pclose(INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static zif_handler oxphp_orig_stream_filter_append = NULL;
static zif_handler oxphp_orig_stream_filter_prepend = NULL;

/* Run `orig`, stream_filter_append() or stream_filter_prepend(), with the
 * stream it attaches a filter to marked the way a filter's callback marks it,
 * and the stream enclosing it too. A user filter's onCreate() runs inside the
 * call, before php-src links the filter into the stream
 * (ext/standard/streamsfuncs.c apply_filter_to_stream(), 8.4.28 / 8.5.13 /
 * 8.6.0). The marks are put back after a call the stream outlived; a bailout
 * leaves them, as it leaves a callback's. */
static void oxphp_attach_filter_marked(zif_handler orig, INTERNAL_FUNCTION_PARAMETERS)
{
    php_stream *stream = oxphp_first_arg_stream(execute_data);
    if (stream == NULL) {
        orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        return;
    }
    /* The argument holds the resource, closed — ptr NULL — once the stream is
     * freed. With the marks on, only the stream enclosing it frees it: when
     * onCreate() lets go of that one's last reference, or writes to it past
     * its memory limit. While the stream is open, so is the one enclosing it. */
    const zend_resource *res = stream->res;
    php_stream *enclosing = stream->enclosing_stream;
    const uint32_t marked = stream->flags & PHP_STREAM_FLAG_NO_FCLOSE;
    const uint32_t enclosing_marked = enclosing != NULL ? enclosing->flags & PHP_STREAM_FLAG_NO_FCLOSE : 0;
    stream->flags |= PHP_STREAM_FLAG_NO_FCLOSE;
    if (enclosing != NULL) {
        enclosing->flags |= PHP_STREAM_FLAG_NO_FCLOSE;
    }
    orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    if (res->ptr != stream) {
        return;
    }
    stream->flags = (stream->flags & ~PHP_STREAM_FLAG_NO_FCLOSE) | marked;
    if (enclosing != NULL) {
        enclosing->flags = (enclosing->flags & ~PHP_STREAM_FLAG_NO_FCLOSE) | enclosing_marked;
    }
}

static ZEND_NAMED_FUNCTION(oxphp_stream_filter_append_hooked)
{
    oxphp_attach_filter_marked(oxphp_orig_stream_filter_append, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static ZEND_NAMED_FUNCTION(oxphp_stream_filter_prepend_hooked)
{
    oxphp_attach_filter_marked(oxphp_orig_stream_filter_prepend, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

/* Put `hooked` in place of the handler of `name` and of every other internal
 * function that shares it; `*orig` keeps the handler replaced. */
static void oxphp_close_hook_install(const char *name, size_t name_len, zif_handler *orig,
                                     zif_handler hooked)
{
    zend_function *fn = zend_hash_str_find_ptr(CG(function_table), name, name_len);
    if (fn == NULL || fn->type != ZEND_INTERNAL_FUNCTION) {
        return;
    }
    *orig = fn->internal_function.handler;
    ZEND_HASH_MAP_FOREACH_PTR(CG(function_table), fn) {
        if (fn->type == ZEND_INTERNAL_FUNCTION && fn->internal_function.handler == *orig) {
            fn->internal_function.handler = hooked;
        }
    } ZEND_HASH_FOREACH_END();
}

static void oxphp_close_hook_restore(zif_handler *orig, zif_handler hooked)
{
    if (*orig == NULL) {
        return;
    }
    zend_function *fn;
    ZEND_HASH_MAP_FOREACH_PTR(CG(function_table), fn) {
        if (fn->type == ZEND_INTERNAL_FUNCTION && fn->internal_function.handler == hooked) {
            fn->internal_function.handler = *orig;
        }
    } ZEND_HASH_FOREACH_END();
    *orig = NULL;
}

static void oxphp_fclose_hook_install(void)
{
    oxphp_close_hook_install(ZEND_STRL("fclose"), &oxphp_orig_fclose, oxphp_fclose_hooked);
    oxphp_close_hook_install(ZEND_STRL("pclose"), &oxphp_orig_pclose, oxphp_pclose_hooked);
    oxphp_hook_swap(ZEND_STRL("stream_filter_append"), oxphp_stream_filter_append_hooked,
                    &oxphp_orig_stream_filter_append);
    oxphp_hook_swap(ZEND_STRL("stream_filter_prepend"), oxphp_stream_filter_prepend_hooked,
                    &oxphp_orig_stream_filter_prepend);
}

static void oxphp_fclose_hook_restore(void)
{
    oxphp_hook_restore(ZEND_STRL("stream_filter_prepend"), oxphp_orig_stream_filter_prepend);
    oxphp_orig_stream_filter_prepend = NULL;
    oxphp_hook_restore(ZEND_STRL("stream_filter_append"), oxphp_orig_stream_filter_append);
    oxphp_orig_stream_filter_append = NULL;
    oxphp_close_hook_restore(&oxphp_orig_pclose, oxphp_pclose_hooked);
    oxphp_close_hook_restore(&oxphp_orig_fclose, oxphp_fclose_hooked);
}

/* ─── array_multisort() must not switch fibers mid-call ──
 *
 * Its comparisons call through ARRAYG(multisort_func), one per thread, which
 * the call points at its own table once its arguments are checked, and each
 * call puts back, as it returns, what it found there (php-src 8.4.27 / 8.5.12
 * ext/standard/array.c). Two sorts on one thread that suspend in a comparison —
 * two parked requests or tasks, or two userland Fibers — and return in another
 * order than they started leave the one still comparing calling through
 * another call's table, NULL, or a table already freed. Stock PHP crashes on
 * the userland case as well (GH-25519). The cell cannot travel with the fiber
 * instead, because array_globals_id is not exported from libphp.
 *
 * So switching is blocked for every call, in every mode: our suspend points
 * take their blocking path, and every userland Fiber method that switches
 * throws FiberError where stock PHP lets it through. Not oxphp_park_blocked:
 * that leaves userland fibers free, and a Fiber suspended in a comparison and
 * kept in a static would carry the raised counter past the end of the request,
 * and the worker would never park again. */
static zif_handler oxphp_orig_array_multisort = NULL;

static ZEND_NAMED_FUNCTION(oxphp_guarded_array_multisort)
{
    zend_fiber_switch_block();
    zend_try {
        oxphp_orig_array_multisort(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    } zend_catch {
        /* A bailout out of a comparison skips the unblock below, and the counter
         * is the thread's: left up, it would keep a worker from ever parking or
         * switching fibers again. */
        zend_fiber_switch_unblock();
        zend_bailout();
    } zend_end_try();
    zend_fiber_switch_unblock();
}

static void oxphp_array_multisort_guard_install(void)
{
    oxphp_hook_swap("array_multisort", sizeof("array_multisort") - 1,
                    oxphp_guarded_array_multisort, &oxphp_orig_array_multisort);
}

static void oxphp_array_multisort_guard_restore(void)
{
    oxphp_hook_restore("array_multisort", sizeof("array_multisort") - 1,
                       oxphp_orig_array_multisort);
    oxphp_orig_array_multisort = NULL;
}

/* ─── Scans that run user code in the middle ──────────────
 *
 * These calls hold one of PHP's scanners in the middle of a text while what they print, or
 * report about it, can run user code: an output handler, an error handler. The scanners'
 * state is the thread's. The language scanner saves the state it interrupts and puts it back
 * as it ends, and the INI scanner saves nothing. User code there that parked would let another
 * request scan meanwhile, and park in the middle of its own: the two end in the wrong order,
 * each with the other's text and stacks, or the INI scan frees the other's file name. So
 * nothing parks for the length of the call, and a wait in that code holds the thread. A
 * compile is held the same way, by its wrapper (oxphp_compile_begin()). A scan in a Fiber
 * the application started is not held: its state goes with the Fiber's stack.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/standard/basic_functions.c highlight_file(),
 *       highlight_string(), parse_ini_file(), parse_ini_string(); ext/tokenizer/tokenizer.c;
 *       Zend/zend_ini_parser.y ini_error(); Zend/zend_ini_scanner.l shutdown_ini_scanner() */
#define OXPHP_SCANS(X)                                                \
    X(HIGHLIGHT_FILE, "highlight_file", oxphp_language_scan_held)     \
    X(SHOW_SOURCE, "show_source", oxphp_language_scan_held)           \
    X(HIGHLIGHT_STRING, "highlight_string", oxphp_language_scan_held) \
    X(TOKEN_GET_ALL, "token_get_all", oxphp_language_scan_held)       \
    X(PARSE_INI_FILE, "parse_ini_file", oxphp_ini_scan_held)          \
    X(PARSE_INI_STRING, "parse_ini_string", oxphp_ini_scan_held)

enum {
#define OXPHP_SCAN_ID(id, name, held) OXPHP_SCAN_##id,
    OXPHP_SCANS(OXPHP_SCAN_ID)
#undef OXPHP_SCAN_ID
    OXPHP_SCAN_COUNT
};

static zif_handler oxphp_orig_scans[OXPHP_SCAN_COUNT];
static zif_handler oxphp_orig_tokenize = NULL;

#define OXPHP_SCAN_HOOK(id, name, held)                                            \
    static ZEND_NAMED_FUNCTION(oxphp_scan_##id)                                    \
    {                                                                              \
        held(oxphp_orig_scans[OXPHP_SCAN_##id], INTERNAL_FUNCTION_PARAM_PASSTHRU); \
    }
OXPHP_SCANS(OXPHP_SCAN_HOOK)
#undef OXPHP_SCAN_HOOK

static ZEND_NAMED_FUNCTION(oxphp_scan_tokenize)
{
    oxphp_language_scan_held(oxphp_orig_tokenize, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

/* PhpToken::tokenize() of the tokenizer, which can be built without. A class extending
 * PhpToken copies the method as it is declared, after this. */
static zend_function *oxphp_tokenize_method(void)
{
    const zend_class_entry *ce = zend_hash_str_find_ptr(CG(class_table), "phptoken", sizeof("phptoken") - 1);
    zend_function *fn = ce != NULL ? zend_hash_str_find_ptr(&ce->function_table, "tokenize", sizeof("tokenize") - 1)
                                   : NULL;
    return fn != NULL && fn->type == ZEND_INTERNAL_FUNCTION ? fn : NULL;
}

static void oxphp_scan_guards_install(void)
{
#define OXPHP_SCAN_SWAP(id, name, held) \
    oxphp_hook_swap(name, sizeof(name) - 1, oxphp_scan_##id, &oxphp_orig_scans[OXPHP_SCAN_##id]);
    OXPHP_SCANS(OXPHP_SCAN_SWAP)
#undef OXPHP_SCAN_SWAP
    zend_function *tokenize = oxphp_tokenize_method();
    if (tokenize != NULL) {
        oxphp_orig_tokenize = tokenize->internal_function.handler;
        tokenize->internal_function.handler = oxphp_scan_tokenize;
    }
}

static void oxphp_scan_guards_restore(void)
{
#define OXPHP_SCAN_PUT_BACK(id, name, held)                                              \
    oxphp_hook_restore(name, sizeof(name) - 1, oxphp_orig_scans[OXPHP_SCAN_##id]); \
    oxphp_orig_scans[OXPHP_SCAN_##id] = NULL;
    OXPHP_SCANS(OXPHP_SCAN_PUT_BACK)
#undef OXPHP_SCAN_PUT_BACK
    zend_function *tokenize = oxphp_tokenize_method();
    if (tokenize != NULL && oxphp_orig_tokenize != NULL) {
        tokenize->internal_function.handler = oxphp_orig_tokenize;
    }
    oxphp_orig_tokenize = NULL;
}

/* ─── session_start() and the session slot ───────────────
 *
 * One session at a time is open on a worker: the files handler locks the session
 * it opens, and a second open of the same id on the same thread would wait for
 * that lock holding the thread the first one needs to let it go. So
 * session_start() in a request on the event loop waits while another request on
 * the worker has its session open — parked with it — or is ahead of it in line
 * for the slot; see oxphp_session_slot_wait_needed().
 *
 * The wait parks the request the way sleep() does, a quarter of a second at a
 * time, and the scheduler wakes it the moment the slot is free. A drain and a
 * cancellation reach it as they reach a sleep, and its deadline at the first
 * of those wakes past it. Where it cannot park —
 * under a userland fiber scheduler, or with switching or parking blocked
 * (oxphp_fiber_sleep_us() refuses both) — it cannot wait
 * at all, because what it is waiting for runs on this same thread, so while
 * another request holds the session session_start() fails there the way it
 * fails when the store cannot be opened: a warning, and false.
 *
 * Installed whatever RUNTIME_HOOKS says, because the session is one per thread
 * whatever suspends a request. Outside a request fiber — the blocking path, the
 * other modes, the CLI, an async task on its own thread — it passes straight
 * through. */
static zif_handler oxphp_orig_session_start = NULL;

#define OXPHP_SESSION_SLOT_POLL_US 250000

static ZEND_NAMED_FUNCTION(oxphp_gated_session_start)
{
    oxphp_request_fiber *self = oxphp_current_fiber;
    if (self == NULL || self->task_mode || !oxphp_session_slot_wait_needed(self)) {
        oxphp_orig_session_start(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        return;
    }

    int rc = 1;
    oxphp_session_slot_wait_begin(self);
    zend_try {
        /* A resume past the request's deadline only raises EG(timed_out), which
         * the engine acts on once PHP code runs again: a wait that went back to
         * sleep would carry it until the slot came free, and open the session
         * before the request was ended. */
        while (rc == 1 && !zend_atomic_bool_load_ex(&EG(timed_out))
               && oxphp_session_slot_wait_needed(self)) {
            rc = oxphp_fiber_sleep_us(OXPHP_SESSION_SLOT_POLL_US);
        }
    } zend_catch {
        /* A drain ends the wait with a bailout. Left in line, the request would
         * hold up everyone behind it for as long as its shutdown functions
         * ran. */
        oxphp_session_slot_wait_end(self);
        zend_bailout();
    } zend_end_try();
    oxphp_session_slot_wait_end(self);

    if (rc == OXPHP_FIBER_UNWIND) {
        return;
    }
    if (rc < 0) {
        oxphp_throw_exception("OxPHP\\Async\\AsyncException", "Async task cancelled", 0);
        return;
    }
    if (rc == 0 && !oxphp_session_slot_held_by_other(self)) {
        /* Only behind others in line, with nothing holding the slot: one that
         * cannot wait takes it ahead of them rather than fail, and they wait for
         * it as they would for any request holding it. */
        oxphp_orig_session_start(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        return;
    }
    if (rc == 0) {
        php_error_docref(NULL, E_WARNING,
                         "Cannot start a session while another request on this worker has "
                         "one open, from a context that cannot wait for it to close (a "
                         "userland fiber scheduler owns it, or the request cannot be "
                         "suspended here)");
        RETURN_FALSE;
    }
    if (zend_atomic_bool_load_ex(&EG(timed_out))) {
        /* Out of time: back to PHP without a session, where the engine's check
         * after an internal call ends the request at this one, before the
         * caller sees what it returned.
         *
         * SYNC: php-src Zend/zend_execute.c ZEND_VM_FCALL_INTERRUPT_CHECK;
         *       ext/opcache/jit/zend_jit_ir.c zend_jit_do_fcall() */
        RETURN_FALSE;
    }
    oxphp_orig_session_start(INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

/* Swapped on the startup thread, as the filter guard is. A build without the
 * session extension has no such function, and the gate is never installed. */
static void oxphp_session_gate_install(void)
{
    oxphp_hook_swap("session_start", sizeof("session_start") - 1,
                    oxphp_gated_session_start, &oxphp_orig_session_start);
}

static void oxphp_session_gate_restore(void)
{
    oxphp_hook_restore("session_start", sizeof("session_start") - 1,
                       oxphp_orig_session_start);
    oxphp_orig_session_start = NULL;
}

/* set_exception_handler() and the functions beside it, acting on the handler a
 * worker hides from the user code it runs after a bailout while it is hidden
 * (see oxphp_exception_handler_hide()), with upstream's semantics: a request
 * that takes its handler off in a destructor still takes it off when a fatal is
 * what runs that destructor. Elsewhere the builtins themselves. Swapped on the
 * startup thread, as the session gate is.
 * SYNC: php-src/Zend/zend_builtin_functions.c set_exception_handler(),
 *       restore_exception_handler(), get_exception_handler() */
static zif_handler oxphp_orig_set_exception_handler = NULL;
static zif_handler oxphp_orig_restore_exception_handler = NULL;
#if PHP_VERSION_ID >= 80500
static zif_handler oxphp_orig_get_exception_handler = NULL;
#endif

/* A stream still open when its request ends ends cut short if the request has
 * failed. An exception that leaves user code PHP calls there with no frame
 * beneath it, a shutdown function or a destructor, goes to the handler set with
 * set_exception_handler(), and PHP counts it as handled: nothing marks the
 * request failed, and the stream would end as complete. So from then on, the
 * handler in the slot is wrapped: the slot holds a closure that marks the
 * request failed and calls the handler, which sits on the handler stack right
 * below it.
 *
 * The pair counts as the handler alone. set_exception_handler() and
 * restore_exception_handler() unwrap it, act as PHP's own, and wrap what they
 * leave in the slot, so they push, pop and return what PHP would; and
 * get_exception_handler() returns the handler. The engine calls the slot by
 * pushing it above the handler and taking it back after
 * (zend_user_exception_handler()), so wherever the closure sits, its handler is
 * the entry under it.
 * SYNC: php-src/Zend/zend.c zend_user_exception_handler();
 *       php-src/Zend/zend_builtin_functions.c set_exception_handler() */
static zend_internal_function oxphp_wrapped_handler_fn;
/* One argument, the exception: a debug build of PHP ends a call that passes an
 * internal function more arguments than it declares with a fatal error
 * (zend_internal_call_should_throw(), Zend/zend_execute.c, PHP-8.4 to 8.6). */
ZEND_BEGIN_ARG_INFO_EX(arginfo_oxphp_wrapped_handler, 0, 0, 1)
    ZEND_ARG_INFO(0, exception)
ZEND_END_ARG_INFO()
#if PHP_VERSION_ID >= 80600
/* From 8.6 an internal function carries zend_arg_info, converted from what the
 * macros make, as zend_register_functions() converts it (Zend/zend_API.c). The
 * engine reads it on every call up to num_args (zend_check_arg_send_type()). */
static zend_arg_info oxphp_wrapped_handler_arg_info[2];
#endif
/* Set until the next request starts (RINIT). */
static __thread bool oxphp_exception_handler_wrapping = false;

static bool oxphp_exception_handler_is_wrapper(const zval *handler)
{
    if (Z_TYPE_P(handler) != IS_OBJECT || Z_OBJCE_P(handler) != zend_ce_closure) {
        return false;
    }
    const zend_function *fn = zend_get_closure_method_def(Z_OBJ_P(handler));
    return fn->type == ZEND_INTERNAL_FUNCTION
        && fn->common.function_name == oxphp_wrapped_handler_fn.function_name;
}

static ZEND_NAMED_FUNCTION(oxphp_wrapped_handler)
{
    oxphp_bridge_mark_request_failed();

    zend_stack *stack = &EG(user_exception_handlers);
    int count = zend_stack_count(stack);
    if (UNEXPECTED(ZEND_NUM_ARGS() != 1 || count < 2)) {
        return;
    }
    /* A copy: the handler can push onto the stack, which moves its entries. */
    zval handler, retval;
    ZVAL_COPY(&handler, (zval *)zend_stack_base(stack) + count - 2);
    call_user_function(NULL, NULL, &handler, &retval, 1, ZEND_CALL_ARG(execute_data, 1));
    zval_ptr_dtor(&retval);
    zval_ptr_dtor(&handler);
}

static void oxphp_exception_handler_rewrap(void)
{
    zval *slot = &EG(user_exception_handler);
    if (!oxphp_exception_handler_wrapping || oxphp_exception_handler_is_wrapper(slot)) {
        return;
    }
    zend_stack *stack = &EG(user_exception_handlers);
    if (Z_ISUNDEF_P(slot)) {
        /* An empty slot gets back the top of the stack: when the engine's call
         * of the handler returns, and on restore_exception_handler() after
         * set_exception_handler(null). A wrapper pushed above that handler comes
         * back into the slot with it, as the pair. */
        zval *top = zend_stack_top(stack);
        if (top == NULL || Z_ISUNDEF_P(top) || oxphp_exception_handler_is_wrapper(top)) {
            return;
        }
        zval wrapper;
        zend_create_closure(&wrapper, (zend_function *)&oxphp_wrapped_handler_fn, NULL, NULL, NULL);
        zend_stack_push(stack, &wrapper);
        return;
    }
    /* Made before the push: running out of memory between the two would leave
     * the handler owned by both the slot and the stack, freed twice at the
     * request's end. */
    zval wrapper;
    zend_create_closure(&wrapper, (zend_function *)&oxphp_wrapped_handler_fn, NULL, NULL, NULL);
    zend_stack_push(stack, slot);
    ZVAL_COPY_VALUE(slot, &wrapper);
}

static void oxphp_exception_handler_wrap(void)
{
    oxphp_exception_handler_wrapping = true;
    oxphp_exception_handler_rewrap();
}

static void oxphp_exception_handler_unwrap(void)
{
    zval *slot = &EG(user_exception_handler);
    if (EXPECTED(!oxphp_exception_handler_is_wrapper(slot))) {
        return;
    }
    zval wrapper;
    ZVAL_COPY_VALUE(&wrapper, slot);
    zval *handler = zend_stack_top(&EG(user_exception_handlers));
    ZEND_ASSERT(handler != NULL);
    if (handler == NULL) {
        ZVAL_UNDEF(slot);
    } else {
        ZVAL_COPY_VALUE(slot, handler);
        zend_stack_del_top(&EG(user_exception_handlers));
    }
    /* A closure of an internal function, bound to nothing: no user code. */
    zval_ptr_dtor(&wrapper);
}

static ZEND_NAMED_FUNCTION(oxphp_set_exception_handler_hook)
{
    zval *slot;
    zend_stack *stack;
    if (EXPECTED(!oxphp_exception_handler_state(&slot, &stack))) {
        oxphp_exception_handler_unwrap();
        oxphp_orig_set_exception_handler(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        /* Checking the callable can autoload, and user code there can wrap the
         * slot again before the builtin reads it: what it read was pushed last,
         * with its handler below. */
        if (UNEXPECTED(oxphp_exception_handler_is_wrapper(return_value))) {
            zend_stack *handlers = &EG(user_exception_handlers);
            zval_ptr_dtor(return_value);
            ZVAL_COPY(return_value,
                      (zval *)zend_stack_base(handlers) + zend_stack_count(handlers) - 2);
        }
        oxphp_exception_handler_rewrap();
        return;
    }

    zend_fcall_info fci;
    zend_fcall_info_cache fcc;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_FUNC_OR_NULL(fci, fcc)
    ZEND_PARSE_PARAMETERS_END();

    /* Asked again: checking a callable can autoload, which is user code. */
    if (!oxphp_exception_handler_state(&slot, &stack)) {
        slot = &EG(user_exception_handler);
        stack = &EG(user_exception_handlers);
    }
    if (!Z_ISUNDEF_P(slot)) {
        ZVAL_COPY(return_value, slot);
    }
    zend_stack_push(stack, slot);
    if (!ZEND_FCI_INITIALIZED(fci)) {
        ZVAL_UNDEF(slot);
        return;
    }
    ZVAL_COPY(slot, &fci.function_name);
}

static ZEND_NAMED_FUNCTION(oxphp_restore_exception_handler_hook)
{
    zval *slot;
    zend_stack *stack;
    if (EXPECTED(!oxphp_exception_handler_state(&slot, &stack))) {
        oxphp_exception_handler_unwrap();
        oxphp_orig_restore_exception_handler(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        oxphp_exception_handler_rewrap();
        return;
    }

    ZEND_PARSE_PARAMETERS_NONE();

    /* The handler taken off is released last, with the slot already settled:
     * releasing it can run a destructor, which can set a handler of its own. */
    zval old;
    ZVAL_COPY_VALUE(&old, slot);
    zval *top = zend_stack_top(stack);
    if (top == NULL) {
        ZVAL_UNDEF(slot);
    } else {
        ZVAL_COPY_VALUE(slot, top);
        zend_stack_del_top(stack);
    }
    zval_ptr_dtor(&old);
    RETURN_TRUE;
}

#if PHP_VERSION_ID >= 80500
static ZEND_NAMED_FUNCTION(oxphp_get_exception_handler_hook)
{
    zval *slot;
    zend_stack *stack;
    if (EXPECTED(!oxphp_exception_handler_state(&slot, &stack))) {
        if (EXPECTED(!oxphp_exception_handler_is_wrapper(&EG(user_exception_handler)))) {
            oxphp_orig_get_exception_handler(INTERNAL_FUNCTION_PARAM_PASSTHRU);
            return;
        }
        slot = zend_stack_top(&EG(user_exception_handlers));
    }

    ZEND_PARSE_PARAMETERS_NONE();

    if (!Z_ISUNDEF_P(slot)) {
        RETURN_COPY(slot);
    }
}
#endif

static void oxphp_exception_handler_hooks_install(void)
{
    memset(&oxphp_wrapped_handler_fn, 0, sizeof(oxphp_wrapped_handler_fn));
    oxphp_wrapped_handler_fn.type = ZEND_INTERNAL_FUNCTION;
    oxphp_wrapped_handler_fn.fn_flags = ZEND_ACC_PUBLIC;
    oxphp_wrapped_handler_fn.function_name = zend_string_init_interned(
        "oxphp exception handler", sizeof("oxphp exception handler") - 1, 1);
    oxphp_wrapped_handler_fn.handler = oxphp_wrapped_handler;
    oxphp_wrapped_handler_fn.num_args = 1;
    oxphp_wrapped_handler_fn.required_num_args = 1;
#if PHP_VERSION_ID >= 80600
    zend_convert_internal_arg_info(&oxphp_wrapped_handler_arg_info[0],
                                   &arginfo_oxphp_wrapped_handler[0], true, true);
    zend_convert_internal_arg_info(&oxphp_wrapped_handler_arg_info[1],
                                   &arginfo_oxphp_wrapped_handler[1], false, true);
    oxphp_wrapped_handler_fn.arg_info = oxphp_wrapped_handler_arg_info + 1;
#else
    oxphp_wrapped_handler_fn.arg_info =
        (zend_internal_arg_info *)arginfo_oxphp_wrapped_handler + 1;
#endif
    oxphp_bridge_set_wrap_exception_handler_fn(oxphp_exception_handler_wrap);

    oxphp_hook_swap("set_exception_handler", sizeof("set_exception_handler") - 1,
                    oxphp_set_exception_handler_hook, &oxphp_orig_set_exception_handler);
    oxphp_hook_swap("restore_exception_handler", sizeof("restore_exception_handler") - 1,
                    oxphp_restore_exception_handler_hook,
                    &oxphp_orig_restore_exception_handler);
#if PHP_VERSION_ID >= 80500
    oxphp_hook_swap("get_exception_handler", sizeof("get_exception_handler") - 1,
                    oxphp_get_exception_handler_hook, &oxphp_orig_get_exception_handler);
#endif
}

static void oxphp_exception_handler_hooks_restore(void)
{
    oxphp_hook_restore("set_exception_handler", sizeof("set_exception_handler") - 1,
                       oxphp_orig_set_exception_handler);
    oxphp_hook_restore("restore_exception_handler", sizeof("restore_exception_handler") - 1,
                       oxphp_orig_restore_exception_handler);
#if PHP_VERSION_ID >= 80500
    oxphp_hook_restore("get_exception_handler", sizeof("get_exception_handler") - 1,
                       oxphp_orig_get_exception_handler);
#endif
}

/* set_error_handler() and restore_error_handler(), past which a call of the
 * handler that has returned is not told from one cut short: see
 * oxphp_fiber_error_handler_changing() in ext/oxphp_fiber.c. Swapped on the
 * startup thread, as the session gate is. */
static zif_handler oxphp_orig_set_error_handler = NULL;
static zif_handler oxphp_orig_restore_error_handler = NULL;

static ZEND_NAMED_FUNCTION(oxphp_set_error_handler_hook)
{
    oxphp_fiber_error_handler_changing();
    oxphp_orig_set_error_handler(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    oxphp_fiber_error_handler_changed();
}

static ZEND_NAMED_FUNCTION(oxphp_restore_error_handler_hook)
{
    oxphp_fiber_error_handler_changing();
    oxphp_orig_restore_error_handler(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    oxphp_fiber_error_handler_changed();
}

/* pcntl_signal() allocates the entries signals are queued in when it has none to
 * spare; see oxphp_fiber_pcntl_note_entries(). */
static zif_handler oxphp_orig_pcntl_signal = NULL;

static ZEND_NAMED_FUNCTION(oxphp_pcntl_signal_hook)
{
    const bool allocates = oxphp_fiber_pcntl_is_out_of_entries();
    oxphp_orig_pcntl_signal(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    if (allocates) {
        oxphp_fiber_pcntl_note_entries();
    }
}

static void oxphp_error_handler_hooks_install(void)
{
    oxphp_hook_swap("set_error_handler", sizeof("set_error_handler") - 1,
                    oxphp_set_error_handler_hook, &oxphp_orig_set_error_handler);
    oxphp_hook_swap("restore_error_handler", sizeof("restore_error_handler") - 1,
                    oxphp_restore_error_handler_hook, &oxphp_orig_restore_error_handler);
}

static void oxphp_error_handler_hooks_restore(void)
{
    oxphp_hook_restore("set_error_handler", sizeof("set_error_handler") - 1,
                       oxphp_orig_set_error_handler);
    oxphp_hook_restore("restore_error_handler", sizeof("restore_error_handler") - 1,
                       oxphp_orig_restore_error_handler);
}

#ifdef HAVE_PUTENV
/* ─── putenv() across the threads of the process ──────── */

/* PHP's putenv() keeps, per thread, the string environ held for the name before
 * it — a pointer into environ, not a copy — and its destructor puts that string
 * back. environ is the process's, so with two threads on one name the one that
 * set it first, letting go first, puts back the value from before both while the
 * other still has it set, and frees its own string, which the other one's entry
 * holds as the value it will put back. So the strings are tracked here for the
 * whole process instead, and a thread letting go of a name changes environ only
 * where it shows that thread's own setting.
 *
 * One record per name some thread holds: the settings its live entries are for,
 * the one environ shows last, and what environ held for the name before the
 * first of them, which is not ours to free. Guarded by tsrm_env_lock(), which
 * every putenv(), and every destruction of a thread's table, runs under. */
typedef struct {
    char *string;
    uint32_t holders; /* the entries for it */
    bool boot;        /* a worker's bootstrap made it */
} oxphp_env_setting;

typedef struct oxphp_env_name {
    struct oxphp_env_name *next;
    char *before;
    oxphp_env_setting **held;
    uint32_t held_count;
    uint32_t held_size;
    size_t name_len;
    char name[];
} oxphp_env_name;

static oxphp_env_name *oxphp_env_names = NULL;

/* An entry of BG(putenv_ht). Only this file makes them, and only
 * oxphp_putenv_entry_dtor() frees them: what PHP keeps there besides, the value
 * replaced, is what the records above stand in for. */
typedef struct {
    oxphp_env_setting *setting;
    zend_string *key;
    bool own; /* this thread made the setting, rather than relies on another's */
} oxphp_putenv_entry;

/* environ's string for the name, matched as PHP's putenv() matches it. */
static char *oxphp_environ_string(const zend_string *key)
{
    for (char **env = environ; env != NULL && *env != NULL; env++) {
        if (!strncmp(*env, ZSTR_VAL(key), ZSTR_LEN(key)) && (*env)[ZSTR_LEN(key)] == '=') {
            return *env;
        }
    }
    return NULL;
}

static oxphp_env_name **oxphp_env_name_link(const zend_string *key)
{
    oxphp_env_name **link = &oxphp_env_names;
    while (*link != NULL && !zend_string_equals_cstr(key, (*link)->name, (*link)->name_len)) {
        link = &(*link)->next;
    }
    return link;
}

/* The name's record, made on the first hold. No thread holds the name then, so
 * what environ shows for it is no thread's setting. */
static oxphp_env_name *oxphp_env_name_hold(const zend_string *key)
{
    oxphp_env_name **link = oxphp_env_name_link(key);
    if (*link == NULL) {
        oxphp_env_name *name = pemalloc(sizeof(*name) + ZSTR_LEN(key) + 1, 1);
        memcpy(name->name, ZSTR_VAL(key), ZSTR_LEN(key) + 1);
        name->name_len = ZSTR_LEN(key);
        name->before = oxphp_environ_string(key);
        name->held = NULL;
        name->held_count = 0;
        name->held_size = 0;
        name->next = NULL;
        *link = name;
    }
    return *link;
}

/* On top: environ shows it now. */
static void oxphp_env_name_push(oxphp_env_name *name, oxphp_env_setting *setting)
{
    if (name->held_count == name->held_size) {
        name->held_size = name->held_size ? name->held_size * 2 : 2;
        name->held = perealloc(name->held, name->held_size * sizeof(*name->held), 1);
    }
    name->held[name->held_count++] = setting;
}

static void oxphp_env_name_take_off(oxphp_env_name *name, const oxphp_env_setting *setting)
{
    uint32_t at = 0;
    while (name->held[at] != setting) {
        at++;
    }
    name->held_count--;
    memmove(&name->held[at], &name->held[at + 1],
            (name->held_count - at) * sizeof(*name->held));
}

static void oxphp_env_name_forget_if_unheld(const zend_string *key)
{
    oxphp_env_name **link = oxphp_env_name_link(key);
    oxphp_env_name *name = *link;
    if (name != NULL && name->held_count == 0) {
        *link = name->next;
        pefree(name->held, 1);
        pefree(name, 1);
    }
}

/* What the end of a setting's last entry does to environ: where environ shows
 * the setting — its string, or no string for the unsetting form — it shows the
 * newest one still held instead, or else what it held before them all.
 * Elsewhere it already shows another thread's, which stays. */
static void oxphp_env_name_drop(const zend_string *key, oxphp_env_setting *setting)
{
    if (--setting->holders > 0) {
        return;
    }
    oxphp_env_name *name = *oxphp_env_name_link(key);
    ZEND_ASSERT(name != NULL);
    oxphp_env_name_take_off(name, setting);
    const char *shown = oxphp_environ_string(key);
    if (strchr(setting->string, '=') ? shown == setting->string : shown == NULL) {
        char *next = name->held_count ? name->held[name->held_count - 1]->string : name->before;
        if (next != NULL && strchr(next, '=') != NULL) {
            putenv(next);
        } else {
            unsetenv(ZSTR_VAL(key));
        }
    }
    free(setting->string);
    pefree(setting, 1);
    oxphp_env_name_forget_if_unheld(key);
}

/* SYNC: php-src/ext/standard/basic_functions.c php_putenv_destructor() */
static void oxphp_putenv_entry_dtor(zval *zv)
{
    oxphp_putenv_entry *pe = Z_PTR_P(zv);
    oxphp_env_name_drop(pe->key, pe->setting);
#ifdef HAVE_TZSET
    if (zend_string_equals_literal_ci(pe->key, "TZ")) {
        tzset();
    }
#endif
    zend_string_release(pe->key);
    efree(pe);
}

/* From the start of a worker's PHP request to its serve loop: what the script sets past
 * the loop is no other worker's to rely on. */
static __thread bool oxphp_putenv_booting = false;

/* putenv() in full rather than around the builtin, for the record above to be
 * taken under the lock the change to environ is made under: taken after it, a
 * thread setting the same name in between would be read as what environ held
 * before both. The request that called it is recorded against the name, so that
 * a worker can put the variable back when that request ends — see
 * oxphp_scheduler_own_putenv(); outside the serve loop and the task scheduler
 * that records nothing.
 *
 * SYNC: php-src/ext/standard/basic_functions.c PHP_FUNCTION(putenv), the
 *       branch built with unsetenv(); its argument is a path from 8.6 on */
static ZEND_NAMED_FUNCTION(oxphp_putenv_hook)
{
    char *setting;
    size_t setting_len;

    ZEND_PARSE_PARAMETERS_START(1, 1)
#if PHP_VERSION_ID >= 80600
        Z_PARAM_PATH(setting, setting_len)
#else
        Z_PARAM_STRING(setting, setting_len)
#endif
    ZEND_PARSE_PARAMETERS_END();

    if (setting_len == 0 || setting[0] == '=') {
        zend_argument_value_error(1, "must have a valid syntax");
        RETURN_THROWS();
    }

    const char *eq = strchr(setting, '=');
    char *string = zend_strndup(setting, setting_len);
    zend_string *key = zend_string_init(setting, eq ? (size_t)(eq - setting) : setting_len, 0);

    tsrm_env_lock();
    /* Before anything is put in: RINIT makes the table anew with PHP's. */
    BG(putenv_ht).pDestructor = oxphp_putenv_entry_dtor;
    /* A bootstrap changing what it set itself changes that setting, for the workers
     * that rely on it as well: one of its own would leave them with the value in
     * between once this worker exits. */
    const oxphp_putenv_entry *entry = zend_hash_find_ptr(&BG(putenv_ht), key);
    oxphp_env_setting *changed =
        oxphp_putenv_booting && entry != NULL && entry->own ? entry->setting : NULL;
    if (changed == NULL) {
        /* The thread's own entry for the name goes first, as in PHP, and may take
         * the name's record with it. */
        zend_hash_del(&BG(putenv_ht), key);
    }
    oxphp_env_name *name = oxphp_env_name_hold(key);
    if (!eq) {
        unsetenv(string);
    }
    const bool set = !eq || putenv(string) == 0;
    if (set) {
        if (changed != NULL) {
            oxphp_env_name_take_off(name, changed);
            free(changed->string);
            changed->string = string;
            oxphp_env_name_push(name, changed);
        } else {
            oxphp_env_setting *made = pemalloc(sizeof(*made), 1);
            *made = (oxphp_env_setting) {string, 1, oxphp_putenv_booting};
            oxphp_env_name_push(name, made);
            oxphp_putenv_entry pe = {made, zend_string_copy(key), true};
            zend_hash_add_mem(&BG(putenv_ht), key, &pe, sizeof(pe));
        }
#ifdef HAVE_TZSET
        if (zend_string_equals_literal_ci(key, "TZ")) {
            tzset();
        }
#endif
    } else {
        oxphp_env_name_forget_if_unheld(key);
    }
    tsrm_env_unlock();

    if (!set) {
        free(string);
    }
    zend_string_release(key);
    oxphp_fiber_note_putenv(setting, setting_len, set);
    RETURN_BOOL(set);
}

/* Have this worker hold, for each name its own bootstrap did not set, what
 * another worker's did. A bootstrap that finds a variable set may leave it at
 * that, as a .env loader that does not overwrite does, and then relies on it for
 * as long as the worker runs, past the exit of the one that set it. The setting
 * is shared, not copied, so that it stands as its bootstrap leaves it.
 *
 * Asked as the worker's PHP request starts, for a holder that exits during this
 * bootstrap, and again past the bootstrap, for what another set during it. */
static void oxphp_putenv_hold_bootstraps(bool booting)
{
    oxphp_putenv_booting = booting;
    tsrm_env_lock();
    BG(putenv_ht).pDestructor = oxphp_putenv_entry_dtor;
    for (oxphp_env_name *name = oxphp_env_names; name != NULL; name = name->next) {
        if (zend_hash_str_exists(&BG(putenv_ht), name->name, name->name_len)) {
            continue;
        }
        for (uint32_t i = name->held_count; i-- > 0;) {
            if (name->held[i]->boot) {
                oxphp_putenv_entry pe = {name->held[i],
                                         zend_string_init(name->name, name->name_len, 0), false};
                pe.setting->holders++;
                zend_hash_add_mem(&BG(putenv_ht), pe.key, &pe, sizeof(pe));
                break;
            }
        }
    }
    tsrm_env_unlock();
}

/* The builtin, put back at shutdown. */
static zif_handler oxphp_orig_putenv = NULL;

/* Swapped on the startup thread, as the session gate is. */
static void oxphp_putenv_hook_install(void)
{
    oxphp_hook_swap("putenv", sizeof("putenv") - 1,
                    oxphp_putenv_hook, &oxphp_orig_putenv);
}

static void oxphp_putenv_hook_restore(void)
{
    oxphp_hook_restore("putenv", sizeof("putenv") - 1, oxphp_orig_putenv);
    oxphp_orig_putenv = NULL;
}
#endif

/* unregister_tick_function(), made to take off a request's entry before the
 * worker script's of the same callable, and with the scheduler told an entry may
 * have left the list, so that the script's ones it keeps apart are known by
 * entries still on it — see oxphp_scheduler_own_registrations(). */
static zif_handler oxphp_orig_unregister_tick_function = NULL;

static ZEND_NAMED_FUNCTION(oxphp_unregister_tick_function_hook)
{
    oxphp_fiber_note_tick_function_unregistering();
    oxphp_orig_unregister_tick_function(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    oxphp_fiber_note_tick_function_unregistered();
}

/* chdir(), with the move recorded for the scheduler, which puts each request
 * and task it runs in its own directory — see oxphp_cwd_own(). Swapped before
 * OPcache's post-startup wraps the same handler, so its wrapper calls this one.
 *
 * SYNC: php-src/ext/standard/dir.c PHP_FUNCTION(chdir) */
static zif_handler oxphp_orig_chdir = NULL;

static ZEND_NAMED_FUNCTION(oxphp_chdir_hook)
{
    oxphp_orig_chdir(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    if (Z_TYPE_P(return_value) == IS_TRUE) {
        oxphp_fiber_note_chdir();
    }
}

static void oxphp_chdir_hook_install(void)
{
    oxphp_hook_swap("chdir", sizeof("chdir") - 1, oxphp_chdir_hook, &oxphp_orig_chdir);
}

static void oxphp_chdir_hook_restore(void)
{
    oxphp_hook_restore("chdir", sizeof("chdir") - 1, oxphp_orig_chdir);
    oxphp_orig_chdir = NULL;
}

/* mb_regex_encoding(), with a change recorded for the scheduler, which has to ask
 * the function itself what the encoding is — see oxphp_mb_regex_take(). */
static zif_handler oxphp_orig_mb_regex_encoding = NULL;

static ZEND_NAMED_FUNCTION(oxphp_mb_regex_encoding_hook)
{
    oxphp_orig_mb_regex_encoding(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    if (Z_TYPE_P(return_value) == IS_TRUE) {
        oxphp_fiber_note_mb_regex_encoding();
    }
}

/* The builtin umask() handler, kept only to be put back at shutdown: the
 * replacement (oxphp_umask_replacement) does not call it. */
static zif_handler oxphp_orig_umask = NULL;

/* setlocale() per PHP thread. libc's setlocale() changes the locale of the
 * whole process, and outside Windows PHP's setlocale() calls it as it is
 * (try_setlocale_str, ext/standard/string.c, 8.4.27 and 8.5.12): a request's
 * change applies to the requests running on every other thread, and the end of
 * a request that made one puts the process back to "C", LC_CTYPE "C.UTF-8",
 * under them (basic RSHUTDOWN, on BG(locale_changed)). Here every PHP thread
 * runs under a locale object of its own (uselocale()), and setlocale() replaces
 * that object.
 *
 * The names setlocale() returns, and the LC_ALL name a later call has to take
 * back, are libc's own: "" means whatever the environment names, and glibc and
 * musl resolve and spell names differently. So newlocale() resolves each
 * category's name, nl_langinfo_l() reads it back, and the LC_ALL name is put
 * together from them as libc puts it together. Once the server's names are
 * copied at the first request, setlocale() in a request neither reads nor
 * changes the process locale: a C extension may change that from any thread at
 * any moment — intl's NumberFormatter::parse() does, for LC_NUMERIC. A query
 * from such an extension answers the process locale, not its thread's. */
static zif_handler oxphp_orig_setlocale = NULL;

/* Every category setlocale() takes besides LC_ALL, in libc's order, which its
 * LC_ALL name follows; glibc has six musl lacks. */
static const int oxphp_locale_cat[] = {
    LC_CTYPE, LC_NUMERIC, LC_TIME, LC_COLLATE, LC_MONETARY, LC_MESSAGES,
#ifdef LC_IDENTIFICATION
    LC_PAPER, LC_NAME, LC_ADDRESS, LC_TELEPHONE, LC_MEASUREMENT, LC_IDENTIFICATION,
#endif
};
static const int oxphp_locale_mask[] = {
    LC_CTYPE_MASK, LC_NUMERIC_MASK, LC_TIME_MASK, LC_COLLATE_MASK, LC_MONETARY_MASK,
    LC_MESSAGES_MASK,
#ifdef LC_IDENTIFICATION
    LC_PAPER_MASK, LC_NAME_MASK, LC_ADDRESS_MASK, LC_TELEPHONE_MASK, LC_MEASUREMENT_MASK,
    LC_IDENTIFICATION_MASK,
#endif
};
#define OXPHP_LOCALE_NCAT (sizeof(oxphp_locale_cat) / sizeof(oxphp_locale_cat[0]))
_Static_assert(sizeof(oxphp_locale_cat) == sizeof(oxphp_locale_mask),
               "one mask per locale category");
_Static_assert(LC_CTYPE == 0 && LC_NUMERIC == 1 && LC_TIME == 2 && LC_COLLATE == 3
               && LC_MONETARY == 4 && LC_MESSAGES == 5 && LC_ALL == 6,
               "oxphp_locale_cat is in libc's category order");
#ifdef LC_IDENTIFICATION
_Static_assert(LC_PAPER == 7 && LC_NAME == 8 && LC_ADDRESS == 9 && LC_TELEPHONE == 10
               && LC_MEASUREMENT == 11 && LC_IDENTIFICATION == 12,
               "oxphp_locale_cat is in libc's category order");
#endif

#ifdef __GLIBC__
static const char *const oxphp_locale_cat_name[] = {
    "LC_CTYPE", "LC_NUMERIC", "LC_TIME", "LC_COLLATE", "LC_MONETARY", "LC_MESSAGES",
    "LC_PAPER", "LC_NAME", "LC_ADDRESS", "LC_TELEPHONE", "LC_MEASUREMENT",
    "LC_IDENTIFICATION",
};
_Static_assert(sizeof(oxphp_locale_cat_name) / sizeof(oxphp_locale_cat_name[0])
                   == OXPHP_LOCALE_NCAT,
               "one name per locale category");
#else
/* LOCALE_NAME_MAX of musl's src/internal/locale_impl.h, 1.2.6. */
#define OXPHP_MUSL_LOCALE_NAME_MAX 23
#endif

/* A locale as libc names it: the LC_ALL name and one per category. */
typedef struct {
    const char *all;
    const char *cat[OXPHP_LOCALE_NCAT];
    char buf[];
} oxphp_locale_names;

/* The process locale every request starts from: the one the startup of all
 * modules has left, copied at the first request. Never freed: any PHP thread
 * may be running under it. Read only by a thread that has passed
 * oxphp_locale_base_once, in oxphp_locale_thread_activate(). */
static pthread_once_t oxphp_locale_base_once = PTHREAD_ONCE_INIT;
static locale_t oxphp_locale_base;
static oxphp_locale_names *oxphp_locale_base_names;

/* The locale each request or task on this thread starts under, from
 * oxphp_locale_floor_take() to oxphp_locale_floor_leave(): the one the worker's
 * boot left, with the BG(ctype_string) it left. (locale_t) 0 and NULL for
 * oxphp_locale_base, all a thread that runs one request at a time knows: its
 * request shutdown puts the locale back. */
static __thread locale_t oxphp_locale_floor_loc;
static __thread oxphp_locale_names *oxphp_locale_floor_names_own;
static __thread zend_string *oxphp_locale_floor_ctype;

/* This thread's locale once a request has changed it; (locale_t) 0 and NULL
 * while the thread runs under its floor. */
static __thread locale_t oxphp_locale_own;
static __thread oxphp_locale_names *oxphp_locale_own_names;
static __thread bool oxphp_locale_thread_on = false;

static locale_t oxphp_locale_floor(void)
{
    return oxphp_locale_floor_loc ? oxphp_locale_floor_loc : oxphp_locale_base;
}

static const oxphp_locale_names *oxphp_locale_floor_names(void)
{
    return oxphp_locale_floor_names_own ? oxphp_locale_floor_names_own : oxphp_locale_base_names;
}

static const oxphp_locale_names *oxphp_locale_current_names(void)
{
    return oxphp_locale_own_names ? oxphp_locale_own_names : oxphp_locale_floor_names();
}

static int oxphp_locale_index(int cat)
{
    for (size_t i = 0; i < OXPHP_LOCALE_NCAT; i++) {
        if (oxphp_locale_cat[i] == cat) {
            return (int) i;
        }
    }
    return -1;
}

static const char *oxphp_locale_name_of(const oxphp_locale_names *names, int cat)
{
    if (cat == LC_ALL) {
        return names->all;
    }
    int i = oxphp_locale_index(cat);
    return i < 0 ? NULL : names->cat[i];
}

/* One allocation holding a copy of every name. */
static oxphp_locale_names *oxphp_locale_names_new(const char *all, const char *const cat[])
{
    size_t total = strlen(all) + 1;
    for (size_t i = 0; i < OXPHP_LOCALE_NCAT; i++) {
        total += strlen(cat[i]) + 1;
    }

    oxphp_locale_names *names = malloc(sizeof(*names) + total);
    if (!names) {
        return NULL;
    }
    char *p = names->buf;
    names->all = p;
    p = stpcpy(p, all) + 1;
    for (size_t i = 0; i < OXPHP_LOCALE_NCAT; i++) {
        names->cat[i] = p;
        p = stpcpy(p, cat[i]) + 1;
    }
    return names;
}

/* These categories' names, with the LC_ALL name libc gives them: the one name
 * when every category has it, else every category's in order —
 * "LC_CTYPE=name;..." on glibc (new_composite_name(), locale/setlocale.c, 2.41),
 * "name;..." on musl (setlocale(), src/locale/setlocale.c, 1.2.6). */
static oxphp_locale_names *oxphp_locale_names_compose(const char *const cat[])
{
    bool same = true;
    size_t len = 0;

    for (size_t i = 0; i < OXPHP_LOCALE_NCAT; i++) {
        same = same && strcmp(cat[i], cat[0]) == 0;
        len += strlen(cat[i]) + 1;
#ifdef __GLIBC__
        len += strlen(oxphp_locale_cat_name[i]) + 1;
#endif
    }
    if (same) {
        return oxphp_locale_names_new(cat[0], cat);
    }

    char *all = malloc(len);
    if (!all) {
        return NULL;
    }
    char *p = all;
    for (size_t i = 0; i < OXPHP_LOCALE_NCAT; i++) {
#ifdef __GLIBC__
        p = stpcpy(p, oxphp_locale_cat_name[i]);
        *p++ = '=';
#endif
        p = stpcpy(p, cat[i]);
        *p++ = ';';
    }
    p[-1] = '\0';

    oxphp_locale_names *names = oxphp_locale_names_new(all, cat);
    free(all);
    return names;
}

/* The process locale's names, copied: the server's, read before any request's
 * setlocale() has run. */
static oxphp_locale_names *oxphp_locale_read_names(void)
{
    const char *all = setlocale(LC_ALL, NULL);
    const char *cat[OXPHP_LOCALE_NCAT];

    for (size_t i = 0; i < OXPHP_LOCALE_NCAT; i++) {
        if (!(cat[i] = setlocale(oxphp_locale_cat[i], NULL))) {
            return NULL;
        }
    }
    return all ? oxphp_locale_names_new(all, cat) : NULL;
}

/* Category by category: newlocale() gives every category of its mask the one
 * name it is passed, and musl's does not split an LC_ALL name. */
static locale_t oxphp_locale_build(const oxphp_locale_names *names)
{
    locale_t loc = newlocale(LC_ALL_MASK, "C", (locale_t) 0);
    for (size_t i = 0; loc && i < OXPHP_LOCALE_NCAT; i++) {
        /* A newlocale() that fails leaves the object it was to modify intact. */
        locale_t next = newlocale(oxphp_locale_mask[i], names->cat[i], loc);
        if (!next) {
            freelocale(loc);
            return (locale_t) 0;
        }
        loc = next;
    }
    return loc;
}

/* newlocale(mask, name, loc), with loc freed when that fails. */
static locale_t oxphp_locale_apply(locale_t loc, int mask, const char *name)
{
    locale_t next = newlocale(mask, name, loc);
    if (!next) {
        freelocale(loc);
    }
    return next;
}

#ifndef __GLIBC__
/* musl's newlocale() gives every category of its mask the one name it is
 * passed, where its setlocale() splits an LC_ALL name (src/locale/setlocale.c,
 * 1.2.6): one part per category, in order, between ';'. A part longer than a
 * locale name can be is never passed: it and every later category get the part
 * before it. Past the last part, the last one repeats. */
static locale_t oxphp_locale_apply_all(locale_t loc, const char *name)
{
    char part[OXPHP_MUSL_LOCALE_NAME_MAX + 1] = "C.UTF-8";
    const char *p = name;

    for (size_t i = 0; loc && i < OXPHP_LOCALE_NCAT; i++) {
        size_t len = strcspn(p, ";");
        if (len <= OXPHP_MUSL_LOCALE_NAME_MAX) {
            memcpy(part, p, len);
            part[len] = '\0';
            if (p[len]) {
                p += len + 1;
            }
        }
        loc = oxphp_locale_apply(loc, oxphp_locale_mask[i], part);
    }
    return loc;
}
#endif

/* Whether names are the thread's floor. By category: on musl a category's name
 * can hold a ';', so categories that all carry the floor's LC_ALL name as their
 * own make up that same LC_ALL name. */
static bool oxphp_locale_is_base(const oxphp_locale_names *names)
{
    const oxphp_locale_names *floor = oxphp_locale_floor_names();
    for (size_t i = 0; i < OXPHP_LOCALE_NCAT; i++) {
        if (strcmp(names->cat[i], floor->cat[i]) != 0) {
            return false;
        }
    }
    return true;
}

/* Puts this thread under loc, whose names are names, and takes ownership of
 * both; with neither, or with the floor's names, under its floor. */
static void oxphp_locale_adopt(locale_t loc, oxphp_locale_names *names)
{
    if (names && oxphp_locale_is_base(names)) {
        freelocale(loc);
        free(names);
        loc = (locale_t) 0;
        names = NULL;
    }
    /* Before the free: freeing the locale a thread is running under is
     * undefined. */
    uselocale(loc ? loc : oxphp_locale_floor());
    if (oxphp_locale_own) {
        freelocale(oxphp_locale_own);
    }
    free(oxphp_locale_own_names);
    oxphp_locale_own = loc;
    oxphp_locale_own_names = names;
}

/* setlocale(cat, name) on this thread's locale. False, with the thread left as
 * it was, when libc refuses the change or a copy cannot be allocated.
 * newlocale() and setlocale() resolve a name through the same function —
 * glibc's _nl_find_locale() (locale/findlocale.c, 2.41), musl's __get_locale()
 * (src/locale/locale_map.c, 1.2.6) — and newlocale() puts the result into an
 * object of its own, whose names nl_langinfo_l() reads. */
static bool oxphp_locale_change(int cat, const char *name)
{
    const oxphp_locale_names *current = oxphp_locale_current_names();
    const char *next[OXPHP_LOCALE_NCAT];
    bool all = cat == LC_ALL;
    int one = all ? -1 : oxphp_locale_index(cat);

    if (!all && one < 0) {
        return false;
    }
    bool split = false;
#ifndef __GLIBC__
    split = all && strchr(name, ';');
#endif
    /* glibc's setlocale() returns early for the name already set too
     * (locale/setlocale.c, 2.41). Not for a name musl splits: one built from a
     * category name that itself holds a ';' comes apart into other categories
     * each time. */
    if (!split && strcmp(name, all ? current->all : current->cat[one]) == 0) {
        return true;
    }
#ifdef __GLIBC__
    /* For a single category glibc's newlocale() takes a name with ';' as a
     * composite, which setlocale() does not: "LC_NUMERIC=C;LC_TIME=C" has to
     * fail. A name with ';' that setlocale() resolves by dropping its territory,
     * codeset or modifier ("C.UTF-8@a;b" to Debian's C.utf8, intl/l10nflist.c,
     * 2.41) is refused too. */
    if (!all && strchr(name, ';')) {
        return false;
    }
#endif
    /* LC_ALL replaces every category, so it starts from "C", which libc keeps
     * ready-made. Never from (locale_t) 0: musl would give the categories
     * outside the mask the environment's names, one more getenv() a request's
     * putenv() can race. libc reads the environment elsewhere too; this removes
     * only that read. */
    locale_t loc = all ? newlocale(LC_ALL_MASK, "C", (locale_t) 0)
                       : duplocale(oxphp_locale_own ? oxphp_locale_own : oxphp_locale_floor());
    if (!loc) {
        return false;
    }
#ifndef __GLIBC__
    if (split) {
        loc = oxphp_locale_apply_all(loc, name);
    } else
#endif
    {
        loc = oxphp_locale_apply(loc, all ? LC_ALL_MASK : oxphp_locale_mask[one], name);
    }
    if (!loc) {
        return false;
    }

    memcpy(next, current->cat, sizeof(next));
    for (size_t i = 0; i < OXPHP_LOCALE_NCAT; i++) {
        if (all || (size_t) one == i) {
            next[i] = nl_langinfo_l(_NL_LOCALE_NAME(oxphp_locale_cat[i]), loc);
        }
    }
    oxphp_locale_names *changed = oxphp_locale_names_compose(next);
    if (!changed) {
        freelocale(loc);
        return false;
    }
    oxphp_locale_adopt(loc, changed);
    return true;
}

/* Without a copy of the startup locale the hook hands every call to PHP's own
 * setlocale(), which changes the process locale. */
static void oxphp_locale_capture_base(void)
{
    oxphp_locale_names *names = oxphp_locale_read_names();
    locale_t base = names ? oxphp_locale_build(names) : (locale_t) 0;

    if (!base) {
        free(names);
        oxphp_log_server("oxphp: could not copy the startup locale; setlocale() in one "
                         "request changes the locale of the requests on other threads");
        return;
    }
    oxphp_locale_base_names = names;
    oxphp_locale_base = base;
#ifdef __GLIBC__
    /* Never freed, so that C.UTF-8's data stays loaded. glibc reads a locale
     * that is not in its locale archive, as Debian's C.UTF-8 is not, from a file
     * per category, and the last freelocale() unloads it (_nl_remove_locale(),
     * locale/findlocale.c, 2.41): a request that sets it while no other thread
     * has it would read the files again. setlocale() never unloads what it has
     * loaded. */
    (void) newlocale(LC_ALL_MASK, "C.UTF-8", (locale_t) 0);
#endif
}

/* Before any PHP code runs on the thread: until then it runs under the process
 * locale, which a setlocale() on another thread can change under it. */
static void oxphp_locale_thread_activate(void)
{
    if (oxphp_locale_thread_on || !oxphp_orig_setlocale) {
        return;
    }
    pthread_once(&oxphp_locale_base_once, oxphp_locale_capture_base);
    if (oxphp_locale_base) {
        uselocale(oxphp_locale_base);
    }
    oxphp_locale_thread_on = true;
}

/* try_setlocale_str() (ext/standard/string.c, 8.4.27 and 8.5.12) on this
 * thread's locale. Everything but the libc calls is PHP's, except that
 * BG(locale_changed) stays unset — basic RSHUTDOWN would answer it by resetting
 * the process locale, and oxphp_locale_request_end() resets this thread's —
 * and that BG(ctype_string) is never left released. */
static zend_string *oxphp_try_setlocale_str(zend_long cat, zend_string *loc)
{
    if (zend_string_equals_literal(loc, "0")) {
        loc = NULL;
    } else if (ZSTR_LEN(loc) >= 255) {
        php_error_docref(NULL, E_WARNING, "Specified locale name is too long");
        return NULL;
    }

    if (loc) {
        if (!oxphp_locale_change((int) cat, ZSTR_VAL(loc))) {
            return NULL;
        }
    }
    /* What libc's setlocale() returns, for a change as for a query, is the
     * category's name afterwards. */
    const char *retval = oxphp_locale_name_of(oxphp_locale_current_names(), (int) cat);
    if (!retval) {
        return NULL;
    }

    if (loc) {
        size_t len = strlen(retval);

        if (cat == LC_CTYPE || cat == LC_ALL) {
            zend_update_current_locale();
            if (BG(ctype_string)) {
                zend_string_release_ex(BG(ctype_string), 0);
                /* Unlike PHP: zend_string_init() below can hit memory_limit,
                 * and oxphp_locale_request_end() releases what is left here. */
                BG(ctype_string) = NULL;
            }
            if (len == 1 && *retval == 'C') {
                /* C locale is represented as NULL. */
                BG(ctype_string) = NULL;
                return ZSTR_CHAR('C');
            } else if (zend_string_equals_cstr(loc, retval, len)) {
                BG(ctype_string) = zend_string_copy(loc);
                return zend_string_copy(BG(ctype_string));
            } else {
                BG(ctype_string) = zend_string_init(retval, len, 0);
                return zend_string_copy(BG(ctype_string));
            }
        } else if (zend_string_equals_cstr(loc, retval, len)) {
            return zend_string_copy(loc);
        }
    }
    return zend_string_init(retval, strlen(retval), 0);
}

static zend_string *oxphp_try_setlocale_zval(zend_long cat, zval *loc_zv)
{
    zend_string *tmp_loc_str;
    zend_string *loc_str = zval_try_get_tmp_string(loc_zv, &tmp_loc_str);
    if (UNEXPECTED(loc_str == NULL)) {
        return NULL;
    }
    zend_string *result = oxphp_try_setlocale_str(cat, loc_str);
    zend_tmp_string_release(tmp_loc_str);
    return result;
}

/* PHP_FUNCTION(setlocale) of the PHP version built against, around
 * oxphp_try_setlocale_str(). */
static ZEND_NAMED_FUNCTION(oxphp_setlocale_hook)
{
    zend_long cat;
    zval *args = NULL;
    uint32_t num_args;

    oxphp_locale_thread_activate();
    if (!oxphp_locale_base) {
        oxphp_orig_setlocale(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        return;
    }

    ZEND_PARSE_PARAMETERS_START(2, -1)
        Z_PARAM_LONG(cat)
        Z_PARAM_VARIADIC('+', args, num_args)
    ZEND_PARSE_PARAMETERS_END();

#if PHP_VERSION_ID >= 80500
    ALLOCA_FLAG(use_heap);
    zend_string **strings = do_alloca(sizeof(zend_string *) * num_args, use_heap);

    for (uint32_t i = 0; i < num_args; i++) {
        if (UNEXPECTED(Z_TYPE(args[i]) != IS_ARRAY
                       && !zend_parse_arg_str(&args[i], &strings[i], true, i + 2))) {
            zend_wrong_parameter_type_error(i + 2, Z_EXPECTED_ARRAY_OR_STRING_OR_NULL, &args[i]);
            goto out;
        }
    }

    for (uint32_t i = 0; i < num_args; i++) {
        zend_string *result;
        if (Z_TYPE(args[i]) == IS_ARRAY) {
            zval *elem;
            ZEND_HASH_FOREACH_VAL(Z_ARRVAL(args[i]), elem) {
                result = oxphp_try_setlocale_zval(cat, elem);
                if (EG(exception)) {
                    goto out;
                }
                if (result) {
                    RETVAL_STR(result);
                    goto out;
                }
            } ZEND_HASH_FOREACH_END();
            continue;
        } else if (Z_ISNULL(args[i])) {
            result = oxphp_try_setlocale_str(cat, ZSTR_EMPTY_ALLOC());
        } else {
            result = oxphp_try_setlocale_str(cat, strings[i]);
        }
        if (EG(exception)) {
            goto out;
        }
        if (result) {
            RETVAL_STR(result);
            goto out;
        }
    }

    RETVAL_FALSE;

out:
    free_alloca(strings, use_heap);
#else
    for (uint32_t i = 0; i < num_args; i++) {
        if (Z_TYPE(args[i]) == IS_ARRAY) {
            zval *elem;
            ZEND_HASH_FOREACH_VAL(Z_ARRVAL(args[i]), elem) {
                zend_string *result = oxphp_try_setlocale_zval(cat, elem);
                if (EG(exception)) {
                    RETURN_THROWS();
                }
                if (result) {
                    RETURN_STR(result);
                }
            } ZEND_HASH_FOREACH_END();
        } else {
            zend_string *result = oxphp_try_setlocale_zval(cat, &args[i]);
            if (EG(exception)) {
                RETURN_THROWS();
            }
            if (result) {
                RETURN_STR(result);
            }
        }
    }

    RETURN_FALSE;
#endif
}

/* Swapped on the startup thread, as the putenv() hook is. */
static void oxphp_setlocale_hook_install(void)
{
    oxphp_hook_swap("setlocale", sizeof("setlocale") - 1,
                    oxphp_setlocale_hook, &oxphp_orig_setlocale);
}

static void oxphp_setlocale_hook_restore(void)
{
    oxphp_hook_restore("setlocale", sizeof("setlocale") - 1, oxphp_orig_setlocale);
    oxphp_orig_setlocale = NULL;
}

/* Back to the server's locale, as basic RSHUTDOWN puts the process back when
 * PHP's own setlocale() has changed it. A second call does nothing more. */
static void oxphp_locale_request_end(void)
{
    if (!oxphp_locale_thread_on || !oxphp_locale_base) {
        return;
    }
    if (oxphp_locale_own_names) {
        oxphp_locale_adopt((locale_t) 0, NULL);
    }
    if (BG(ctype_string)) {
        zend_string_release_ex(BG(ctype_string), 0);
        BG(ctype_string) = NULL;
    }
    zend_update_current_locale();
}

/* ─── The locale per request on a thread that runs several ─── */

/* BG(ctype_string) is the PCRE cache's key for the character tables of the
 * LC_CTYPE they were built under, and the engine keeps what it derives from
 * LC_CTYPE in CG(): both go with the locale.
 * SYNC: php-src/ext/pcre/php_pcre.c pcre_get_compiled_regex_cache_ex();
 *       php-src/Zend/zend_operators.c zend_update_current_locale() */
struct oxphp_locale_parked {
    locale_t loc;
    oxphp_locale_names *names;
    zend_string *ctype;
};

static void oxphp_locale_ctype_put(zend_string *ctype)
{
    if (BG(ctype_string)) {
        zend_string_release_ex(BG(ctype_string), 0);
    }
    BG(ctype_string) = ctype;
    zend_update_current_locale();
}

void oxphp_locale_floor_take(void)
{
    ZEND_ASSERT(!oxphp_locale_floor_loc && !oxphp_locale_floor_names_own
                && !oxphp_locale_floor_ctype);
    oxphp_locale_floor_loc = oxphp_locale_own;
    oxphp_locale_floor_names_own = oxphp_locale_own_names;
    oxphp_locale_own = (locale_t) 0;
    oxphp_locale_own_names = NULL;
    oxphp_locale_floor_ctype = BG(ctype_string) ? zend_string_copy(BG(ctype_string)) : NULL;
}

void oxphp_locale_enter_new(void)
{
    if (!oxphp_locale_own_names) {
        return;
    }
    oxphp_locale_adopt((locale_t) 0, NULL);
    oxphp_locale_ctype_put(oxphp_locale_floor_ctype ? zend_string_copy(oxphp_locale_floor_ctype)
                                                    : NULL);
}

void oxphp_locale_floor_leave(void)
{
    oxphp_locale_enter_new();
    /* The script past the loop goes on under what its boot set, as a locale of
     * its own, which its request shutdown puts back. */
    oxphp_locale_own = oxphp_locale_floor_loc;
    oxphp_locale_own_names = oxphp_locale_floor_names_own;
    oxphp_locale_floor_loc = (locale_t) 0;
    oxphp_locale_floor_names_own = NULL;
    if (oxphp_locale_floor_ctype) {
        zend_string_release_ex(oxphp_locale_floor_ctype, 0);
        oxphp_locale_floor_ctype = NULL;
    }
}

oxphp_locale_parked *oxphp_locale_park(void)
{
    if (!oxphp_locale_own_names) {
        return NULL;
    }
    oxphp_locale_parked *parked = pemalloc(sizeof(*parked), 1);
    parked->loc = oxphp_locale_own;
    parked->names = oxphp_locale_own_names;
    parked->ctype = BG(ctype_string);
    BG(ctype_string) = NULL;
    oxphp_locale_own = (locale_t) 0;
    oxphp_locale_own_names = NULL;
    uselocale(oxphp_locale_floor());
    oxphp_locale_ctype_put(oxphp_locale_floor_ctype ? zend_string_copy(oxphp_locale_floor_ctype)
                                                    : NULL);
    return parked;
}

void oxphp_locale_unpark(oxphp_locale_parked *parked)
{
    oxphp_locale_enter_new();
    if (!parked) {
        return;
    }
    uselocale(parked->loc);
    oxphp_locale_own = parked->loc;
    oxphp_locale_own_names = parked->names;
    oxphp_locale_ctype_put(parked->ctype);
    pefree(parked, 1);
}

void oxphp_locale_parked_free(oxphp_locale_parked *parked)
{
    if (!parked) {
        return;
    }
    freelocale(parked->loc);
    free(parked->names);
    if (parked->ctype) {
        zend_string_release_ex(parked->ctype, 0);
    }
    pefree(parked, 1);
}

/* define() on an async worker, whose constants outlive the requests whose code
 * its tasks run. define() copies an array only when it is counted and keeps an
 * uncounted one, given or nested, by pointer (copy_constant_array,
 * Zend/zend_builtin_functions.c, 8.4.26 and 8.5.11). The array literals of a
 * task's code and the copies taken of them are uncounted: outside OPcache's
 * shared memory they live in the memory of the request that dispatched it. */
static zif_handler oxphp_orig_define = NULL;

/* The counted arrays of a constant's value are define()'s own copies. */
static void oxphp_define_copy_uncounted_arrays(zval *zv)
{
    if (Z_TYPE_P(zv) != IS_ARRAY) {
        return;
    }
    if (!Z_REFCOUNTED_P(zv)) {
        /* An uncounted array holds no object for the copy to lose. Null
         * while the copy is made: a bailout on memory leaves the constant
         * so, not pointing into the request's memory. */
        zval orig, copy;
        ZVAL_COPY_VALUE(&orig, zv);
        ZVAL_NULL(zv);
        oxphp_deep_copy_zval(&copy, &orig);
        ZVAL_COPY_VALUE(zv, &copy);
        return;
    }
    zval *val;
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(zv), val) {
        oxphp_define_copy_uncounted_arrays(val);
    } ZEND_HASH_FOREACH_END();
}

static ZEND_NAMED_FUNCTION(oxphp_define_hook)
{
    oxphp_orig_define(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    if (Z_TYPE_P(return_value) == IS_TRUE && oxphp_bridge_is_async_worker()) {
        /* true means define() added the constant to EG(zend_constants), whose
         * order is that of insertion, so it is the last one there. */
        zend_constant *c;
        ZEND_HASH_REVERSE_FOREACH_PTR(EG(zend_constants), c) {
            oxphp_define_copy_uncounted_arrays(&c->value);
            break;
        } ZEND_HASH_FOREACH_END();
    }
}

/* Swapped on the startup thread, as the session gate is. */
static void oxphp_define_hook_install(void)
{
    oxphp_hook_swap("define", sizeof("define") - 1,
                    oxphp_define_hook, &oxphp_orig_define);
}

static void oxphp_define_hook_restore(void)
{
    oxphp_hook_restore("define", sizeof("define") - 1, oxphp_orig_define);
    oxphp_orig_define = NULL;
}

/* ─── cURL callbacks a bailout goes out of ────────────────
 * libcurl calls the PHP callbacks of a transfer — CURLOPT_WRITEFUNCTION and the
 * rest — from inside the call that runs it, and ext/curl calls them with no
 * zend_try in between. A bailout out of one — a fatal, a time limit, output
 * written to a client that has left — would longjmp out through libcurl in the
 * middle of the transfer, past the code that records the callback's and the
 * call's end. The handle would keep ext/curl's in-callback mark, so curl_reset()
 * and curl_close() throw, and libcurl would keep both on its own call stack, so
 * it refuses every later transfer on the handle with CURLE_RECURSIVE_API_CALL,
 * every later curl_multi_exec() on a multi handle with CURLM_RECURSIVE_API_CALL,
 * and the cleanup that closes the handle's connection (libcurl 8.23.0 lib/api.c
 * Curl_eapi_enter(), Curl_mapi_enter()).
 *
 * So curl_setopt(), curl_setopt_array() and curl_multi_setopt() hand ext/curl
 * an OxPHP\Internal\CurlCallback in place of each callback, which runs it on a
 * VM stack page of its own, under a zend_try. A bailout out of it is held: the
 * frames it left stay as it left them (oxphp_callback_stack_abandon()), libcurl
 * is given the answer that ends the transfer (from a push callback, that refuses
 * the pushed stream), later callbacks of the same call give it again without
 * running PHP, and the call of ours the transfer runs in raises the bailout
 * again once libcurl has returned; nothing parks until then. A debug callback
 * cannot end a transfer: its next wait fails instead where the "curl" category
 * hands it to oxphp_curl_park(), and elsewhere the transfer runs to its end, or
 * to the next callback that can end it.
 *
 * The calls of ours are those libcurl can run a callback from: running a
 * transfer or unpausing it, ending one that has connected but not finished, as
 * removing its handle from a multi handle does (lib/multi.c multi_done(),
 * Curl_pgrsDone()) and as destroying either handle does, and curl_setopt(),
 * curl_setopt_array() and curl_upkeep(), from which libcurl can pass a message
 * to CURLOPT_DEBUGFUNCTION (lib/setopt.c curl_easy_setopt(); lib/conncache.c
 * conn_upkeep(), for a handle no multi handle has run, on a connection it
 * shares; lib/curl_trc.c trc_write()). A bailout that is not held goes through
 * libcurl — one during a recovery, or while the cycle collector runs in a
 * worker, or out of a call that runs a transfer from code that is no callback —
 * and the thread is retired: a worker at the next moment
 * it has no request in flight, a pool thread at its loop's next idle moment.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/curl/interface.c
 *       php_curl_call_callback() and the callbacks after it, curl_free_obj(),
 *       php_curl_set_callable_handler(); ext/curl/multi.c
 *       _php_server_push_callback(), curl_multi_free_obj() */
static zif_handler oxphp_orig_curl_exec = NULL;
static zif_handler oxphp_orig_curl_multi_exec = NULL;
static zif_handler oxphp_orig_curl_pause = NULL;
static zif_handler oxphp_orig_curl_multi_remove_handle = NULL;
static zif_handler oxphp_orig_curl_multi_close = NULL;
static zif_handler oxphp_orig_curl_setopt = NULL;
static zif_handler oxphp_orig_curl_setopt_array = NULL;
static zif_handler oxphp_orig_curl_multi_setopt = NULL;
static zif_handler oxphp_orig_curl_upkeep = NULL;

/* Raised by a bailout that went through libcurl on a worker; read and lowered by
 * the serve loop. On a thread that runs neither a serve loop nor the pool's it
 * is raised for nobody to read. */
static __thread bool oxphp_curl_bailout_pending = false;

static bool oxphp_curl_take_bailout(void)
{
    bool pending = oxphp_curl_bailout_pending;
    oxphp_curl_bailout_pending = false;
    return pending;
}

/* The pool's loop does not read the flag, and it takes a scheduled exit only
 * once no task is in flight, as the serve loop takes the flag. */
static void oxphp_curl_bailout_through_libcurl(void)
{
    if (!oxphp_bridge_is_async_worker()) {
        oxphp_curl_bailout_pending = true;
        return;
    }
    if (!oxphp_bridge_is_exit_scheduled()) {
        oxphp_log_server("oxphp: async worker retiring: a task was ended inside a cURL "
                         "transfer, after which libcurl refuses another transfer on that "
                         "handle");
        oxphp_bridge_schedule_exit();
    }
}

/* The calls of ours under way, each by the frame current as it began and the
 * fiber context it began in: a callback run from C with that frame current is
 * one of the call's. Within a context they nest as calls do, and contexts
 * interleave as fibers switch. Each call drops its own as it returns or bails
 * out, and a context's go as the engine destroys the context: a Fiber freed
 * while it waits at a suspend without being resumed to unwind, as one a fatal
 * error has flagged as destructed is, loses its C stack with the calls on it.
 * Off the request's heap, which can be at its limit.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 Zend/zend_fibers.c
 *       zend_fiber_object_destroy() */
typedef struct {
    const zend_execute_data *frame;
    const zend_fiber_context *context;
    bool held; /* a callback of the call held a bailout */
    bool switch_blocked; /* while held */
} oxphp_curl_scope;

static __thread oxphp_curl_scope *oxphp_curl_scopes = NULL;
static __thread uint32_t oxphp_curl_scope_count = 0;
static __thread uint32_t oxphp_curl_scope_cap = 0;

static oxphp_curl_scope *oxphp_curl_scope_innermost(void)
{
    const zend_fiber_context *context = EG(current_fiber_context);
    for (uint32_t i = oxphp_curl_scope_count; i-- > 0;) {
        if (oxphp_curl_scopes[i].context == context) {
            return &oxphp_curl_scopes[i];
        }
    }
    return NULL;
}

/* False where there is no room: the call then holds nothing. */
static bool oxphp_curl_scope_enter(void)
{
    if (oxphp_curl_scope_count == oxphp_curl_scope_cap) {
        const uint32_t cap = oxphp_curl_scope_cap != 0 ? oxphp_curl_scope_cap * 2 : 8;
        oxphp_curl_scope *grown = realloc(oxphp_curl_scopes, cap * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        oxphp_curl_scopes = grown;
        oxphp_curl_scope_cap = cap;
    }
    oxphp_curl_scopes[oxphp_curl_scope_count++] = (oxphp_curl_scope) {
        .frame = EG(current_execute_data),
        .context = EG(current_fiber_context),
        .held = false,
        .switch_blocked = false,
    };
    return true;
}

/* Nothing parks until the call raises the bailout again: what the fatal left is
 * the thread's — every object on it flagged as destructed, the frames recovery
 * starts from on record — and another request run meanwhile would find it.
 * A wait libcurl makes meanwhile fails where the "curl" category hands it to
 * oxphp_curl_park(), and is made on the thread elsewhere. Nor is the Fiber the
 * call runs in suspended, from a stream the transfer writes to: the call would
 * not return for as long as it waits, and nothing would park meanwhile. */
static void oxphp_curl_scope_hold(oxphp_curl_scope *scope)
{
    scope->held = true;
    scope->switch_blocked = oxphp_fiber_switch_block_inside();
    oxphp_park_blocked++;
}

static void oxphp_curl_scope_unhold(const oxphp_curl_scope *scope)
{
    if (scope->held) {
        oxphp_park_blocked--;
        if (scope->switch_blocked) {
            zend_fiber_switch_unblock();
        }
    }
}

/* Drops the caller's own, the innermost of its context, and says whether a
 * callback held a bailout in it. */
static bool oxphp_curl_scope_leave(void)
{
    oxphp_curl_scope *scope = oxphp_curl_scope_innermost();
    ZEND_ASSERT(scope != NULL);
    const bool held = scope->held;
    oxphp_curl_scope_unhold(scope);
    const uint32_t i = (uint32_t) (scope - oxphp_curl_scopes);
    memmove(scope, scope + 1, (oxphp_curl_scope_count - i - 1) * sizeof(*scope));
    oxphp_curl_scope_count--;
    return held;
}

static void oxphp_curl_scopes_forget(zend_fiber_context *destroying)
{
    uint32_t kept = 0;
    for (uint32_t i = 0; i < oxphp_curl_scope_count; i++) {
        if (oxphp_curl_scopes[i].context != destroying) {
            oxphp_curl_scopes[kept++] = oxphp_curl_scopes[i];
        } else {
            oxphp_curl_scope_unhold(&oxphp_curl_scopes[i]);
        }
    }
    oxphp_curl_scope_count = kept;
}

/* At the end of the request: every call has returned or bailed out by then. */
static void oxphp_curl_scopes_free(void)
{
    free(oxphp_curl_scopes);
    oxphp_curl_scopes = NULL;
    oxphp_curl_scope_count = 0;
    oxphp_curl_scope_cap = 0;
}

/* Runs `orig` as a call of ours. `transfer` for a call that runs a transfer: any
 * bailout out of it then retires the thread, as one can reach PHP that is no
 * callback of ours, a stream the transfer writes to. A callback that cannot
 * hold one retires it from any call. A callback can park the request while the
 * zend_try is current: the engine saves and restores EG(bailout) with every
 * fiber switch.
 * SYNC: php-src/Zend/zend_fibers.c zend_fiber_capture_vm_state() */
static void oxphp_curl_call(zif_handler orig, bool transfer, INTERNAL_FUNCTION_PARAMETERS)
{
    const bool entered = oxphp_curl_scope_enter();
    zend_try {
        orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    } zend_catch {
        if (entered) {
            (void) oxphp_curl_scope_leave();
        }
        if (transfer) {
            oxphp_curl_bailout_through_libcurl();
        }
        zend_bailout();
    } zend_end_try();
    if (entered && oxphp_curl_scope_leave()) {
        zend_bailout();
    }
}

/* The same for the destruction of a handle. Not inside a call of ours on the
 * same frame — curl_multi_remove_handle() lets go of the handle it takes out —
 * which holds for it, nor once no frame is current, at the end of the request,
 * which holds nothing: the bailout would be raised again from where nothing
 * catches it. */
static void oxphp_curl_free(void (*orig)(zend_object *), zend_object *object)
{
    const oxphp_curl_scope *around = oxphp_curl_scope_innermost();
    if (EG(current_execute_data) == NULL || (around != NULL && around->frame == EG(current_execute_data))) {
        orig(object);
        return;
    }
    const bool entered = oxphp_curl_scope_enter();
    zend_try {
        orig(object);
    } zend_catch {
        if (entered) {
            (void) oxphp_curl_scope_leave();
        }
        zend_bailout();
    } zend_end_try();
    if (entered && oxphp_curl_scope_leave()) {
        zend_bailout();
    }
}

/* ─── OxPHP\Internal\CurlCallback ────────────────────────
 * What ext/curl is given in place of the application's callback. */
typedef struct {
    zend_fcall_info_cache fcc;
    zend_long refusal; /* what tells libcurl to end the transfer */
    bool debug;        /* counted in oxphp_curl_debug_callbacks */
    zend_object std;
} oxphp_curl_callback;

/* The CURLOPT_DEBUGFUNCTION wrappers alive on the thread. Off a transfer, the
 * debug callback is the only one libcurl runs: while there is none, a call that
 * runs no transfer runs no PHP inside libcurl, and needs no scope.
 * SYNC: libcurl 8.23.0 lib/setopt.c (infof(), failf()), lib/conncache.c
 *       conn_upkeep(), lib/curl_trc.c */
static __thread uint32_t oxphp_curl_debug_callbacks = 0;

static zend_class_entry *oxphp_curl_callback_ce = NULL;
static zend_object_handlers oxphp_curl_callback_handlers;

static inline oxphp_curl_callback *oxphp_curl_callback_of(zend_object *obj)
{
    return (oxphp_curl_callback *) ((char *) obj - offsetof(oxphp_curl_callback, std));
}

static zend_object *oxphp_curl_callback_create(zend_class_entry *ce)
{
    oxphp_curl_callback *cb = zend_object_alloc(sizeof(oxphp_curl_callback), ce);
    zend_object_std_init(&cb->std, ce);
    cb->fcc = empty_fcall_info_cache;
    return &cb->std;
}

static void oxphp_curl_callback_free(zend_object *obj)
{
    oxphp_curl_callback *cb = oxphp_curl_callback_of(obj);
    if (ZEND_FCC_INITIALIZED(cb->fcc)) {
        zend_fcc_dtor(&cb->fcc);
    }
    if (cb->debug) {
        oxphp_curl_debug_callbacks--;
    }
    zend_object_std_dtor(obj);
}

static HashTable *oxphp_curl_callback_get_gc(zend_object *obj, zval **table, int *n)
{
    zend_get_gc_buffer *buf = zend_get_gc_buffer_create();
    zend_fcall_info_cache *fcc = &oxphp_curl_callback_of(obj)->fcc;
    if (ZEND_FCC_INITIALIZED(*fcc)) { /* not in one made with `new` */
        zend_get_gc_buffer_add_fcc(buf, fcc);
    }
    zend_get_gc_buffer_use(buf, table, n);
    return NULL;
}

/* Outside a call of ours. The callback is run with the call it was made in
 * current, as on a page of its own, so that no backtrace shows this one. */
static void oxphp_curl_callback_run(oxphp_curl_callback *cb, zend_execute_data *execute_data,
                                    zend_execute_data *caller, zval *return_value)
{
    EG(current_execute_data) = caller;
    zend_try {
        zend_call_known_fcc(&cb->fcc, return_value, ZEND_CALL_NUM_ARGS(execute_data),
                            ZEND_CALL_ARG(execute_data, 1), NULL);
    } zend_catch {
        oxphp_curl_bailout_through_libcurl();
        zend_bailout();
    } zend_end_try();
    EG(current_execute_data) = execute_data;
}

static ZEND_NAMED_FUNCTION(oxphp_curl_callback_invoke)
{
    zend_object *self = Z_OBJ_P(ZEND_THIS);
    oxphp_curl_callback *cb = oxphp_curl_callback_of(self);
    if (UNEXPECTED(!ZEND_FCC_INITIALIZED(cb->fcc))) {
        zend_throw_error(NULL, "%s is not for userland", ZSTR_VAL(oxphp_curl_callback_ce->name));
        RETURN_THROWS();
    }
    zend_execute_data *caller = execute_data->prev_execute_data;
    const oxphp_curl_scope *scope = oxphp_curl_scope_innermost();
    if (scope == NULL || scope->frame != caller) {
        oxphp_curl_callback_run(cb, execute_data, caller, return_value);
        return;
    }
    if (scope->held) {
        RETURN_LONG(cb->refusal);
    }

    /* The callback can set its option again, which lets go of this object, and
     * not every caller in ext/curl holds it for the call. */
    GC_ADDREF(self);
    const zend_long refusal = cb->refusal;
    oxphp_callback_stack stack;
    oxphp_callback_stack_enter(&stack, caller);
    volatile bool held = false;
    zend_try {
        zend_call_known_fcc(&cb->fcc, return_value, ZEND_CALL_NUM_ARGS(execute_data),
                            ZEND_CALL_ARG(execute_data, 1), NULL);
    } zend_catch {
        /* Found again: the calls the callback made can have moved the table. */
        oxphp_curl_scope *ours = oxphp_curl_scope_innermost();
        ZEND_ASSERT(ours != NULL && ours->frame == caller);
        held = oxphp_callback_stack_abandon(&stack, execute_data, caller);
        if (!held) {
            oxphp_curl_bailout_through_libcurl();
            zend_bailout();
        }
        oxphp_curl_scope_hold(ours);
    } zend_end_try();
    if (held) {
        /* Let go of unless it is the last reference, whose release would run
         * the callable's destructors with the bailout held. */
        if (GC_REFCOUNT(self) > 1) {
            GC_DELREF(self);
        }
        RETURN_LONG(refusal);
    }
    oxphp_callback_stack_leave(&stack, execute_data);
    OBJ_RELEASE(self);
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_curl_callback_invoke, 0, 0, IS_MIXED, 0)
    ZEND_ARG_VARIADIC_TYPE_INFO(0, args, IS_MIXED, 0)
ZEND_END_ARG_INFO()

static const zend_function_entry oxphp_curl_callback_methods[] = {
    ZEND_RAW_FENTRY("__invoke", oxphp_curl_callback_invoke, arginfo_oxphp_curl_callback_invoke, ZEND_ACC_PUBLIC, NULL, NULL)
    ZEND_FE_END
};

static void oxphp_curl_callback_register(void)
{
    zend_class_entry tmp_ce;
    INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Internal", "CurlCallback", oxphp_curl_callback_methods);
    oxphp_curl_callback_ce = zend_register_internal_class(&tmp_ce);
    oxphp_curl_callback_ce->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NOT_SERIALIZABLE | ZEND_ACC_NO_DYNAMIC_PROPERTIES;
    oxphp_curl_callback_ce->create_object = oxphp_curl_callback_create;
    memcpy(&oxphp_curl_callback_handlers, &std_object_handlers, sizeof(zend_object_handlers));
    oxphp_curl_callback_handlers.offset = offsetof(oxphp_curl_callback, std);
    oxphp_curl_callback_handlers.free_obj = oxphp_curl_callback_free;
    oxphp_curl_callback_handlers.get_gc = oxphp_curl_callback_get_gc;
    oxphp_curl_callback_handlers.clone_obj = NULL;
    oxphp_curl_callback_ce->default_object_handlers = &oxphp_curl_callback_handlers;
}

/* The callback options, by the constant ext/curl registers for each, and what
 * ends the transfer from each: ext/curl hands libcurl the callback's return,
 * cast for the write callbacks and for the progress callbacks made 1 if not 0.
 * Only the options this build of ext/curl registers are wrapped.
 * SYNC: libcurl 8.23.0 include/curl/curl.h, include/curl/multi.h */
static const struct {
    const char *name;
    zend_long refusal;
    bool multi;
    bool debug;
} oxphp_curl_callback_option_names[] = {
    {"CURLOPT_WRITEFUNCTION", 0xFFFFFFFF /* CURL_WRITEFUNC_ERROR */, false},
    {"CURLOPT_HEADERFUNCTION", 0xFFFFFFFF /* CURL_WRITEFUNC_ERROR */, false},
    {"CURLOPT_READFUNCTION", 0x10000000 /* CURL_READFUNC_ABORT */, false},
    {"CURLOPT_PROGRESSFUNCTION", 1, false},
    {"CURLOPT_XFERINFOFUNCTION", 1, false},
    {"CURLOPT_DEBUGFUNCTION", 0 /* its return is not read */, false, .debug = true},
    {"CURLOPT_FNMATCH_FUNCTION", 2 /* CURL_FNMATCHFUNC_FAIL */, false},
    {"CURLOPT_PREREQFUNCTION", 1 /* CURL_PREREQFUNC_ABORT */, false},
    {"CURLOPT_SSH_HOSTKEYFUNCTION", 1 /* CURLKHMATCH_MISMATCH */, false},
    {"CURLOPT_SEEKFUNCTION", 1 /* CURL_SEEKFUNC_FAIL */, false},
    {"CURLMOPT_PUSHFUNCTION", 1 /* CURL_PUSH_DENY */, true},
};

#define OXPHP_CURL_CALLBACK_OPTIONS \
    (sizeof(oxphp_curl_callback_option_names) / sizeof(oxphp_curl_callback_option_names[0]))

/* Resolved once, on the startup thread. -1 for an option ext/curl lacks. */
static zend_long oxphp_curl_callback_options[OXPHP_CURL_CALLBACK_OPTIONS];

/* Whether `option` of an easy or a multi handle takes a callback, and its entry
 * in the table. */
static bool oxphp_curl_callback_option(zend_long option, bool multi, size_t *kind)
{
    for (size_t i = 0; i < OXPHP_CURL_CALLBACK_OPTIONS; i++) {
        if (oxphp_curl_callback_options[i] == option && oxphp_curl_callback_option_names[i].multi == multi) {
            *kind = i;
            return true;
        }
    }
    return false;
}

/* Puts a callable `value` in a CurlCallback, or leaves what ext/curl reports an
 * error for, or clears the option with, as it is. Resolved as ext/curl resolves
 * it, in the frame of the same call, for a callable that names a private method
 * or `self`, and with the deprecations that brings. */
static void oxphp_curl_callback_wrap(size_t kind, zval *value)
{
    zend_fcall_info_cache fcc;
    if (Z_TYPE_P(value) == IS_NULL ||
        (Z_TYPE_P(value) == IS_OBJECT && Z_OBJCE_P(value) == oxphp_curl_callback_ce) ||
        !zend_is_callable_ex(value, NULL, 0, NULL, &fcc, NULL)) {
        return;
    }
    zval wrapper;
    object_init_ex(&wrapper, oxphp_curl_callback_ce);
    oxphp_curl_callback *cb = oxphp_curl_callback_of(Z_OBJ(wrapper));
    zend_fcc_dup(&cb->fcc, &fcc);
    cb->refusal = oxphp_curl_callback_option_names[kind].refusal;
    if (oxphp_curl_callback_option_names[kind].debug) {
        cb->debug = true;
        oxphp_curl_debug_callbacks++;
    }
    zval_ptr_dtor(value);
    ZVAL_COPY_VALUE(value, &wrapper);
}

/* The option and value of a call (handle, option, value), wrapped in the call's
 * own arguments. An option ext/curl would take from another type is left as it is. */
static void oxphp_curl_wrap_arg(zend_execute_data *execute_data, bool multi)
{
    size_t kind;
    if (ZEND_CALL_NUM_ARGS(execute_data) == 3 && Z_TYPE_P(ZEND_CALL_ARG(execute_data, 2)) == IS_LONG &&
        oxphp_curl_callback_option(Z_LVAL_P(ZEND_CALL_ARG(execute_data, 2)), multi, &kind)) {
        oxphp_curl_callback_wrap(kind, ZEND_CALL_ARG(execute_data, 3));
    }
}

/* A call that runs no transfer, from which libcurl can run the debug callback
 * alone. */
static void oxphp_curl_call_off_transfer(zif_handler orig, INTERNAL_FUNCTION_PARAMETERS)
{
    if (EXPECTED(oxphp_curl_debug_callbacks == 0)) {
        orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        return;
    }
    oxphp_curl_call(orig, false, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static ZEND_NAMED_FUNCTION(oxphp_curl_setopt_hook)
{
    oxphp_curl_wrap_arg(execute_data, false);
    oxphp_curl_call_off_transfer(oxphp_orig_curl_setopt, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static bool oxphp_curl_options_take_callback(const HashTable *options)
{
    zend_ulong option;
    zend_string *key;
    size_t kind;
    ZEND_HASH_FOREACH_KEY(options, option, key) {
        if (key == NULL && oxphp_curl_callback_option((zend_long) option, false, &kind)) {
            return true;
        }
    } ZEND_HASH_FOREACH_END();
    return false;
}

/* The array is the call's own once separated, and a slot that holds a reference
 * is given the wrapper in its place: the application's array and variables stay
 * as they were. */
static ZEND_NAMED_FUNCTION(oxphp_curl_setopt_array_hook)
{
    zval *options = ZEND_CALL_NUM_ARGS(execute_data) == 2 ? ZEND_CALL_ARG(execute_data, 2) : NULL;
    if (options != NULL && Z_TYPE_P(options) == IS_ARRAY && oxphp_curl_options_take_callback(Z_ARRVAL_P(options))) {
        SEPARATE_ARRAY(options);
        zend_ulong option;
        zend_string *key;
        zval *slot;
        size_t kind;
        ZEND_HASH_FOREACH_KEY_VAL(Z_ARRVAL_P(options), option, key, slot) {
            if (key != NULL || !oxphp_curl_callback_option((zend_long) option, false, &kind)) {
                continue;
            }
            zval wrapped;
            ZVAL_COPY_DEREF(&wrapped, slot);
            oxphp_curl_callback_wrap(kind, &wrapped);
            zval_ptr_dtor(slot);
            ZVAL_COPY_VALUE(slot, &wrapped);
        } ZEND_HASH_FOREACH_END();
    }
    oxphp_curl_call_off_transfer(oxphp_orig_curl_setopt_array, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static ZEND_NAMED_FUNCTION(oxphp_curl_multi_setopt_hook)
{
    oxphp_curl_wrap_arg(execute_data, true);
    oxphp_orig_curl_multi_setopt(INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static ZEND_NAMED_FUNCTION(oxphp_curl_upkeep_hook)
{
    oxphp_curl_call_off_transfer(oxphp_orig_curl_upkeep, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static ZEND_NAMED_FUNCTION(oxphp_curl_exec_hook)
{
    oxphp_curl_call(oxphp_orig_curl_exec, true, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static ZEND_NAMED_FUNCTION(oxphp_curl_multi_exec_hook)
{
    oxphp_curl_call(oxphp_orig_curl_multi_exec, true, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static ZEND_NAMED_FUNCTION(oxphp_curl_pause_hook)
{
    oxphp_curl_call(oxphp_orig_curl_pause, true, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static ZEND_NAMED_FUNCTION(oxphp_curl_multi_remove_handle_hook)
{
    oxphp_curl_call(oxphp_orig_curl_multi_remove_handle, true, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static ZEND_NAMED_FUNCTION(oxphp_curl_multi_close_hook)
{
    oxphp_curl_call(oxphp_orig_curl_multi_close, true, INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

/* CurlHandle and CurlMultiHandle, with the destruction of each made a call of ours. */
typedef struct {
    const char *class_lc;
    size_t class_lc_len;
    zend_class_entry *ce;
    const zend_object_handlers *orig;
    zend_object_handlers ours;
} oxphp_curl_handle_class;

static oxphp_curl_handle_class oxphp_curl_handle_classes[2] = {
    {"curlhandle", sizeof("curlhandle") - 1, NULL, NULL, {0}},
    {"curlmultihandle", sizeof("curlmultihandle") - 1, NULL, NULL, {0}},
};

static void oxphp_curl_handle_free(zend_object *object)
{
    oxphp_curl_free(oxphp_curl_handle_classes[0].orig->free_obj, object);
}

static void oxphp_curl_multi_handle_free(zend_object *object)
{
    oxphp_curl_free(oxphp_curl_handle_classes[1].orig->free_obj, object);
}

/* Swapped on the startup thread, as the session gate is. A build without
 * ext/curl has none of these functions, and nothing is installed. */
static void oxphp_curl_hooks_install(void)
{
    if (zend_hash_str_find_ptr(CG(function_table), "curl_exec", sizeof("curl_exec") - 1) == NULL) {
        return;
    }
    for (size_t i = 0; i < OXPHP_CURL_CALLBACK_OPTIONS; i++) {
        const char *name = oxphp_curl_callback_option_names[i].name;
        const zval *option = zend_get_constant_str(name, strlen(name));
        oxphp_curl_callback_options[i] = option != NULL && Z_TYPE_P(option) == IS_LONG ? Z_LVAL_P(option) : -1;
    }
    oxphp_curl_callback_register();
    zend_observer_fiber_destroy_register(oxphp_curl_scopes_forget);

    oxphp_hook_swap("curl_exec", sizeof("curl_exec") - 1,
                    oxphp_curl_exec_hook, &oxphp_orig_curl_exec);
    oxphp_hook_swap("curl_multi_exec", sizeof("curl_multi_exec") - 1,
                    oxphp_curl_multi_exec_hook, &oxphp_orig_curl_multi_exec);
    oxphp_hook_swap("curl_pause", sizeof("curl_pause") - 1,
                    oxphp_curl_pause_hook, &oxphp_orig_curl_pause);
    oxphp_hook_swap("curl_multi_remove_handle", sizeof("curl_multi_remove_handle") - 1,
                    oxphp_curl_multi_remove_handle_hook,
                    &oxphp_orig_curl_multi_remove_handle);
    oxphp_hook_swap("curl_multi_close", sizeof("curl_multi_close") - 1,
                    oxphp_curl_multi_close_hook, &oxphp_orig_curl_multi_close);
    oxphp_hook_swap("curl_setopt", sizeof("curl_setopt") - 1,
                    oxphp_curl_setopt_hook, &oxphp_orig_curl_setopt);
    oxphp_hook_swap("curl_setopt_array", sizeof("curl_setopt_array") - 1,
                    oxphp_curl_setopt_array_hook, &oxphp_orig_curl_setopt_array);
    oxphp_hook_swap("curl_multi_setopt", sizeof("curl_multi_setopt") - 1,
                    oxphp_curl_multi_setopt_hook, &oxphp_orig_curl_multi_setopt);
    oxphp_hook_swap("curl_upkeep", sizeof("curl_upkeep") - 1,
                    oxphp_curl_upkeep_hook, &oxphp_orig_curl_upkeep);

    void (*const frees[2])(zend_object *) = {oxphp_curl_handle_free, oxphp_curl_multi_handle_free};
    for (size_t i = 0; i < 2; i++) {
        oxphp_curl_handle_class *c = &oxphp_curl_handle_classes[i];
        zend_class_entry *ce = zend_hash_str_find_ptr(CG(class_table), c->class_lc, c->class_lc_len);
        if (ce == NULL || ce->default_object_handlers == NULL) {
            continue;
        }
        c->ce = ce;
        c->orig = ce->default_object_handlers;
        memcpy(&c->ours, c->orig, sizeof(zend_object_handlers));
        c->ours.free_obj = frees[i];
        ce->default_object_handlers = &c->ours;
    }
}

static void oxphp_curl_hooks_restore(void)
{
    oxphp_hook_restore("curl_exec", sizeof("curl_exec") - 1, oxphp_orig_curl_exec);
    oxphp_hook_restore("curl_multi_exec", sizeof("curl_multi_exec") - 1,
                       oxphp_orig_curl_multi_exec);
    oxphp_hook_restore("curl_pause", sizeof("curl_pause") - 1, oxphp_orig_curl_pause);
    oxphp_hook_restore("curl_multi_remove_handle", sizeof("curl_multi_remove_handle") - 1,
                       oxphp_orig_curl_multi_remove_handle);
    oxphp_hook_restore("curl_multi_close", sizeof("curl_multi_close") - 1,
                       oxphp_orig_curl_multi_close);
    oxphp_hook_restore("curl_setopt", sizeof("curl_setopt") - 1, oxphp_orig_curl_setopt);
    oxphp_hook_restore("curl_setopt_array", sizeof("curl_setopt_array") - 1,
                       oxphp_orig_curl_setopt_array);
    oxphp_hook_restore("curl_multi_setopt", sizeof("curl_multi_setopt") - 1,
                       oxphp_orig_curl_multi_setopt);
    oxphp_hook_restore("curl_upkeep", sizeof("curl_upkeep") - 1, oxphp_orig_curl_upkeep);
    oxphp_orig_curl_exec = NULL;
    oxphp_orig_curl_multi_exec = NULL;
    oxphp_orig_curl_pause = NULL;
    oxphp_orig_curl_multi_remove_handle = NULL;
    oxphp_orig_curl_multi_close = NULL;
    oxphp_orig_curl_setopt = NULL;
    oxphp_orig_curl_setopt_array = NULL;
    oxphp_orig_curl_multi_setopt = NULL;
    oxphp_orig_curl_upkeep = NULL;
    for (size_t i = 0; i < 2; i++) {
        oxphp_curl_handle_class *c = &oxphp_curl_handle_classes[i];
        if (c->ce != NULL) {
            c->ce->default_object_handlers = c->orig;
            c->ce = NULL;
        }
    }
}

/* ─── cURL waits and the handles they run on (category "curl") ──
 * libcurl waits for a transfer in its own poll(), which returns into libcurl and
 * not into libphp, so the "net" category never sees it. The bridge hands those
 * waits to oxphp_curl_park(), which parks them on the same terms as a net wait,
 * but only from the frame of one of the calls in the table below.
 *
 * Parking inside such a call lets other fibers run while a handle is in the
 * middle of libcurl, and in worker mode a handle kept in a static or in a
 * container is shared between requests. A second call on that handle meanwhile is
 * refused by libcurl (CURLE_RECURSIVE_API_CALL, CURLM_RECURSIVE_API_CALL), or does
 * worse: ext/curl empties the handle's CURLOPT_RETURNTRANSFER buffer before
 * curl_exec() and curl_multi_add_handle() reach libcurl, and curl_setopt() frees
 * the value it replaces (a CURLOPT_POSTFIELDS body the transfer may be sending,
 * for one). So each call in the table claims its handles for its length, and the
 * same call from another fiber waits for them, as a database call waits for its
 * connection.
 * An easy handle in a multi handle is in a transfer between the calls on the multi
 * handle too, and whoever drives that may be another fiber. A call on such a
 * handle also waits for the multi handle, and, but for the few calls made for a
 * transfer under way, for the fiber that added it to take it out: libcurl leaves
 * changing the options of a transfer under way undefined
 * (docs/libcurl/curl_easy_setopt.md, 8.23.0).
 * SYNC: php-src/ext/curl/interface.c PHP_FUNCTION(curl_exec),
 *       _php_curl_cleanup_handle(); php-src/ext/curl/multi.c
 *       PHP_FUNCTION(curl_multi_add_handle), PHP_FUNCTION(curl_multi_remove_handle),
 *       PHP_FUNCTION(curl_multi_close), curl_multi_free_obj();
 *       php-src/Zend/zend_weakrefs.c; libcurl 8.23.0 lib/setopt.c
 *       setopt_copypostfields(), lib/easy.c curl_easy_perform() */

/* The callback the bridge hands a libcurl wait to: see oxphp_net_park_result. A
 * wait of a callback the transfer runs is on a deeper frame than the call's, and
 * one made outside every call in the table — a handle destroyed there — has no
 * call around it; both are left on the thread. A handle destroyed inside one of
 * them waits on that call's frame and is parked with it. A wait of a call a
 * callback held a bailout in fails, which ends the transfer: the request is over,
 * nothing else runs on the thread until the call returns, and a transfer a debug
 * callback failed in would otherwise run for as long as the server sends. */
static int oxphp_curl_park(struct pollfd *fds, unsigned long nfds, int timeout_ms)
{
    const oxphp_curl_scope *scope = oxphp_curl_scope_innermost();
    if (scope != NULL && scope->held) return OXPHP_NET_PARK_CANCELLED;

    oxphp_request_fiber *self = oxphp_current_fiber;
    if (self == NULL || self->curl_op.frame == NULL
        || EG(current_execute_data) != self->curl_op.frame) {
        return OXPHP_NET_PARK_DECLINED;
    }
    if (self->curl_op.cancelled) return OXPHP_NET_PARK_CANCELLED;
    if (self->drain_kill) {
        self->curl_op.cancelled = true;
        return OXPHP_NET_PARK_CANCELLED;
    }
    if (self->net_park_off && !self->curl_op.after_cancel) {
        self->curl_op.cancelled = true;
        return OXPHP_NET_PARK_CANCELLED;
    }
    if (self->net_park_off || self->net_park_hold != 0 || nfds > OXPHP_MAX_WAIT_FDS) {
        return OXPHP_NET_PARK_DECLINED;
    }

    self->curl_op.in_wait = true;
    int rc = oxphp_net_wait_copy(fds, nfds, timeout_ms);
    self->curl_op.in_wait = false;
    if (rc == OXPHP_FIBER_DRAINED) {
        /* The bail is the call's to make, once libcurl is out (oxphp_curl_guarded). */
        self->curl_op.cancelled = true;
        self->net_park_off = true;
        return OXPHP_NET_PARK_CANCELLED;
    }
    if (rc == OXPHP_FIBER_UNWIND || rc == -1) {
        self->curl_op.cancelled = true;
        self->net_park_off = true;
        /* An unwind has its exception already. */
        if (rc == -1) {
            oxphp_throw_exception("OxPHP\\Async\\AsyncException", "Async task cancelled", 0);
        }
        return OXPHP_NET_PARK_CANCELLED;
    }
    if (rc == -2) return OXPHP_NET_PARK_DEADLINE;
    if (rc == 0) return OXPHP_NET_PARK_DECLINED;
    return OXPHP_NET_PARK_WOKE;
}

/* The calls that are claimed, how many of their leading arguments are handles to
 * claim — the easy handle, the multi handle, or both — and which of them is the
 * easy handle, 0 for none. Left out are the calls that only read a handle —
 * curl_getinfo(), curl_errno(), curl_error(), curl_multi_getcontent(),
 * curl_multi_info_read() and the like — which change nothing a parked transfer
 * depends on, curl_close(), which does nothing, and the share-handle calls. */
#define OXPHP_CURL_GUARDS(X)           \
    X(curl_exec, 1, 1)                 \
    X(curl_setopt, 1, 1)               \
    X(curl_setopt_array, 1, 1)         \
    X(curl_reset, 1, 1)                \
    X(curl_pause, 1, 1)                \
    X(curl_upkeep, 1, 1)               \
    X(curl_multi_exec, 1, 0)           \
    X(curl_multi_select, 1, 0)         \
    X(curl_multi_setopt, 1, 0)         \
    X(curl_multi_close, 1, 0)          \
    X(curl_multi_add_handle, 2, 2)     \
    X(curl_multi_remove_handle, 2, 2)

typedef struct {
    const char *name;
    size_t name_len;
    uint32_t nkeys;
    uint32_t easy_arg;
    zif_handler orig;
} oxphp_curl_guard;

enum {
#define X(fname, nkeys, easy_arg) OXPHP_CURL_GUARD_##fname,
    OXPHP_CURL_GUARDS(X)
#undef X
    OXPHP_CURL_GUARD_COUNT
};

/* Written on the startup thread, as the session gate is. */
static oxphp_curl_guard oxphp_curl_guards[OXPHP_CURL_GUARD_COUNT] = {
#define X(fname, nkeys, easy_arg) { #fname, sizeof(#fname) - 1, nkeys, easy_arg, NULL },
    OXPHP_CURL_GUARDS(X)
#undef X
};

/* An easy handle's place in a multi handle, from the curl_multi_add_handle() that
 * put it there until it is taken out. `claim` is what the fiber that added it holds
 * meanwhile, and a call on the handle from elsewhere waits for: the handle's address
 * with bit 1 set, apart from the call claim on the handle and from the odd keys of
 * the PDO constructor gate. A waiter holds the handle as its argument, so the key
 * cannot pass to another object while it waits, as the address of an entry freed
 * on removal and handed out again by the allocator could. `done` is set once the
 * transfer is seen to have ended: libcurl writes nothing more to the handle before
 * it is added again, into an entry of its own. */
typedef struct {
    zend_object *multi;
    void *claim;
    bool done;
} oxphp_curl_member;

/* Easy handle → oxphp_curl_member, weakly keyed by the easy handle, so that an
 * entry goes in the handle's own destruction, before its object number and memory
 * are handed out again: ext/curl lets go of a multi handle's easy handles before
 * their entries are removed — inside curl_multi_close(), and in
 * curl_multi_free_obj() ahead of the multi handle's weak notification (8.4.27 and
 * 8.5.12) — and a destructor run in between can build a handle in their place.
 * Weakly keyed by multi handle, the second table removes the entries of a multi
 * handle closed or freed, which takes its easy handles out without a call on any
 * of them. Both live in the request's arena. */
static __thread HashTable *oxphp_curl_members = NULL;
static __thread HashTable *oxphp_curl_multis = NULL;

static void oxphp_curl_member_dtor(zval *zv)
{
    oxphp_curl_member *member = Z_PTR_P(zv);
    oxphp_claim_forget(member->claim);
    efree(member);
}

static void oxphp_curl_multi_gone(zval *zv)
{
    zend_ulong key;
    oxphp_curl_member *member;
    ZEND_HASH_FOREACH_NUM_KEY_PTR(oxphp_curl_members, key, member) {
        if (member->multi == Z_PTR_P(zv)) {
            zend_weakrefs_hash_del(oxphp_curl_members, zend_weakref_key_to_object(key));
        }
    } ZEND_HASH_FOREACH_END();
}

static oxphp_curl_member *oxphp_curl_member_find(const zend_object *easy)
{
    if (oxphp_curl_members == NULL) return NULL;
    return zend_hash_index_find_ptr(oxphp_curl_members, zend_object_to_weakref_key(easy));
}

static void oxphp_curl_member_add(zend_object *easy, zend_object *multi,
                                  oxphp_request_fiber *self)
{
    if (oxphp_curl_members == NULL) {
        ALLOC_HASHTABLE(oxphp_curl_members);
        zend_hash_init(oxphp_curl_members, 8, NULL, oxphp_curl_member_dtor, 0);
        ALLOC_HASHTABLE(oxphp_curl_multis);
        zend_hash_init(oxphp_curl_multis, 8, NULL, oxphp_curl_multi_gone, 0);
    }
    oxphp_curl_member *member = emalloc(sizeof(*member));
    member->multi = multi;
    member->claim = (void *) ((uintptr_t) easy | 2);
    member->done = false;
    /* zend_weakrefs_hash_add() does not replace an entry. */
    (void) zend_weakrefs_hash_del(oxphp_curl_members, easy);
    (void) zend_weakrefs_hash_add_ptr(oxphp_curl_members, easy, member);
    /* NULL when the multi handle is already in: one registration covers it. */
    (void) zend_weakrefs_hash_add_ptr(oxphp_curl_multis, multi, multi);
    if (self != NULL) (void) oxphp_claim_acquire(member->claim, self);
}

/* A call made outside any fiber that takes an easy handle out of a multi handle
 * another fiber is in a call on, or sets options on a handle so taken out, kept
 * until the multi handle is free (oxphp_curl_defer() says which). In the order
 * made, in the request's arena. Each entry holds its arguments and the multi
 * handle. */
typedef struct oxphp_curl_deferred {
    struct oxphp_curl_deferred *next;
    zend_function *fn;
    const oxphp_curl_guard *g;
    zend_object *multi;
    zend_object *easy;
    uint32_t argc;
    zval args[3];
} oxphp_curl_deferred;

static __thread oxphp_curl_deferred *oxphp_curl_deferred_head = NULL;
static __thread bool oxphp_curl_deferred_running = false;

static void oxphp_curl_deferred_free(oxphp_curl_deferred *e)
{
    for (uint32_t i = 0; i < e->argc; i++) zval_ptr_dtor(&e->args[i]);
    OBJ_RELEASE(e->multi);
    efree(e);
}

/* Before the executor frees the objects: an entry left in a weak table past it
 * would be reached from its object's destruction after the table is gone.
 * zend_weakrefs_hash_clean() is 8.5 only. A deferred call still waiting is
 * dropped: zend_call_destructors() has run, so releasing what it holds runs no
 * destructor. */
static void oxphp_curl_members_destroy(void)
{
    while (oxphp_curl_deferred_head != NULL) {
        oxphp_curl_deferred *e = oxphp_curl_deferred_head;
        oxphp_curl_deferred_head = e->next;
        oxphp_curl_deferred_free(e);
    }
    oxphp_curl_deferred_running = false;

    if (oxphp_curl_multis == NULL) return;

    zend_object *multi;
    ZEND_HASH_FOREACH_PTR(oxphp_curl_multis, multi) {
        zend_weakrefs_hash_del(oxphp_curl_multis, multi);
    } ZEND_HASH_FOREACH_END();
    zend_hash_destroy(oxphp_curl_multis);
    FREE_HASHTABLE(oxphp_curl_multis);
    oxphp_curl_multis = NULL;

    zend_ulong key;
    ZEND_HASH_FOREACH_NUM_KEY(oxphp_curl_members, key) {
        zend_weakrefs_hash_del(oxphp_curl_members, zend_weakref_key_to_object(key));
    } ZEND_HASH_FOREACH_END();
    zend_hash_destroy(oxphp_curl_members);
    FREE_HASHTABLE(oxphp_curl_members);
    oxphp_curl_members = NULL;
}

/* Keep the tables in step with a call that has returned, by what it returned and
 * not by whether an exception is pending: ext/curl adds, removes and closes past a
 * warning an error handler throws for, and past an exception a progress callback
 * throws as libcurl ends a transfer under way (multi.c, 8.4.27 and 8.5.12).
 * curl_multi_add_handle() and curl_multi_remove_handle() change ext/curl's list on
 * CURLM_OK alone, which they return only once their arguments have passed. A
 * handle a server push brings in is added inside curl_multi_exec() and is not
 * tracked. A curl_multi_select() that returned activity hands the count to the
 * calls waiting for the handle, for a select among them (oxphp_curl_guarded()
 * says why). */
static void oxphp_curl_track(const oxphp_curl_guard *g, zend_execute_data *execute_data,
                             const zval *return_value, oxphp_request_fiber *self)
{
    const oxphp_curl_guard *add = &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_multi_add_handle];
    const oxphp_curl_guard *remove = &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_multi_remove_handle];
    if (g == add || g == remove) {
        if (Z_TYPE_P(return_value) != IS_LONG || Z_LVAL_P(return_value) != 0 /* CURLM_OK */) {
            return;
        }
        zend_object *multi = Z_OBJ_P(ZEND_CALL_ARG(execute_data, 1));
        zend_object *easy = Z_OBJ_P(ZEND_CALL_ARG(execute_data, 2));
        if (g == add) {
            oxphp_curl_member_add(easy, multi, self);
            return;
        }
        oxphp_curl_member *member = oxphp_curl_member_find(easy);
        if (member != NULL && member->multi == multi) {
            (void) zend_weakrefs_hash_del(oxphp_curl_members, easy);
        }
    } else if (g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_multi_exec]) {
        if (oxphp_curl_members == NULL || ZEND_NUM_ARGS() != 2
            || Z_TYPE_P(return_value) != IS_LONG || Z_LVAL_P(return_value) != 0 /* CURLM_OK */) {
            return;
        }
        zval *running = ZEND_CALL_ARG(execute_data, 2);
        ZVAL_DEREF(running);
        if (Z_TYPE_P(running) != IS_LONG || Z_LVAL_P(running) != 0) return;
        /* libcurl counts every transfer added and not ended, one not yet started
         * included, so 0 means each member's has ended. */
        zend_object *multi = Z_OBJ_P(ZEND_CALL_ARG(execute_data, 1));
        oxphp_curl_member *member;
        ZEND_HASH_FOREACH_PTR(oxphp_curl_members, member) {
            if (member->multi == multi) member->done = true;
        } ZEND_HASH_FOREACH_END();
    } else if (g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_multi_select]) {
        zval *multi = ZEND_NUM_ARGS() >= 1 ? ZEND_CALL_ARG(execute_data, 1) : NULL;
        if (multi != NULL && Z_TYPE_P(multi) == IS_OBJECT
            && Z_TYPE_P(return_value) == IS_LONG && Z_LVAL_P(return_value) > 0) {
            oxphp_curl_waiters_saw_activity(Z_OBJ_P(multi), Z_LVAL_P(return_value));
        }
    } else if (g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_multi_close]) {
        /* It returns nothing either way. Only a multi handle is in the table, so
         * an object the call refused finds nothing to remove. */
        zval *multi = ZEND_NUM_ARGS() == 1 ? ZEND_CALL_ARG(execute_data, 1) : NULL;
        if (oxphp_curl_multis != NULL && multi != NULL && Z_TYPE_P(multi) == IS_OBJECT) {
            (void) zend_weakrefs_hash_del(oxphp_curl_multis, Z_OBJ_P(multi));
        }
    }
}

/* libcurl's option and message numbers, which ext/curl passes to PHP unchanged and
 * libcurl keeps as ABI; curl.h is not among the headers this file is built against. */
#define OXPHP_CURLOPT_VERBOSE 41
#define OXPHP_CURLOPT_PRIVATE 10103
#define OXPHP_CURLMSG_DONE 1

/* The calls that do not wait for the fiber that added the handle to take it out.
 * curl_multi_remove_handle() is how it comes out. The rest are made on a transfer
 * under way, and HTTP clients make them on other requests' transfers in a multi
 * handle they share: curl_pause() (libcurl 8.23.0 curl_easy_pause.md: it marks "a
 * running connection"), and curl_setopt() of CURLOPT_PRIVATE, which ext/curl keeps
 * to itself (interface.c, 8.4 and 8.5), or of CURLOPT_VERBOSE, a flag libcurl
 * only reads to log (lib/setopt.c). */
static bool oxphp_curl_skips_membership(const oxphp_curl_guard *g,
                                        zend_execute_data *execute_data)
{
    if (g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_multi_remove_handle]
        || g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_pause]) {
        return true;
    }
    if (g != &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_setopt] || ZEND_NUM_ARGS() < 2) {
        return false;
    }
    zval *option = ZEND_CALL_ARG(execute_data, 2);
    return Z_TYPE_P(option) == IS_LONG
        && (Z_LVAL_P(option) == OXPHP_CURLOPT_PRIVATE
            || Z_LVAL_P(option) == OXPHP_CURLOPT_VERBOSE);
}

/* The keys a call waits for: its handle arguments and, for an easy handle in a
 * multi handle, that multi handle and the membership, which comes last and is only
 * waited for, never taken. A fiber that holds the multi handle is driving it, and
 * its call comes from a callback of the transfer, which libcurl allows. Outside any
 * fiber the multi handle is a key even when nobody holds it: the calls deferred on
 * it run first (oxphp_curl_defer()). Returns the count of keys to take; `*total`
 * adds the membership. */
#define OXPHP_CURL_MAX_KEYS 4
static size_t oxphp_curl_keys(const oxphp_curl_guard *g, zend_execute_data *execute_data,
                              oxphp_request_fiber *self, void **keys, size_t *total)
{
    size_t n = 0;
    for (uint32_t i = 1; i <= g->nkeys && i <= ZEND_NUM_ARGS(); i++) {
        zval *arg = ZEND_CALL_ARG(execute_data, i);
        if (Z_TYPE_P(arg) == IS_OBJECT) keys[n++] = Z_OBJ_P(arg);
    }
    *total = n;

    zval *easy = g->easy_arg != 0 && g->easy_arg <= ZEND_NUM_ARGS()
                     ? ZEND_CALL_ARG(execute_data, g->easy_arg) : NULL;
    oxphp_curl_member *member = easy != NULL && Z_TYPE_P(easy) == IS_OBJECT
                                    ? oxphp_curl_member_find(Z_OBJ_P(easy)) : NULL;
    if (member == NULL || (self != NULL && oxphp_claim_owner(member->multi) == self)) return n;

    /* The multi handle argument of curl_multi_remove_handle() is usually this one. */
    if (keys[0] != member->multi) keys[n++] = member->multi;
    *total = n;
    if (!oxphp_curl_skips_membership(g, execute_data)) keys[(*total)++] = member->claim;
    return n;
}

/* A call that could not have its handles is not made: run inside another fiber's
 * call, or inside its transfer, it is the corruption the claim exists to prevent.
 * Thrown rather than returned as false, which every caller would read as a failed
 * transfer. */
static void oxphp_curl_guard_refuse(const oxphp_curl_guard *g, oxphp_claim_wait_end end,
                                    const void *held, bool transfer, int64_t budget_ns)
{
    if (end == OXPHP_CLAIM_WAIT_UNWOUND) return; /* its exception is pending */
    if (end == OXPHP_CLAIM_WAIT_CANCELLED) {
        oxphp_throw_exception("OxPHP\\Async\\AsyncException", "Async task cancelled", 0);
        return;
    }

    char why[160];
    if (end == OXPHP_CLAIM_WAIT_UNSUSPENDABLE) {
        snprintf(why, sizeof(why),
                 "waiting for it means suspending, which cannot be done here (a userland "
                 "Fiber is running, or the server does not switch fibers at this point)");
    } else if (end == OXPHP_CLAIM_WAIT_DEADLOCK) {
        snprintf(why, sizeof(why),
                 "that fiber is itself waiting in session_start() for the session this "
                 "request has open");
    } else {
        snprintf(why, sizeof(why), "%s within %lld s",
                 transfer ? "it was not taken out" : "that call did not return",
                 (long long) (budget_ns / 1000000000));
    }

    char msg[512];
    if (transfer) {
        snprintf(msg, sizeof(msg),
                 "oxphp: %s() was not called: another fiber added the handle to a multi "
                 "handle, and %s. Made now, the call would change that fiber's transfer "
                 "while it is under way", g->name, why);
    } else {
        snprintf(msg, sizeof(msg),
                 "oxphp: %s() was not called: another fiber is in the middle of a cURL call "
                 "on the same handle, and %s. Made now, the call would land inside that "
                 "fiber's transfer", g->name, why);
    }

    static __thread int64_t last_ns = 0;
    if (oxphp_contended_log_ready(&last_ns)) {
        /* A membership claim is its easy handle's address with bit 1 set. */
        const void *handle = transfer ? (const void *) ((uintptr_t) held & ~(uintptr_t) 2) : held;
        char line[640];
        snprintf(line, sizeof(line),
                 "%s (cURL handle %p; logged at most once a second on this thread)", msg, handle);
        oxphp_log_server(line);
    }
    oxphp_throw_exception("OxPHP\\Async\\AsyncException", msg, 0);
}

/* A waiting call other than a loop's own ends the curl_multi_select() in which
 * another fiber holds one of its handles, as the select's timeout would, so that it
 * gets in at the holder's next call rather than after the timeout. The select
 * returns 0, which its callers loop on: libcurl returns 0 early on EINTR too
 * (lib/select.c Curl_poll(), 8.23.0).
 * It does so when it becomes able to go ahead but for those selects, not before and
 * not again: ended while a handle of the call is still held elsewhere, the select
 * would only be followed by the holder's next one, which the call would then wait
 * out; and a select run from a callback of a call that holds another of its handles
 * looks like all that keeps it waiting, but its loop cannot let it in, and would
 * have every select ended.
 * Not for a loop's own calls: the select under way returns on data for any transfer
 * in the handle, and the next curl_multi_exec() moves them all; and two loops that
 * suspend between their calls, while callbacks wait on I/O say, would end each
 * other's selects in turn, neither waiting for data. */
typedef struct oxphp_curl_select_ender {
    void *const *keys;
    size_t nkeys;
    size_t total;
    const oxphp_request_fiber *self;
    bool could_go;
} oxphp_curl_select_ender;

static void oxphp_curl_end_selects(void *ctx)
{
    oxphp_curl_select_ender *e = ctx;
    bool go = true;
    for (size_t i = 0; i < e->total && go; i++) {
        const oxphp_request_fiber *owner = oxphp_claim_owner(e->keys[i]);
        go = owner == NULL || owner == e->self
             || (i < e->nkeys && owner->curl_op.select && owner->curl_op.in_wait);
    }
    if (go && !e->could_go) {
        for (size_t i = 0; i < e->nkeys; i++) {
            oxphp_request_fiber *owner = oxphp_claim_owner(e->keys[i]);
            if (owner != NULL && owner != e->self) oxphp_fiber_expire_io(owner);
        }
    }
    e->could_go = go;
}

/* curl_multi_exec() in a fiber, on a multi handle another fiber is in a call on, a
 * loop's curl_multi_select() say, does not wait for it: it returns CURLM_OK without
 * going into libcurl, and whichever request's curl_multi_exec() runs next moves
 * every transfer in the handle. An HTTP client may raise a re-entry flag around its
 * curl_multi_exec() (Symfony HttpClient 8.1.11 does, in CurlResponse::perform()),
 * and a request suspended there would leave it raised for every other request on a
 * shared client. $still_running gets the count of handles tracked in the multi
 * handle, so that a loop goes on to its curl_multi_select() rather than ending. Any
 * other arguments are ext/curl's to refuse. */
static bool oxphp_curl_exec_passed_over(const oxphp_curl_guard *g, zend_execute_data *execute_data,
                                        zval *return_value, const oxphp_request_fiber *self)
{
    if (g != &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_multi_exec] || ZEND_NUM_ARGS() != 2) {
        return false;
    }
    zval *mh = ZEND_CALL_ARG(execute_data, 1);
    /* By name: ext/curl's curl_multi_ce is a symbol of ext/curl, which may be a
     * shared extension or not loaded at all. */
    if (Z_TYPE_P(mh) != IS_OBJECT
        || !zend_string_equals_literal(Z_OBJCE_P(mh)->name, "CurlMultiHandle")) {
        return false;
    }
    const oxphp_request_fiber *owner = oxphp_claim_owner(Z_OBJ_P(mh));
    if (owner == NULL || owner == self) return false;
    /* Where this fiber cannot be suspended, in a userland Fiber say, neither can the
     * loop's wait, so the holder would never go on: the call waits as the others
     * do, which refuses it there. */
    if (!oxphp_fiber_can_park()) return false;

    zend_long running = 0;
    if (oxphp_curl_members != NULL) {
        const oxphp_curl_member *member;
        ZEND_HASH_FOREACH_PTR(oxphp_curl_members, member) {
            if (member->multi == Z_OBJ_P(mh)) running++;
        } ZEND_HASH_FOREACH_END();
    }
    /* A reference however it is called: the parameter is by reference, and
     * zend_call_function() wraps a value passed to one (8.4.27 and 8.5.12). */
    ZEND_TRY_ASSIGN_REF_LONG(ZEND_CALL_ARG(execute_data, 2), running);
    RETVAL_LONG(0); /* CURLM_OK */
    return true;
}

/* Whether a fiber is in a call on `key` now, rather than holding its claim past a
 * bailout out of one, which lasts to the end of the request. */
static bool oxphp_curl_in_call(const void *key)
{
    const oxphp_request_fiber *owner = oxphp_claim_owner(key);
    return owner != NULL && owner->curl_op.frame != NULL;
}

/* Code outside any fiber cleaning up a transfer in a multi handle another fiber is
 * in a call on, as an HTTP client's response destructor does: taking the easy
 * handle out, then unsetting its callbacks. It cannot wait; made now, the removal
 * is refused by libcurl as a call inside the one under way (CURLM_RECURSIVE_API_CALL,
 * lib/api.c Curl_mapi_enter(), 8.23.0); and a refusal leaves the client's cleanup
 * half done, the handle in the multi handle for good. So curl_multi_remove_handle()
 * returns CURLM_OK, curl_setopt() and curl_setopt_array() on a handle so taken out
 * return true, and the calls are made in order, through their guards, by the
 * first call that takes the multi handle free (oxphp_curl_deferred_run()). The
 * handle stays in the multi handle until then. curl_setopt() of an option that
 * skips the membership goes ahead at once even on a handle so taken out: a client
 * turns CURLOPT_VERBOSE off and then closes the stream libcurl logs to (Symfony
 * HttpClient 8.2.0 CurlResponse::closeDebugBuffer()), and the removal, carried out
 * later, would log to the closed stream. Any other call takes the ordinary path. */
static bool oxphp_curl_defer(const oxphp_curl_guard *g, zend_execute_data *execute_data,
                             zval *return_value)
{
    const oxphp_curl_guard *remove = &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_multi_remove_handle];
    zend_object *multi;
    zend_object *easy;
    if (g == remove) {
        if (ZEND_NUM_ARGS() != 2 || Z_TYPE_P(ZEND_CALL_ARG(execute_data, 1)) != IS_OBJECT
            || Z_TYPE_P(ZEND_CALL_ARG(execute_data, 2)) != IS_OBJECT) {
            return false;
        }
        easy = Z_OBJ_P(ZEND_CALL_ARG(execute_data, 2));
        const oxphp_curl_member *member = oxphp_curl_member_find(easy);
        if (member == NULL || member->multi != Z_OBJ_P(ZEND_CALL_ARG(execute_data, 1))) {
            return false;
        }
        multi = member->multi;
    } else if ((g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_setopt] && ZEND_NUM_ARGS() == 3
                && Z_TYPE_P(ZEND_CALL_ARG(execute_data, 2)) == IS_LONG
                && !oxphp_curl_skips_membership(g, execute_data))
               || (g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_setopt_array]
                   && ZEND_NUM_ARGS() == 2
                   && Z_TYPE_P(ZEND_CALL_ARG(execute_data, 2)) == IS_ARRAY)) {
        if (Z_TYPE_P(ZEND_CALL_ARG(execute_data, 1)) != IS_OBJECT) return false;
        easy = Z_OBJ_P(ZEND_CALL_ARG(execute_data, 1));
        const oxphp_curl_deferred *pending = oxphp_curl_deferred_head;
        while (pending != NULL && !(pending->g == remove && pending->easy == easy)) {
            pending = pending->next;
        }
        if (pending == NULL) return false;
        multi = pending->multi;
    } else {
        return false;
    }
    /* On a multi handle no call is on, the ordinary path runs the queue first. */
    if (!oxphp_curl_in_call(multi) || oxphp_curl_in_call(easy)) return false;

    oxphp_curl_deferred *e = emalloc(sizeof(*e));
    e->next = NULL;
    /* Not EX(func): a call made through a Closure of the function runs the copy
     * inside that Closure, which can be freed before the call is carried out. */
    e->fn = zend_hash_str_find_ptr(CG(function_table), g->name, g->name_len);
    ZEND_ASSERT(e->fn != NULL);
    e->g = g;
    e->multi = multi;
    GC_ADDREF(multi);
    e->easy = easy;
    e->argc = ZEND_NUM_ARGS();
    for (uint32_t i = 0; i < e->argc; i++) {
        ZVAL_COPY_DEREF(&e->args[i], ZEND_CALL_ARG(execute_data, i + 1));
    }
    oxphp_curl_deferred **tail = &oxphp_curl_deferred_head;
    while (*tail != NULL) tail = &(*tail)->next;
    *tail = e;

    if (g == remove) {
        RETVAL_LONG(0); /* CURLM_OK */
    } else {
        RETVAL_TRUE;
    }
    return true;
}

/* Make the calls deferred on `multi`, in order. They run in the current fiber, or
 * outside any, and an exception one throws is logged and dropped: the code that
 * made it was told it succeeded long ago. An exit or a fiber's unwinding stops the
 * queue and is left pending, and true tells the caller to return with it. */
static bool oxphp_curl_deferred_drain(const void *multi)
{
    for (;;) {
        oxphp_curl_deferred **link = &oxphp_curl_deferred_head;
        while (*link != NULL && (*link)->multi != multi) link = &(*link)->next;
        oxphp_curl_deferred *e = *link;
        if (e == NULL) break;
        *link = e->next;

        /* A bailout out of the call leaves `e` to the arena: releasing what it
         * holds there could run destructors on the way to the fatal's handler. */
        zval rv;
        ZVAL_UNDEF(&rv);
        zend_call_known_function(e->fn, NULL, NULL, &rv, e->argc, e->args, NULL);

        zend_object *ex = EG(exception);
        bool failed = ex != NULL || Z_TYPE(rv) == IS_FALSE
                      || (Z_TYPE(rv) == IS_LONG && Z_LVAL(rv) != 0);
        static __thread int64_t last_ns = 0;
        if (failed && (ex == NULL || !(zend_is_unwind_exit(ex) || zend_is_graceful_exit(ex)))
            && oxphp_contended_log_ready(&last_ns)) {
            char line[384];
            snprintf(line, sizeof(line),
                     "oxphp: %s(), made outside any fiber while another fiber was in the "
                     "middle of a cURL call on the multi handle, failed when it was carried "
                     "out after that call%s%s (logged at most once a second on this thread)",
                     e->g->name, ex != NULL ? ": " : "",
                     ex != NULL ? ZSTR_VAL(ex->ce->name) : "");
            oxphp_log_server(line);
        }
        zval_ptr_dtor(&rv);
        oxphp_curl_deferred_free(e);

        if (EG(exception) != NULL) {
            if (zend_is_unwind_exit(EG(exception)) || zend_is_graceful_exit(EG(exception))) {
                return true;
            }
            oxphp_discard_pending_exception();
        }
    }
    return false;
}

/* Run the queue of `multi` before a call goes ahead on it (oxphp_curl_deferred_drain()).
 * Outside any fiber a call made from the queue finds the multi handle free, and
 * would run the queue itself, making the calls after it first: `running` stops
 * that, and a bailout out of anything the queue runs, a destructor included, must
 * not leave it set for the rest of the thread. A fiber holds the multi handle while
 * it runs the queue, so its calls do not take it and run nothing; and a flag it kept
 * while parked in one of them would hold up every other fiber's queue. */
static bool oxphp_curl_deferred_run(const void *multi)
{
    if (oxphp_curl_deferred_head == NULL) return false;
    if (oxphp_current_fiber != NULL) return oxphp_curl_deferred_drain(multi);
    if (oxphp_curl_deferred_running) return false;

    volatile bool stop = false;
    oxphp_curl_deferred_running = true;
    zend_try {
        stop = oxphp_curl_deferred_drain(multi);
    } zend_catch {
        oxphp_curl_deferred_running = false;
        zend_bailout();
    } zend_end_try();
    oxphp_curl_deferred_running = false;
    return stop;
}

static void oxphp_curl_guarded(const oxphp_curl_guard *g, INTERNAL_FUNCTION_PARAMETERS)
{
    oxphp_request_fiber *self = oxphp_current_fiber;
    if (self == NULL) {
        /* Code outside any fiber, a destructor the worker runs between two slices,
         * cannot wait, so a handle another fiber is in the middle of a call on
         * refuses it, unless the call is one of a transfer's cleanup that can be
         * deferred (oxphp_curl_defer()). The claim left by a bailout out of a call
         * does not refuse it, unless its owner has since gone into another call, a
         * shutdown function's say. The membership alone does not refuse it: it
         * lasts until the handle is taken out, and would turn away a handle no call
         * is using; nor does the multi handle refuse curl_setopt() of the options
         * that skip the membership. curl_multi_exec() is refused too rather than
         * passed over: the holder cannot go on before this code returns, so a loop
         * run until no transfer is left would never end. */
        if (oxphp_curl_defer(g, execute_data, return_value)) return;
        void *keys[OXPHP_CURL_MAX_KEYS];
        size_t total;
        size_t nkeys = oxphp_curl_keys(g, execute_data, NULL, keys, &total);
        size_t checked = g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_setopt]
                                 && oxphp_curl_skips_membership(g, execute_data)
                             ? MIN(nkeys, 1) : nkeys;
        for (size_t i = 0; i < checked; i++) {
            if (oxphp_curl_in_call(keys[i])) {
                oxphp_curl_guard_refuse(g, OXPHP_CLAIM_WAIT_UNSUSPENDABLE, keys[i], false, 0);
                return;
            }
        }
        for (size_t i = 0; i < nkeys; i++) {
            if (!oxphp_curl_in_call(keys[i]) && oxphp_curl_deferred_run(keys[i])) return;
        }
        g->orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
        oxphp_curl_track(g, execute_data, return_value, NULL);
        return;
    }
    if (oxphp_curl_exec_passed_over(g, execute_data, return_value, self)) return;

    /* Read without touching them: the original handler is still the one that
     * validates and consumes the arguments. */
    void *keys[OXPHP_CURL_MAX_KEYS];
    size_t total;
    size_t nkeys = oxphp_curl_keys(g, execute_data, self, keys, &total);

    int64_t budget_ns = 0; /* the bound is never 0: unread until the first wait */
    struct timespec started;
    bool loop_call = g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_multi_exec]
                     || g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_multi_select];
    /* An earlier waiter is let in where a loop holding the handle is suspended,
     * inside curl_multi_select() or curl_exec(). A call that does not wait inside
     * libcurl goes ahead on free handles: suspended there, it would be in the middle
     * of its caller's code, inside an HTTP client's perform() say (above), and the
     * waiter gets in at the loop's next select anyway. A call that has waited
     * keeps its place in the order. */
    bool yields = g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_exec]
                  || g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_multi_select];
    oxphp_curl_select_ender ender = { .keys = keys, .self = self };
    for (;;) {
        void *held = NULL;
        for (size_t i = 0; i < total && held == NULL; i++) {
            oxphp_request_fiber *owner = oxphp_claim_owner(keys[i]);
            if (owner != NULL && owner != self) held = keys[i];
        }
        if (held == NULL
            && ((budget_ns == 0 && !yields)
                || !oxphp_curl_turn_is_anothers(self, keys, (uint32_t) nkeys))) {
            break;
        }

        /* One bound for the whole call, however many rounds it takes. */
        if (budget_ns == 0) {
            budget_ns = oxphp_claim_budget_ns();
            clock_gettime(CLOCK_MONOTONIC, &started);
        }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t left_ns = budget_ns - ((int64_t) (now.tv_sec - started.tv_sec) * 1000000000
                                       + (now.tv_nsec - started.tv_nsec));
        oxphp_curl_wait_enter(self, keys, (uint32_t) nkeys, (uint32_t) total);
        ender.nkeys = nkeys;
        ender.total = total;
        ender.could_go = false;
        oxphp_claim_wait_end end = left_ns > 0
            ? oxphp_claim_await(keys, total, self, left_ns, &held,
                                loop_call ? NULL : oxphp_curl_end_selects, &ender)
            : OXPHP_CLAIM_WAIT_BUDGET;
        /* Still no one holds the handles (the await names a key only when it finds
         * it held): this call was only letting an earlier one in, and goes ahead
         * when it cannot wait for that, as it would if no one were waiting. Refusing
         * it would turn the holder's courtesy into a failure of its own transfer. */
        if (held == NULL
            && (end == OXPHP_CLAIM_WAIT_UNSUSPENDABLE || end == OXPHP_CLAIM_WAIT_BUDGET)) {
            break;
        }
        if (end != OXPHP_CLAIM_WAIT_FREE) {
            oxphp_curl_wait_leave(self);
            oxphp_curl_guard_refuse(g, end, held, total > nkeys && held == keys[nkeys], budget_ns);
            return;
        }
        /* Other fibers ran meanwhile, and may have moved the handle between multi
         * handles. */
        nkeys = oxphp_curl_keys(g, execute_data, self, keys, &total);
    }
    zend_long activity = self->curl_wait.activity;
    oxphp_curl_wait_leave(self);

    /* A curl_multi_select() that waited while another one on the handle returned
     * on data returns that count without going into libcurl: its loop learns at
     * once what the holder's curl_multi_exec() did, rather than after waiting for
     * data on the transfers left, up to its timeout. It marks no other waiter, or
     * two loops would pass the turn back and forth, every select returning at once.
     * Other arguments, and a timeout out of the range ext/curl takes (multi.c,
     * 8.4.28 to 8.6.0), go to ext/curl as usual. */
    zval *timeout = ZEND_NUM_ARGS() == 2 ? ZEND_CALL_ARG(execute_data, 2) : NULL;
    double seconds = timeout == NULL                ? 0.0
                     : Z_TYPE_P(timeout) == IS_DOUBLE ? Z_DVAL_P(timeout)
                     : Z_TYPE_P(timeout) == IS_LONG   ? (double) Z_LVAL_P(timeout)
                                                      : -1.0;
    if (activity > 0 && g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_multi_select]
        && ZEND_NUM_ARGS() <= 2 && seconds >= 0.0 && seconds <= INT_MAX / 1000.0) {
        RETVAL_LONG(activity);
        return;
    }

    /* A handle this fiber already holds is in a call further out — this one runs
     * from a callback of it — and that call gives it back. */
    bool acquired[OXPHP_CURL_MAX_KEYS] = { false };
    for (size_t i = 0; i < nkeys; i++) {
        if (oxphp_claim_owner(keys[i]) == NULL) acquired[i] = oxphp_claim_acquire(keys[i], self);
    }
    /* Only on a handle this call takes: one held further out is inside libcurl. */
    for (size_t i = 0; i < nkeys; i++) {
        if (acquired[i] && oxphp_curl_deferred_run(keys[i])) {
            for (size_t j = 0; j < nkeys; j++) {
                if (acquired[j]) oxphp_claim_forget(keys[j]);
            }
            return;
        }
    }

    oxphp_curl_op outer = self->curl_op;
    self->curl_op = (oxphp_curl_op) {
        .frame = execute_data,
        .after_cancel = self->net_park_off,
        .select = g == &oxphp_curl_guards[OXPHP_CURL_GUARD_curl_multi_select],
    };

    g->orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);

    /* A drain kill oxphp_curl_park() answered as a failed wait, rather than
     * bailing through libcurl. A call that never waited, a curl_setopt() from
     * a callback of the transfer being drained say, is not one. */
    bool drained = self->drain_kill && self->curl_op.cancelled;

    /* A bailout skips this; recovering from one clears `curl_op`, and the end of
     * the request or task releases the claims. */
    self->curl_op = outer;
    for (size_t i = 0; i < nkeys; i++) {
        if (acquired[i]) oxphp_claim_forget(keys[i]);
    }
    oxphp_curl_track(g, execute_data, return_value, self);

    if (drained) {
        if (outer.frame == NULL) {
            /* Dropped, as the kill drops it at every other wait: a fatal raised
             * with it pending would report it as uncaught, by its __toString(). */
            oxphp_discard_pending_exception();
            oxphp_fiber_drain_bail(self);
        }
        /* A call further out is still inside libcurl: it fails its next wait, and
         * bails once it returns, whether it waits again or not. */
        self->curl_op.cancelled = true;
    }
}

#define X(fname, nkeys, easy_arg)                                                    \
    static ZEND_NAMED_FUNCTION(oxphp_curl_guard_##fname)                             \
    {                                                                                \
        oxphp_curl_guarded(&oxphp_curl_guards[OXPHP_CURL_GUARD_##fname],             \
                           INTERNAL_FUNCTION_PARAM_PASSTHRU);                        \
    }
OXPHP_CURL_GUARDS(X)
#undef X

static const zif_handler oxphp_curl_guard_handlers[OXPHP_CURL_GUARD_COUNT] = {
#define X(fname, nkeys, easy_arg) oxphp_curl_guard_##fname,
    OXPHP_CURL_GUARDS(X)
#undef X
};

/* ext/curl's curl_multi_getcontent() returns the CURLOPT_RETURNTRANSFER buffer
 * itself (RETURN_STR_COPY, multi.c 8.4.27 and 8.5.12), and a transfer still under
 * way appends to it in place (smart_str in curl_write(), interface.c), so a string
 * read mid-way grows under whoever holds it, or is left on memory the append
 * reallocated. A transfer suspended under the hook lets anything, another request
 * included, read it mid-way, so the caller gets a copy of its own while the
 * transfer may still write: a fiber is in a call on the handle, or
 * curl_multi_add_handle() put it in a multi handle and the end of its transfer has
 * not been seen. Not after, where the copy would double the memory the answer takes
 * for as long as the handle keeps its buffer: the next write to it comes from a
 * curl_exec() or curl_multi_add_handle(), which release it first
 * (_php_curl_cleanup_handle(), interface.c). Neither a curl_exec() outside any
 * fiber, which takes no claim, nor a transfer a server pushed, which no
 * curl_multi_add_handle() tracks, gets the copy. */
static zif_handler oxphp_curl_getcontent_orig = NULL;

static bool oxphp_curl_content_may_grow(zend_object *easy)
{
    if (oxphp_claim_owner(easy) != NULL) return true;
    const oxphp_curl_member *member = oxphp_curl_member_find(easy);
    return member != NULL && !member->done;
}

static ZEND_NAMED_FUNCTION(oxphp_curl_getcontent)
{
    oxphp_curl_getcontent_orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    if (Z_TYPE_P(return_value) == IS_STRING
        && oxphp_curl_content_may_grow(Z_OBJ_P(ZEND_CALL_ARG(execute_data, 1)))) {
        zend_string *live = Z_STR_P(return_value);
        ZVAL_STRINGL_FAST(return_value, ZSTR_VAL(live), ZSTR_LEN(live));
        zend_string_release(live);
    }
}

/* A CURLMSG_DONE message is the end of one transfer, which a loop reading each
 * answer as it ends sees while others in the handle still run. libcurl drops a
 * handle's unread message when the handle is taken out (multi.c, 8.23.0), so the
 * message is about the handle's present place in the multi handle. */
static zif_handler oxphp_curl_info_read_orig = NULL;

static ZEND_NAMED_FUNCTION(oxphp_curl_info_read)
{
    oxphp_curl_info_read_orig(INTERNAL_FUNCTION_PARAM_PASSTHRU);
    if (Z_TYPE_P(return_value) != IS_ARRAY) return;
    const zval *msg = zend_hash_str_find(Z_ARRVAL_P(return_value), "msg", sizeof("msg") - 1);
    const zval *easy = zend_hash_str_find(Z_ARRVAL_P(return_value), "handle", sizeof("handle") - 1);
    if (msg == NULL || Z_TYPE_P(msg) != IS_LONG || Z_LVAL_P(msg) != OXPHP_CURLMSG_DONE
        || easy == NULL || Z_TYPE_P(easy) != IS_OBJECT) {
        return;
    }
    oxphp_curl_member *member = oxphp_curl_member_find(Z_OBJ_P(easy));
    if (member != NULL) member->done = true;
}

/* Whether ext/curl is a shared extension that Zend loaded with RTLD_DEEPBIND,
 * which makes the libcurl it brings in bind poll() to libc's ahead of the
 * bridge's; the bridge checks only the global binding and cannot see that. The
 * condition is DL_LOAD's own (Zend/zend_portability.h, 8.4.27 and 8.5.12): glibc,
 * always on 8.4, on 8.5 when the SAPI that loaded PHP asked for it. */
static bool oxphp_curl_bound_deep(void)
{
#if defined(RTLD_DEEPBIND) && !defined(__SANITIZE_ADDRESS__) && !__has_feature(memory_sanitizer)
    const zend_module_entry *curl = zend_hash_str_find_ptr(&module_registry, "curl",
                                                           sizeof("curl") - 1);
    if (curl == NULL || curl->handle == NULL) return false;
# if PHP_VERSION_ID >= 80500 && defined(LM_ID_NEWLM)
    return zend_dl_use_deepbind;
# else
    return true;
# endif
#else
    return false;
#endif
}

/* Over the wrappers oxphp_curl_hooks_install() put on some of the same functions,
 * which MSHUTDOWN takes off after these. Without ext/curl there is nothing to
 * park and nothing is installed or said. Returns whether the category is in
 * effect. */
static bool oxphp_curl_category_install(void)
{
    if (!zend_hash_str_exists(CG(function_table), "curl_exec", sizeof("curl_exec") - 1)) {
        return false;
    }

    /* libphp's address is what tells the PHP CLI binary apart, as for "net". */
    int armed = oxphp_bridge_set_curl_park_fn(oxphp_curl_park,
                    (const void *) php_network_connect_socket_to_host);
    if (armed == -3) {
        /* The PHP CLI binary: not said, for the reason given for "net". */
        return false;
    }
    /* After the CLI binary is told apart: 8.4 on glibc loads every shared ext/curl
     * this way, and each php process would say it. */
    if (oxphp_curl_bound_deep()) {
        if (armed == 0) (void) oxphp_bridge_set_curl_park_fn(NULL, NULL);
        oxphp_log_server("oxphp: curl hooks unavailable (ext/curl is a shared extension loaded "
                         "with RTLD_DEEPBIND, so its libcurl does not call the poll() the bridge "
                         "library defines); cURL transfers stay blocking");
        return false;
    }
    if (armed == -2) {
        oxphp_log_server("oxphp: curl hooks unavailable (libcurl's poll() is not the one the bridge "
                         "library defines, so nothing can be intercepted); cURL transfers stay "
                    "blocking");
        return false;
    }
    if (armed == -4) {
        oxphp_log_server("oxphp: curl hooks unavailable (libcurl is not a shared library of its "
                         "own, so its waits cannot be told apart); cURL transfers stay blocking");
        return false;
    }
    if (armed != 0) {
        oxphp_log_server("oxphp: curl hooks unavailable (libcurl's waits can only be intercepted on "
                         "Linux); cURL transfers stay blocking");
        return false;
    }

    for (size_t i = 0; i < OXPHP_CURL_GUARD_COUNT; i++) {
        oxphp_hook_swap(oxphp_curl_guards[i].name, oxphp_curl_guards[i].name_len,
                        oxphp_curl_guard_handlers[i], &oxphp_curl_guards[i].orig);
    }
    oxphp_hook_swap("curl_multi_getcontent", sizeof("curl_multi_getcontent") - 1,
                    oxphp_curl_getcontent, &oxphp_curl_getcontent_orig);
    oxphp_hook_swap("curl_multi_info_read", sizeof("curl_multi_info_read") - 1,
                    oxphp_curl_info_read, &oxphp_curl_info_read_orig);
    return true;
}

static void oxphp_curl_category_restore(void)
{
    oxphp_bridge_set_curl_park_fn(NULL, NULL);
    for (size_t i = 0; i < OXPHP_CURL_GUARD_COUNT; i++) {
        oxphp_hook_restore(oxphp_curl_guards[i].name, oxphp_curl_guards[i].name_len,
                           oxphp_curl_guards[i].orig);
        oxphp_curl_guards[i].orig = NULL;
    }
    oxphp_hook_restore("curl_multi_getcontent", sizeof("curl_multi_getcontent") - 1,
                       oxphp_curl_getcontent_orig);
    oxphp_curl_getcontent_orig = NULL;
    oxphp_hook_restore("curl_multi_info_read", sizeof("curl_multi_info_read") - 1,
                       oxphp_curl_info_read_orig);
    oxphp_curl_info_read_orig = NULL;
}

/* Publishing the set is what makes an enabled RUNTIME_HOOKS confirmable at all:
 * a misspelled variable name, RUNTIME_HOOKS=0 and a correctly enabled build
 * otherwise serve byte-identical responses and log nothing. The flags are
 * raised inside the branches that do the swapping rather than recomputed from
 * oxphp_hook_categories[], so a category cannot be reported without the branch
 * that installs it having run. What each flag records is that branch and not
 * the individual swaps within it: oxphp_hook_swap() returns whether it found
 * its target and these calls ignore that, because sleep, usleep and
 * stream_select are ext/standard functions registered long before any shared
 * extension's MINIT, and a miss would mean the engine came up without its own
 * builtins.
 *
 * "Installed" is the claim, and it is narrower than "in effect". Where there are
 * no fibers every hook delegates to the handler it replaced, so a traditional-mode
 * or CLI process reports the same set as a worker-mode one while behaving
 * natively, but for curl_multi_getcontent() where the curl category is installed,
 * which copies what a transfer in a multi handle has written while it may still
 * write. Within the streams category it is narrower still: the socket-read part
 * can be dropped on its own (the line logged below is the only signal for that,
 * and it reaches the server's log as a warn, which LOG_LEVEL=error hides, and
 * stderr under the CLI SAPIs) while stream_select()
 * and the database entry points stay hooked, and the category is reported either
 * way. */
static void oxphp_runtime_hooks_install(void)
{
    bool sleep_installed = false;
    bool streams_installed = false;
    bool net_installed = false;
    bool curl_installed = false;

    oxphp_hooks_report_unknown_categories();

    if (oxphp_hooks_category_enabled("sleep")) {
        oxphp_hook_swap("sleep", sizeof("sleep") - 1,
                        oxphp_hooked_sleep, &oxphp_orig_sleep);
        oxphp_hook_swap("usleep", sizeof("usleep") - 1,
                        oxphp_hooked_usleep, &oxphp_orig_usleep);
        sleep_installed = true;
    }
    bool net_wanted = oxphp_hooks_category_enabled("net");
    if (net_wanted && !oxphp_hooks_category_enabled("streams")) {
        /* The waits "net" parks are only safe on streams that are claimed and whose
         * close is watched, and both are what "streams" installs: its client-level
         * claims on PDO, mysqli and phpredis are what keep two fibers' commands out
         * of one connection. Parking without them would be the unsafe half of the
         * pair, so the category stays off, loudly, rather than quietly turning
         * "streams" on. */
        oxphp_log_server("oxphp: RUNTIME_HOOKS lists net without streams; net parks waits on "
                         "connections and is only safe together with the claims streams installs, "
                         "so it stays off");
        net_wanted = false;
    }
    if (oxphp_hooks_category_enabled("streams")) {
        bool net_armed = false;
        if (net_wanted) {
            /* libphp's address anchors which shared object poll() callers are
             * recognised by; any function it exports will do. */
            int armed = oxphp_bridge_set_net_park_fn(oxphp_net_park,
                            (const void *) php_network_connect_socket_to_host);
            net_armed = armed == 0;
            if (armed == -3) {
                /* The PHP CLI binary: the engine is inside the executable, so there is
                 * no libphp to intercept and nothing for the category to do. Said
                 * nowhere — this runs in every php process an image starts, composer
                 * and artisan included, and a line on stderr from each would be a
                 * fault report about something that is not one. */
            } else if (armed == -2) {
                oxphp_log_server("oxphp: net hooks unavailable (libphp's poll() is not the one the "
                                 "bridge library defines, so nothing can be intercepted); connects "
                            "and TLS waits stay blocking");
            } else if (!net_armed) {
                oxphp_log_server("oxphp: net hooks unavailable (libphp could not be told apart "
                                 "from the server's own code); connects and TLS waits stay "
                            "blocking");
            }
        }
        if (!oxphp_hook_socket_ops(net_armed)) {
            /* MINIT has no request context, and this is the only signal that
             * part of the category was dropped, so it goes to the server log
             * rather than wherever error output happens to be pointed. The
             * stream_select() hook needs no writable page and stays installed. */
            oxphp_log_server("oxphp: socket stream hooks unavailable (the stream ops table "
                             "could not be made writable); socket reads stay blocking");
            if (net_armed) {
                /* No claim and no close watch, so nothing may park below them. */
                oxphp_bridge_set_net_park_fn(NULL, NULL);
                net_armed = false;
                oxphp_log_server("oxphp: net hooks unavailable without the socket stream hooks; "
                                 "connects and TLS waits stay blocking");
            }
        }
        oxphp_net_installed = net_armed;
        net_installed = net_armed;
        oxphp_hook_swap("stream_select", sizeof("stream_select") - 1,
                        oxphp_hooked_stream_select, &oxphp_orig_stream_select);
        /* Part of the same category: a suspended socket read is only safe while
         * the connection belongs to one fiber, and for the database clients that
         * has to be established above the stream — see the claim section. */
        oxphp_hook_db_entries();
        /* Only here: the report compares against the snapshot oxphp_hook_db_entries()
         * just took, and means nothing without it. */
        oxphp_orig_post_startup_cb = zend_post_startup_cb;
        zend_post_startup_cb = oxphp_hooks_post_startup;
        streams_installed = true;
    }
    if (oxphp_hooks_category_enabled("curl")) {
        curl_installed = oxphp_curl_category_install();
    }

    /* Category order here is the order oxphp_hook_categories[] declares, so the
     * published value is a canonical set: "all", "1" and "streams, sleep" are
     * one state and come out as one string.
     *
     * The buffer is the longest value this can produce, spelled out, and the
     * asserts are what keep it that way. Truncation here would not degrade
     * gracefully: a set cut to ["sleep","streams","datab"] is exactly the
     * cannot-trust-the-field state this reporting exists to end, and unlike the
     * setter's general contract the content here is known at compile time. The
     * vocabulary does grow between releases — that is why the grammar forgives
     * names it does not recognise — so that growth has to break a build rather
     * than a field. */
    char installed[sizeof("sleep,streams,net,curl")];
    _Static_assert(sizeof(oxphp_hook_categories) / sizeof(oxphp_hook_categories[0]) == 4,
                   "a hook category was added: give it a flag and a branch above, "
                   "and add its name to the size literal of installed[]");
    _Static_assert(sizeof(installed) <= OXPHP_BRIDGE_RUNTIME_HOOKS_MAX,
                   "installed[] outgrew the bridge's published slot, which would "
                   "move the silent truncation there instead of removing it");
    const bool flags[] = { sleep_installed, streams_installed, net_installed, curl_installed };
    _Static_assert(sizeof(flags) / sizeof(flags[0])
                       == sizeof(oxphp_hook_categories) / sizeof(oxphp_hook_categories[0]),
                   "one flag per category, in the order oxphp_hook_categories[] declares");
    size_t len = 0;
    installed[0] = '\0';
    for (size_t i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
        if (!flags[i]) continue;
        len += (size_t) snprintf(installed + len, sizeof(installed) - len, "%s%s",
                                 len > 0 ? "," : "", oxphp_hook_categories[i]);
    }
    oxphp_bridge_set_runtime_hooks(installed);
}

/* The published set is deliberately left standing. Nothing can read it after
 * this point — MSHUTDOWN runs once the worker threads are joined and once the
 * server has dropped the Tokio runtime that serves /config — and leaving the
 * bridge's slot written exactly once, before any thread existed, is what makes
 * every read of it race-free without synchronisation. Clearing it here would
 * trade that for a second write whose safety rests on a teardown order set in
 * another file. */
static void oxphp_runtime_hooks_restore(void)
{
    oxphp_hook_restore("sleep", sizeof("sleep") - 1, oxphp_orig_sleep);
    oxphp_hook_restore("usleep", sizeof("usleep") - 1, oxphp_orig_usleep);
    oxphp_orig_sleep = NULL;
    oxphp_orig_usleep = NULL;
    oxphp_hook_restore("stream_select", sizeof("stream_select") - 1,
                       oxphp_orig_stream_select);
    oxphp_orig_stream_select = NULL;
    oxphp_restore_db_entries();
    oxphp_bridge_set_net_park_fn(NULL, NULL);
    oxphp_net_installed = false;
    oxphp_restore_socket_ops();
    oxphp_curl_category_restore();
}

/* ─── Worker Mode: soft reset between requests ─────────────── */

/* Discard any output a background async task left in the shared PHP output
 * buffer, freeing the backing allocation, and, under output_buffering, restart
 * the default buffer.
 * Called by the async driver only when the worker is idle (no fiber running),
 * so nothing is mid-write. DISCARDS (does not flush) — the bytes have no
 * client. Returns the bytes discarded from the active buffer (the metric
 * undercounts nested ob_start leftovers; discard_all still frees them). */
static uint64_t oxphp_async_sched_drain_output(void) {
    int lvl = php_output_get_level();
    if (lvl <= 0) {
        return 0;
    }

    zval zlen;
    uint64_t used = 0;
    if (php_output_get_length(&zlen) == SUCCESS && Z_TYPE(zlen) == IS_LONG
        && Z_LVAL(zlen) > 0) {
        used = (uint64_t) Z_LVAL(zlen);
    }

    if (lvl > 1 || used > 0) {
        php_output_discard_all(); /* pop+free all buffers, no flush */
        /* Discarding calls the callbacks of the buffers, outside every task, so a
         * umask() from one belongs to none. */
        oxphp_umask_end();
        if (PG(output_buffering)) {
            /* restore the default buffer exactly as php_request_startup does */
            php_output_start_user(
                NULL,
                PG(output_buffering) > 1 ? PG(output_buffering) : 0,
                PHP_OUTPUT_HANDLER_STDFLAGS);
        }
        return used;
    }
    return 0;
}

/* Whether an entry's handler reads the startup stage as "this is the floor"
 * instead of "refresh whatever you cached".
 *
 * phar.readonly and phar.require_hash are the whole list, in 8.4 and in 8.5.
 * Their handler keeps the value it is given at startup as the floor and from
 * then on refuses every change that would relax the directive below it — which
 * is how a php.ini that forbids writing phars stays in force whatever a script
 * asks for. A bootstrap value announced at that stage would become the floor,
 * so an application that tightens the directive at boot over a php.ini which
 * allows writing would leave every request on that worker unable to relax it
 * again, and silently: ini_set() returns false and nothing is logged. Under
 * every other SAPI the floor is the php.ini value and a bootstrap change is an
 * ordinary runtime one.
 *
 * Skipping the announcement costs these two nothing: both are booleans whose
 * handler copies the parsed value out and keeps no pointer into the string it
 * was handed, so the copy that replaces it needs no handler run at all.
 *
 * SYNC: php-src/ext/phar/phar.c phar_ini_modify_handler() */
static bool oxphp_ini_handler_reads_startup_as_floor(const zend_ini_entry *entry) {
    return zend_string_equals_literal(entry->name, "phar.readonly")
        || zend_string_equals_literal(entry->name, "phar.require_hash");
}

/* Move an entry's value off the request heap, so that it can be the value the
 * entry keeps for the life of the worker.
 *
 * The engine allocates an altered ini value persistently or not by whether the
 * alteration happens inside a request (zend_alter_ini_entry_chars: persistent =
 * !IN_REQUEST), because a request-stage value is expected to be given back at
 * request shutdown and never to outlive the heap it came from. A boot script's
 * ini_set() is a request-stage alteration by that rule — the worker is inside its
 * one php_request_startup — but the baseline it becomes has to survive the
 * request heap: the worker's own shutdown frees that heap, and the entries are
 * read once more after it, when the thread's ini table is destroyed at process
 * exit. Left as they were, that read is of freed memory.
 *
 * The handler is re-run against the copy before the original is released,
 * because the string handlers (OnUpdateString and its family) keep the buffer
 * pointer itself in a global — released first, that global would name freed
 * memory, and the value the copy carries is identical either way. At the startup
 * stage, which is the stage the engine itself uses when it re-runs handlers to
 * refresh a new thread's cached values (zend_ini_refresh_caches): it asks each
 * handler for its cached state and nothing else, where the runtime stage would
 * also re-arm the execution timer around a worker that has no request yet. The
 * handlers that read that stage as something other than a refresh are the
 * exception, and are left out of it. So is assert.callback's: it holds a
 * reference to the string of its own, and run again it would let go of the
 * callback the boot put over the value with assert_options(). And open_basedir's:
 * the path in force is not the value (see oxphp_open_basedir_own()).
 *
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/standard/assert.c OnChangeCallback() */
static void oxphp_ini_persist_value(zend_ini_entry *entry) {
    zend_string *value = entry->value;

    if (!value || (GC_FLAGS(value) & (IS_STR_PERSISTENT | IS_STR_PERMANENT))) {
        return; /* already outlives the request that installed it */
    }

    zend_string *persistent = zend_string_init(ZSTR_VAL(value), ZSTR_LEN(value), 1);
    /* Only this thread ever counts its references, which a debug build requires
     * to be said of a persistent string: ini_get_all() takes one, and the check
     * on that aborts without the mark.
     * SYNC: php-src/Zend/zend_types.h ZEND_RC_MOD_CHECK() */
    GC_MAKE_PERSISTENT_LOCAL(persistent);

    /* A handler can refuse the copy, and then its global still names the
     * original: most session.* handlers — session.name's and save_path's among
     * them — refuse at any stage but deactivation once headers have gone out,
     * as output from the boot can have sent them.
     * The original is then left on the request heap, which the worker frees as
     * it ends. So is it after a bailout out of the handler, which leaves the
     * global wherever the handler had got to. */
    volatile bool taken = true;
    if (entry->on_modify && !oxphp_ini_handler_reads_startup_as_floor(entry)
            && !zend_string_equals_literal(entry->name, "assert.callback")
            && !zend_string_equals_literal(entry->name, "open_basedir")) {
        taken = false;
        zend_try {
            taken = entry->on_modify(entry, persistent, entry->mh_arg1, entry->mh_arg2,
                                     entry->mh_arg3, ZEND_INI_STAGE_STARTUP) == SUCCESS;
        } zend_end_try();
    }

    /* PHP a handler runs — the destructor of something it lets go of — can set
     * the directive again. That change stands, as one made after the baseline,
     * and goes back to the copy rather than to the original, which stays on the
     * request heap as above. */
    if (entry->modified) {
        entry->orig_value = persistent;
        return;
    }
    /* A handler may put a value of its own in place, which the engine leaves
     * standing from 8.5: PHP 8.5's memory_limit handler does, clamped to
     * max_memory_limit.
     * SYNC: php-src 8.5.14 / 8.6.1 Zend/zend_ini.c zend_alter_ini_entry_ex() */
    if (entry->value == value) {
        entry->value = persistent;
    } else {
        zend_string_release(persistent);
    }
    if (taken) {
        zend_string_release(value);
    }
}

/* Let an entry keep the value it is holding: drop what it would otherwise be
 * restored to, stop counting it as modified, and give the value itself a life
 * longer than the request that installed it.
 *
 * The release is conditional because of one of the three ways an entry enters
 * the modified set. zend_alter_ini_entry_ex(), which ini_set() and
 * set_time_limit() go through, and error_reporting(), which writes the entry
 * itself, both move the live value into the saved slot and install a new one —
 * so the saved value holds the reference that was the live value's, and
 * dropping the slot means releasing it. `@` (ZEND_BEGIN_SILENCE) does neither:
 * it marks the entry modified and points the saved slot at the live value
 * without a new reference and without a new value, so there the two are the
 * same string and releasing it would free what the entry is still using. Hence
 * the comparison. The engine's own restore guards the mirror of this — it
 * releases the live value unless it is the saved one, and moves the saved one
 * back.
 *
 * Leaves the entry in the modified set: whether the set is emptied wholesale or
 * this one entry is taken out of it belongs to the caller.
 *
 * SYNC: php-src/Zend/zend_ini.c zend_restore_ini_entry_cb() */
static void oxphp_ini_adopt_value(zend_ini_entry *entry) {
    if (entry->orig_value && entry->orig_value != entry->value) {
        zend_string_release(entry->orig_value);
    }
    entry->orig_value = NULL;
    entry->orig_modifiable = 0;
    entry->modified = 0;
    oxphp_ini_persist_value(entry);
    oxphp_ini_note_value(entry);
}

/* Make whatever the worker's boot script configured the baseline that requests
 * are rolled back to.
 *
 * The engine keeps every ini directive that has been altered since startup in
 * one thread-wide set, each entry holding the value it had before the first
 * alteration, and unwinds that set at request shutdown. A worker has one request
 * startup for its whole life, so the boot script's ini_set()s sit in that set
 * next to the ones each request makes, and an unwind between requests would
 * discard the application's own configuration along with the request's.
 *
 * Called once, after boot has returned and before the first request: every entry
 * in the set gives up its pre-boot value and stops counting as modified, which
 * leaves the boot values in place as the values the entries started with. From
 * there the unwind between requests restores exactly what a request changed and
 * nothing the boot script did.
 *
 * Quietly: adopting a value re-runs its handler, which can diagnose it again
 * (see oxphp_fiber_put_back_ini_when_idle()), and the boot is over by now.
 *
 * SYNC: php-src/Zend/zend_ini.c zend_ini_deactivate() */
static void oxphp_ini_take_baseline(void) {
    oxphp_open_basedir_own();
    oxphp_ini_take_set_quietly(oxphp_ini_adopt_value);
    oxphp_session_own_default_mod();
}

/* Keep opcache.enable where the request left it, because putting it back would
 * make it a lie.
 *
 * Turning OPcache off is the only thing a request can do to it: the handler
 * refuses to switch it on again mid-request, and when it switches it off it
 * clears both the directive's flag and the accelerator's own live one. Every
 * other SAPI raises the live one back in OPcache's request startup — which a
 * worker runs once, when it boots. So on a worker the accelerator stays down
 * for the rest of that worker's life whatever happens to the directive
 * afterwards, and restoring the directive alone would leave ini_get() and
 * opcache_get_status() reporting a cache that is enabled while every file is
 * being compiled from source. An application that asks in order to decide
 * something would be told the opposite of what is happening. Left where the
 * request put it, the two agree again.
 *
 * Re-running the accelerator's request startup instead was considered and left
 * alone: it also re-enters the preload and JIT activation, drops the cwd string
 * a previous request left behind, and warns about a usage count no request in
 * this model ever released — a lot of machinery to revive a cache that the one
 * request which disabled it did not want.
 *
 * The value is read rather than assumed, because being in the set does not mean
 * the alteration took. An entry is added to it and marked modified before its
 * handler is called, and the handler refusing does not undo either — so a
 * request that tried to switch OPcache back on, which is exactly what the
 * handler refuses, leaves the entry in the set holding the value it already
 * had. Only a value that reads as off is a switch-off, and only that one is
 * kept; the refused attempt is left for the ordinary unwind, where restoring a
 * value to itself is what it is.
 *
 * SYNC: php-src/Zend/zend_ini.c zend_alter_ini_entry_ex() /
 *       php-src/ext/opcache/zend_accelerator_module.c OnEnable() /
 *       php-src/ext/opcache/ZendAccelerator.c ZEND_RINIT_FUNCTION(zend_accelerator) */
static void oxphp_ini_keep_opcache_disabled(void) {
    if (!EG(modified_ini_directives)) {
        return;
    }

    zend_ini_entry *entry = zend_hash_str_find_ptr(
        EG(modified_ini_directives), "opcache.enable", sizeof("opcache.enable") - 1);
    if (!entry || !entry->modified || !entry->value
        || zend_ini_parse_bool(entry->value)) {
        return;
    }

    /* Once per worker: the second request to turn OPcache off changes nothing,
     * and an application that does it on every request would otherwise fill the
     * log with it. Worth saying at all because the cost is invisible from
     * outside — one worker in the pool answering slower than its neighbours,
     * with nothing anywhere to say why. */
    static __thread bool said = false;
    if (!said) {
        said = true;
        oxphp_log_server("oxphp: opcache.enable was turned off by a request; this worker "
                         "compiles every file from source for the rest of its life, because "
                         "only OPcache's own request startup switches it back on and a "
                         "worker runs that once, at boot");
    }

    oxphp_ini_adopt_value(entry);

    /* Out of the set, so the unwind that follows leaves it alone. Keyed by the
     * entry's own name, which is the key it was added under. The set owns
     * neither its keys nor its values and carries no destructor, so this drops
     * the bucket and nothing else. */
    zend_hash_del(EG(modified_ini_directives), entry->name);
}

/* Let go of what the requests before and the PHP the worker ran since left on the
 * thread, with nothing in flight. Ahead of the wait for the next request rather
 * than in the reset after it, because letting go of it runs PHP, and the wait
 * sets that request's response up: see oxphp_fiber_release_between_requests().
 * True when putting the ini back bailed out, which retires the worker. */
static bool oxphp_release_before_wait(const oxphp_fiber_scheduler *sched) {
    oxphp_session_release_orphan();

    /* Undo the ini directives changed since the last request put its own back.
     * ini_set(), set_time_limit(), error_reporting() and `@` all write into one
     * thread-wide set that the engine unwinds at request shutdown, which a
     * worker runs once. What the boot script set is not in that set any more;
     * oxphp_ini_take_baseline() took it out before the first request.
     *
     * Ahead of the releases below, since putting a directive back can run PHP —
     * putting assert.callback back lets go of the callback it held, and of what
     * that held — which can leave behind what they release. One directive is
     * taken out of the set first rather than restored, for a reason given where
     * that is done. */
    oxphp_ini_keep_opcache_disabled();
    bool bailed = oxphp_fiber_put_back_ini_when_idle();

    oxphp_fiber_release_between_requests(sched);

    /* A umask() from that PHP, or from what the worker ran since its last
     * request, belongs to no request, and the wait can last for good. */
    oxphp_umask_end();
    return bailed;
}

/**
 * Reset per-request PHP state without destroying the PHP heap.
 * Called between worker mode requests to prevent response bleed. Runs with the
 * next request's response set up; see oxphp_release_before_wait().
 */
static void oxphp_soft_reset(void) {
    /* memory_limit is the one directive that restore cannot finish on its own.
     * Lowering the allocator's ceiling is refused outright while more than the
     * restored value is mapped, and at the deactivate stage that refusal is
     * swallowed on purpose: the engine repeats the call itself once the
     * request's memory is gone, at the end of php_request_shutdown, which a
     * worker does not run per request. Repeated here for the same reason, so
     * that the ceiling follows the value the request gave back as soon as the
     * worker's own footprint leaves room for it. Idempotent, and O(1) in the
     * ordinary case where the limit is already above what is mapped.
     *
     * The two can still disagree in between — ini_get() names the restored
     * value while the allocator is still enforcing the raised one — for a
     * worker left holding what the request that raised the limit allocated.
     * SYNC: php-src/main/main.c php_request_shutdown() step 15 */
    zend_set_memory_limit(PG(memory_limit));

    /* 1. Output: discard all buffers, re-activate clean.
     * Skip end_all if no output buffers exist (avoids iterating empty stack). */
    if (php_output_get_level() > 0) {
        php_output_end_all();
    }
    php_output_deactivate();
    php_output_activate();
    /* php_output_activate() has just cleared the output cells this resets, but
     * not the strtok() string or the headers of the last fetch. */
    oxphp_reset_request_cells();
    /* And what the URL rewriter appends, which the end of the last request
     * empties but cannot free while a rewriter's handler is still on the stack
     * (see oxphp_url_rewriter_release()). Only now, with no handler left to
     * read it. */
    oxphp_url_rewriter_reset();

    /* 2. SAPI headers: clear list, reset status to 200.
     * Through sapi_header_op rather than zend_llist_clean, because the server
     * keeps a list of its own — the one the response is built from — and only
     * the engine's delete-all reaches both. Anything sent between the response
     * buffers being cleared and this point, such as the header flush that the
     * output teardown above can trigger, would otherwise stay in the server's
     * list and go out on top of the headers this request sets.
     * headers_sent is cleared first: sapi_header_op refuses to touch headers
     * while it is set, warning that they have already gone out. */
    SG(headers_sent) = 0;
    sapi_header_op(SAPI_HEADER_DELETE_ALL, NULL);
    /* sapi_send_headers() allocates this and hands it over to the request; only
     * sapi_deactivate_destroy() gives it back, and that runs once per worker
     * rather than once per request. Released here for the same reason the list
     * above is: what the engine hands a request is this reset's to return. */
    if (SG(sapi_headers).mimetype) {
        efree(SG(sapi_headers).mimetype);
        SG(sapi_headers).mimetype = NULL;
    }
    SG(sapi_headers).http_response_code = 200;
    SG(sapi_headers).send_default_content_type = 1;

    /* 3. SAPI request state: allow cookie refresh.
     * This replaces the heavyweight sapi_activate() — we only reset
     * the fields needed for superglobal repopulation. The post state is reset by
     * the request itself, inside its fiber, together with the body read that
     * depends on it. */
    SG(request_info).current_user = NULL;
#if PHP_VERSION_ID < 80600
    /* PHP 8.6 made current_user a zend_string and dropped the length. */
    SG(request_info).current_user_length = 0;
#endif
    /* Cookie data for PARSE_COOKIE callback. server_context was set by
     * set_request_data() in worker_wait_callback. */
    if (SG(server_context)) {
        SG(request_info).cookie_data = sapi_module.read_cookies();
    }

    /* 4. Clear error state */
    oxphp_error_state_clear();

#ifndef ZEND_MAX_EXECUTION_TIMERS
    /* 5. Reset execution timer (max_execution_time) to prevent timeout across
     * requests. After the ini rollback above, which restores the directive this
     * arms the timer with: OnUpdateTimeout disarms at the deactivate stage and
     * deliberately does not arm again, so that a restored value is not counting
     * down while the process sits idle. This is the call that arms it, with the
     * value the rollback put back.
     *
     * Only where the timer is not the thread's own. Where it is, every request
     * gets a deadline of its own as the scheduler starts it, on either path —
     * see oxphp_scheduler_own_execution_timer(). */
    zend_set_timeout(EG(timeout_seconds), /* reset_signals */ 0);
#endif

    /* Note: the request's own input — its SAPI post state, its body and its
     * superglobals — is NOT built here. That runs inside the request's fiber,
     * because reading the body calls the application's error handler; see the
     * three oxphp_reset_request_* functions in oxphp_fiber.h. This function is
     * only the thread-wide state a worker has to put back before the next
     * request can use it at all.
     *
     * Note: bridge TLS reset (request_id, request_time, deadline, etc.) is handled
     * by worker_wait_callback BEFORE populating new request data, not here.
     * This ensures the soft reset only touches PHP-level state. */
}

/* Shared loop body for Worker::serve() and oxphp_worker(). Caller has
 * already parsed (fci, fcc) and verified worker mode. */
static void oxphp_serve_loop(zend_fcall_info *fci, zend_fcall_info_cache *fcc);

/* {{{ oxphp_worker(callable $handler): bool
 * Enter worker mode loop with fiber-based request multiplexing.
 *
 * Every request runs inside a fiber. When none are suspended, the serve loop
 * takes a fast path that skips the event loop and hands the request straight to
 * a fiber — reusing one whose C stack is already mapped, so the cost is a
 * context switch rather than an mmap (see oxphp_scheduler_start_fiber).
 *
 * When a handler calls oxphp_async_await() or oxphp_sleep(), it suspends its
 * fiber, and the event loop picks up new requests or resumes ready fibers.
 *
 * Returns true once the serve loop has exited — for any of the exits listed
 * on oxphp_worker() in oxphp.stub.php, not only on shutdown — and false (with
 * E_WARNING) outside worker mode. Throws InvalidServeContextException when
 * re-entered on the same thread; a bailout out of the loop clears the
 * re-entry flag and propagates. */
PHP_FUNCTION(oxphp_worker)
{
    zend_fcall_info fci;
    zend_fcall_info_cache fcc;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_FUNC(fci, fcc)
    ZEND_PARSE_PARAMETERS_END();

    if (!oxphp_bridge_is_worker_mode()) {
        php_error_docref(NULL, E_WARNING, "oxphp_worker() only available in worker mode");
        RETURN_FALSE;
    }

    /* Mirror Worker::serve()'s re-entry guard so nested calls from either
     * entry point share the same per-thread flag. */
    if (oxphp_serve_in_progress) {
        zend_throw_exception(
            oxphp_invalid_serve_ctx_exc_ce,
            "oxphp_worker() is already running on this thread "
            "(nested calls are not supported)",
            0
        );
        RETURN_THROWS();
    }

    oxphp_serve_in_progress = true;
    zend_try {
        oxphp_serve_loop(&fci, &fcc);
    } zend_catch {
        oxphp_serve_in_progress = false;
        oxphp_serve_loop_left = true;
        zend_bailout();
    } zend_end_try();
    oxphp_serve_in_progress = false;
    RETURN_TRUE;
}
/* }}} */

static void oxphp_serve_loop(zend_fcall_info *fci, zend_fcall_info_cache *fcc)
{
    oxphp_ctx_t *ctx = oxphp_bridge_get_ctx();

    /* Here and not at the loop's first wait for a request: a loop kept busy
     * from its first tick, or left after it, never reaches that wait. */
    oxphp_bridge_serve_loop_entered();
    /* The reason an earlier loop on this thread left with is not this one's. */
    ctx->exit_reason = 0;
    oxphp_serve_loop_left = false;
    oxphp_serve_loop_retire_for = 0;

    /* Worker mode keeps $_ENV for the life of the worker so that values a .env
     * loader wrote at boot survive — it does that by disarming the _ENV
     * auto-global after each reset. With auto_globals_jit=0 the engine fires
     * that callback from zend_activate_auto_globals() itself, before anything
     * here can intervene, and the guarantee is silently gone. Say so once per
     * worker rather than letting the application discover it as vanished
     * configuration. */
    if (!PG(auto_globals_jit)) {
        oxphp_log_server("oxphp: auto_globals_jit=0 — worker mode cannot keep $_ENV across "
                         "requests; values written there at bootstrap (.env loaders) are "
                         "replaced by the process environment on every request");
    }

    /* Boot has returned — everything it configured through ini_set() becomes the
     * baseline oxphp_release_before_wait() rolls back to. Both entry points reach
     * the loop through here, so this is the one place that is past the whole boot
     * script and ahead of every request. */
    oxphp_ini_take_baseline();

    /* Prevent handler closure from being GC'd during worker lifetime */
    zend_fcc_addref(fcc);

    /* Initialize the fiber scheduler */
    oxphp_fiber_scheduler sched;
    oxphp_scheduler_init(&sched);
    sched.shared_fci = fci;
    sched.shared_fcc = fcc;

    /* After the baseline, so that a limit the boot script set is the one every
     * request starts with. */
    oxphp_scheduler_own_execution_timer(&sched);

    /* And what the boot script set with putenv(), or found set by another
     * worker's, is what every request's putenv() is put back to. */
#ifdef HAVE_PUTENV
    oxphp_putenv_hold_bootstraps(false);
#endif
    oxphp_scheduler_own_putenv(&sched);

    /* And what it registered to run at its end, or on its ticks, stays its own. */
    oxphp_scheduler_own_registrations(&sched);

    /* And the directory the boot left the thread in is where every request
     * starts, as the script's own directory is under PHP-FPM; and a file mode
     * mask the boot set is the one every request's is put back to. */
    oxphp_cwd_own();
    oxphp_umask_own();
    /* And the locale, the mbstring settings and the time zone it set are what
     * every request starts under and puts back. */
    oxphp_regional_floor_take();

    #define WORKER_GC_INTERVAL 100
    #define WORKER_MAX_CONSECUTIVE_ERRORS 3
    /* How long a worker that retires with requests in flight lets them run before
     * the rest are ended. Short, because the worker keeps its place in the pool
     * meanwhile and takes no request: what no other worker takes waits in the
     * queue, and its QUEUE_WAIT_TIMEOUT_MS budget, 1000 ms by default, has to
     * cover this and the replacement's bootstrap after it. */
    #define OXPHP_RETIRE_GRACE_NS (250ULL * 1000 * 1000)
    /* How much the heap may grow, over the windows between two moments with no
     * request in flight in which a request was ended by a bailout, before the
     * worker is taken to hold what those requests left behind. Below what a sort
     * of a large array that was ended part-way leaves.
     *
     * What is measured is the heap, not what was left, so whatever else grew it
     * in the same window counts. A cache the application filled looks the same,
     * so a window whose requests were all ended in plain PHP code, where the
     * recovery gives back nearly everything, counts for no more than half: one
     * never retires a worker. The first window a worker is busy for
     * is therefore not judged: the application builds its state on demand in the
     * first requests, a few MiB of it is ordinary, and a replacement worker that
     * met the same trouble as the one before it would be retired for that every
     * time. What is left behind in that window stays, once per worker. */
    #define OXPHP_BAILOUT_LEAK_RETIRE_BYTES ((int64_t)4 * 1024 * 1024)

    /* The heap, and the heap the fibers this thread created hold, the last time
     * no request was in flight. A flag an earlier loop on this thread left —
     * its fibers are woken to be ended as it exits, and that goes through
     * internal frames too — is not this loop's to act on.
     *
     * The warm-up window ends at the first such moment after a request was
     * taken. The count is the thread's, and is reset only when worker mode is
     * set up for it, so what it was when this loop began is what to compare
     * with. */
    (void)oxphp_fiber_take_recovery();
    (void)oxphp_curl_take_bailout();
    uint64_t quiet_heap = zend_memory_usage(0);
    uint64_t quiet_pool = oxphp_fiber_pool_heap_bytes();
    uint64_t served_at_start = ctx->requests_done;
    bool warmed_up = false;
    /* What the heap has grown by over the judged windows together, and what it was
     * after the last one. The collection at the end of a judged window takes the
     * garbage of every window since the last, so the heap after it compares with the
     * heap after that one, and not with the start of its own window: there the garbage
     * of ordinary requests would hide what was left behind. But the windows between
     * have growth of their own, such as a cache. So the smaller of the two is
     * counted: the growth since the last collection, or the window's before it. */
    int64_t left_behind = 0;
    int64_t collected_heap = 0;
    bool shut_down = false;
    /* Until when the requests in flight of a retiring worker may run. */
    uint64_t retire_until_ns = 0;

    zend_try {
        while (1) {
            /* Publish the fiber census from the loop, which keeps turning whatever
             * happens to the requests, rather than from the end of a request, which
             * is the event a jammed worker stops producing. Both branches below are
             * reached through here, so the blocking branch — which by its own
             * condition carries no fibers — publishes the zero that says this worker
             * is idle instead of leaving its last event-loop reading standing. */
            oxphp_bridge_report_request_fibers(sched.fiber_count);

            if (sched.fiber_count == 0 && !oxphp_bridge_has_deferred_drains()) {
                /* ── No active fibers and no deferred promise drains: block-wait
                 * for the next request. When deferred drains remain, fall through
                 * to the event-loop branch instead — its tick both accepts new
                 * requests and polls the drains, so a fire-and-forget promise left
                 * by the last request is reclaimed without waiting for the next
                 * one to arrive. ──────────────────────────────────────────── */

                /* A bailout putting the ini back retires the worker with the
                 * directives part-way back: no request is to start under them. */
                if (oxphp_release_before_wait(&sched)) {
                    break;
                }
                int wait_rc = oxphp_bridge_worker_wait();
                if (wait_rc < 0) {
                    ctx->exit_reason = 0;
                    shut_down = true;
                    break;
                }
                if (wait_rc > 0) {
                    /* Woken with no request, by a plugin that has work for
                     * this thread while nothing is in flight on it — a
                     * Shared\Pool's idle-timeout eviction. Back to the wait
                     * afterwards, past the checks below, which are a request's.
                     * What its userland kept on the heap or let go of is no
                     * request's growth, and this is a moment with nothing in
                     * flight, so the heap is measured again from here, as at
                     * the end of the checks. WORKER_MAX_MEMORY_MIB is compared
                     * when the next request ends.
                     *
                     * Not while the server drains, for the reason the checks
                     * below do not retire a worker then: the pool's monitor
                     * boots a replacement for a worker that exits until the
                     * shutdown itself begins, which is after the drain, and a
                     * fatal error in what the event runs retires the worker.
                     * The wake is taken and nothing is run; what the event had
                     * to do stays until the worker exits. For the same reason
                     * an exit the wait itself scheduled for an OPcache restart
                     * (2), decided just before the drain began, is taken back;
                     * the wait returns 2 only when no exit was scheduled
                     * before it. */
                    if (oxphp_bridge_is_draining()) {
                        if (wait_rc == 2) {
                            ctx->exit_scheduled = false;
                            char msg[160];
                            snprintf(msg, sizeof(msg),
                                     "oxphp: worker %d stays: the server began to drain "
                                     "before it could retire for an OPcache restart",
                                     oxphp_bridge_get_worker_id());
                            if (sapi_module.log_message != NULL) {
                                sapi_module.log_message(msg, OXPHP_LOG_SERVER);
                            }
                        }
                        continue;
                    }
                    if (!oxphp_serve_loop_thread_idle()) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "oxphp: worker %d retiring: a fatal error ended a "
                                 "call into PHP made while the worker had no request "
                                 "in flight (a Shared\\Pool destroy callback run by "
                                 "the idle-timeout eviction)",
                                 oxphp_bridge_get_worker_id());
                        if (sapi_module.log_message != NULL) {
                            sapi_module.log_message(msg, OXPHP_LOG_SERVER);
                        }
                        oxphp_bridge_schedule_exit();
                        break;
                    }
                    if (ctx->exit_scheduled) {
                        break;
                    }
                    quiet_heap = zend_memory_usage(0);
                    quiet_pool = oxphp_fiber_pool_heap_bytes();
                    continue;
                }

                oxphp_soft_reset();

                /* Increment counter at request START so requestCount() inside
                 * the handler observes the current request index (1-based). Also
                 * syncs ctx->requests_done on the fast path (was only synced on
                 * the event-loop path before — latent bug fix). */
                sched.total_requests_done = oxphp_bridge_increment_requests_done();
                ctx->requests_done = sched.total_requests_done;

                /* Create or reuse a fiber for the request */
                oxphp_request_fiber *fiber = oxphp_scheduler_create_fiber(&sched, fci, fcc);

                /* The loop is about to disappear into the handler for as long as
                 * this request takes, and it is the only thing that publishes the
                 * census. Say what is being carried before going in, or a scrape
                 * taken during a slow request on an otherwise idle worker reads the
                 * zero this branch was entered with. */
                oxphp_bridge_report_request_fibers(sched.fiber_count);

                /* Fresh or recycled, a new request is always a start, never a resume. */
                oxphp_scheduler_start_fiber(&sched, fiber);

                if (fiber->completed) {
                    oxphp_scheduler_finalize_fiber(&sched, fiber);
                }

            } else {
                /* ── Event loop: active fibers exist ──────────────────────
                 * Run one tick: accept new requests, check await results,
                 * check timers, resume ready fibers. */

                int rc = oxphp_scheduler_tick(&sched);
                /* As before the wait: a umask() from PHP the tick ran between
                 * two slices belongs to no request, and the backoff below, or
                 * a run of empty ticks with every request parked, can last. */
                oxphp_umask_end();
                if (rc == -1) {
                    ctx->exit_reason = 0; /* shutdown */
                    shut_down = true;
                    break;
                }

                /* sched.total_requests_done is now mirrored from bridge state
                 * at request entry inside oxphp_scheduler_tick; sync ctx for
                 * the exit-condition check below. */
                ctx->requests_done = sched.total_requests_done;

                if (rc == 0) {
                    /* No work done — pause briefly to avoid busy-wait. 100μs is
                     * short enough for responsive SSE, long enough to avoid CPU
                     * spin. When fibers are parked on sockets, spend that same
                     * 100μs waiting on those descriptors instead of sleeping
                     * blind, so a peer's reply resumes its fiber immediately
                     * rather than on the next tick. */
                    if (!oxphp_scheduler_io_backoff(&sched, 100000)) {
                        usleep(100);
                    }
                }
            }

            /* ── Check exit conditions ───────────────────────────────── */

            /* Read from the scheduler rather than from a copy of it. Both dispatch
             * paths finalize through oxphp_scheduler_finalize_fiber(), which is
             * where the count is kept, but only the event-loop branch below runs
             * per-iteration bookkeeping — a worker serving requests that never
             * suspend takes the branch above every time, so a local mirror of this
             * would stay at its initial value for the life of the worker and the
             * breaker would never fire for exactly the handler it exists to catch:
             * one that fatals on every request without ever pausing. */
            if (sched.consecutive_errors >= WORKER_MAX_CONSECUTIVE_ERRORS) {
                ctx->exit_reason = 3;
                break;
            }
            /* An exit the runtime scheduled is taken at once: the thread's state
             * is broken, and the cleanup below ends what is parked here rather
             * than run it on that state any longer. */
            if (ctx->exit_scheduled && !ctx->exit_planned) {
                if (oxphp_serve_loop_retire_for == 2) {
                    ctx->exit_reason = 2;
                }
                break;
            }
            /* The application's exit and the memory cap let the requests in flight
             * finish, for OXPHP_RETIRE_GRACE_NS at most; the cleanup below ends the
             * rest. The first of the two is the reason recorded. So does
             * memory_limit that cannot be put back in force, under which every
             * request the worker took would fail as soon as it needs a new chunk;
             * it is tried once more before the worker is retired for it, by the
             * check further down with nothing in flight and here at the end of
             * the grace: what held the memory can have let go of it since. */
            if (oxphp_serve_loop_retire_for == 0 && ctx->exit_scheduled) {
                oxphp_serve_loop_retire_for = 1;
            }
            if (oxphp_serve_loop_retire_for == 0 && ctx->max_memory_bytes > 0) {
                /* Kept for the worker's exit line: the usage the cap was compared
                 * with, not whatever the heap holds once the loop has unwound. */
                uint64_t usage = zend_memory_usage(0);
                if (usage > ctx->max_memory_bytes) {
                    ctx->exit_memory_bytes = usage;
                    oxphp_serve_loop_retire_for = 2;
                }
            }
            bool limit_lost = oxphp_fiber_heap_limit_lost();
            if (oxphp_serve_loop_retire_for != 0 || limit_lost) {
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
                if (!sched.retiring) {
                    sched.retiring = true;
                    retire_until_ns = now_ns + OXPHP_RETIRE_GRACE_NS;
                }
                if (sched.fiber_count == 0 || now_ns >= retire_until_ns) {
                    if (oxphp_serve_loop_retire_for != 0) {
                        if (oxphp_serve_loop_retire_for == 2) {
                            ctx->exit_reason = 2;
                        }
                        break;
                    }
                    if (sched.fiber_count > 0 && !oxphp_fiber_heap_back_under_limit()) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "oxphp: worker %d retiring: more than memory_limit is still "
                                 "in use after an error reported past the limit, so the "
                                 "limit cannot be put back in force",
                                 oxphp_bridge_get_worker_id());
                        if (sapi_module.log_message != NULL) {
                            sapi_module.log_message(msg, OXPHP_LOG_SERVER);
                        }
                        oxphp_bridge_schedule_exit();
                        break;
                    }
                }
            } else {
                sched.retiring = false;
            }

            /* GC every N requests, in the window the collection below runs in
             * and for its reasons. A fatal there retires the worker through this
             * loop, so the cleanup after it ends the requests still parked here,
             * each with an answer, and the entry script runs on past the loop. */
            if (ctx->requests_done > 0 && (ctx->requests_done % WORKER_GC_INTERVAL) == 0
                && !oxphp_serve_loop_collect_cycles()) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "oxphp: worker %d retiring: a destructor ended in a fatal "
                         "error while the periodic cycle collection ran, or while "
                         "an exception one of them threw was dropped",
                         oxphp_bridge_get_worker_id());
                if (sapi_module.log_message != NULL) {
                    sapi_module.log_message(msg, OXPHP_LOG_SERVER);
                }
                oxphp_bridge_schedule_exit();
                break;
            }

            /* A request ended with an internal function's call still on its stack
             * may have left behind whatever that function was holding in its own
             * locals — usort() sorts a copy of the array, and a copy keeps every
             * element alive — and the walk after the bailout can neither see it nor
             * say how much it was. Nor can it tell a function that was cut short from
             * one that had already returned: the engine looks for a time limit before
             * it takes a finished internal call off the stack, so a limit reached the
             * moment after a database call returned finds that call's frame there,
             * and a result the caller does not use stays in the engine's own local,
             * which nothing frees. Nor is such a function the only thing that keeps
             * some: the engine itself does, an exception it replaces with the error for
             * having run out of memory, the text in the syntax tree of a file that
             * failed to compile. A few hundred bytes at a time they would take a worker
             * that meets them for days to its memory_limit. So a bailout
             * is a reason to look, and what decides is the heap: after one, it is
             * compared with the last moment nothing was in flight, the growth is added
             * up over such comparisons, and a worker past the threshold is retired. A
             * large result is such growth, and retiring for it is right.
             *
             * Compared at such moments, not around the one request, because a worker
             * runs requests alongside each other and the heap moves for all of them
             * while one is parked. And a retire here takes no request with it, which
             * a retire while another is parked would.
             *
             * Two windows are not judged, though the flag is taken from them so that
             * it does not outlive them. The first, whose growth is the application
             * warming up. And any while the server drains: the drain ends the requests
             * it finds parked in the worker's own waits, which are internal functions,
             * and the pool's monitor boots a replacement for a worker that exits until
             * the shutdown itself begins, which is after the drain — so a worker
             * retired here would be booted again in the middle of it.
             *
             * Two kinds of growth are not a leak and are taken out of the figure. The
             * fibers the worker created in the stretch keep their stacks for as long
             * as it lives, which for a worker that runs a couple of hundred requests
             * at once is more than the threshold by itself. And objects that refer to
             * themselves, which are garbage until the collector finds them: it runs
             * here, for such a request only, and what it frees is not counted. It finds the
             * cycles the release of the abandoned frames let go of as well as those
             * the request dropped before it, because the recovery lowers the guard
             * the engine raised for the bailout for the length of that release (see
             * oxphp_recover()) — not with zend.enable_gc=0 at startup,
             * where there is no collector to run, and not after a bailout that
             * interrupted a collection, which retires the worker. */
            if (sched.fiber_count == 0) {
                oxphp_recovery_kind recovered = oxphp_fiber_take_recovery();
                bool judged = recovered != OXPHP_RECOVERY_NONE && warmed_up && !oxphp_bridge_is_draining();
                /* Stack buffer and the SAPI's logger, not php_log_err(): that one
                 * builds its line from the heap when error_log names a file, the
                 * heap has just grown and may be at its limit, and a bailout from
                 * here would take the whole serve loop with it. */
                char msg[320];
                /* An error reported past memory_limit left the allocator counting
                 * more than the limit as in use even after its caches were handed
                 * back, so memory_limit cannot be put back in force, and as a rule
                 * this worker enforces no limit at all up to PHP 8.4.26 / 8.5.11,
                 * and fails every request that needs memory it does not already
                 * hold from 8.4.27 / 8.5.12 — or, at PHP's hard memory limit, which
                 * what it holds brings that much closer, ends the process — see
                 * oxphp_fiber_heap_back_under_limit(). What is still counted is
                 * memory something holds, which the worker cannot make it let go
                 * of; a fresh worker starts without it. Not only once warmed up,
                 * as the checks below are: a worker with no limit is a danger
                 * from its first request. Ahead of the cycle collection below,
                 * which runs destructors, and so would run them with no limit.
                 * The limit is put back whenever it can be, but the worker is not
                 * retired while the server drains, for the reason given above. */
                if (!oxphp_fiber_heap_back_under_limit() && !oxphp_bridge_is_draining()) {
                    snprintf(msg, sizeof(msg),
                             "oxphp: worker %d retiring: more than memory_limit is still "
                             "in use after an error reported past the limit, so the "
                             "limit cannot be put back in force",
                             oxphp_bridge_get_worker_id());
                    if (sapi_module.log_message != NULL) {
                        sapi_module.log_message(msg, OXPHP_LOG_SERVER);
                    }
                    oxphp_bridge_schedule_exit();
                    break;
                }
                /* Ahead of the collection below, whose destructors would find
                 * the handle refused. Not judged, as the checks below are: the
                 * handle is refused from the worker's first request. */
                if (oxphp_curl_take_bailout() && !oxphp_bridge_is_draining()) {
                    snprintf(msg, sizeof(msg),
                             "oxphp: worker %d retiring: a request was ended inside a "
                             "cURL transfer, after which libcurl refuses another "
                             "transfer on that handle",
                             oxphp_bridge_get_worker_id());
                    if (sapi_module.log_message != NULL) {
                        sapi_module.log_message(msg, OXPHP_LOG_SERVER);
                    }
                    oxphp_bridge_schedule_exit();
                    break;
                }
                int64_t grew = !judged ? 0
                    : (int64_t)(zend_memory_usage(0) - quiet_heap
                                - (oxphp_fiber_pool_heap_bytes() - quiet_pool));
                if (judged && !oxphp_serve_loop_collect_cycles()) {
                    snprintf(msg, sizeof(msg),
                             "oxphp: worker %d retiring: a destructor ended in a fatal "
                             "error while the cycle collector ran, or while an "
                             "exception one of them threw was dropped, after a request "
                             "that was ended before its code returned",
                             oxphp_bridge_get_worker_id());
                    if (sapi_module.log_message != NULL) {
                        sapi_module.log_message(msg, OXPHP_LOG_SERVER);
                    }
                    oxphp_bridge_schedule_exit();
                    break;
                }
                uint64_t heap = zend_memory_usage(0);
                uint64_t pool = oxphp_fiber_pool_heap_bytes();
                if (judged) {
                    grew = MIN(grew, (int64_t)(heap - pool) - collected_heap);
                    if (recovered == OXPHP_RECOVERY_PLAIN && grew > OXPHP_BAILOUT_LEAK_RETIRE_BYTES / 2) {
                        grew = OXPHP_BAILOUT_LEAK_RETIRE_BYTES / 2;
                    }
                    left_behind = MAX(left_behind + grew, 0);
                }
                /* Lowered by any request: one that let a cache go has not given back
                 * what was left behind ahead of it. */
                if (judged || !warmed_up || (int64_t)(heap - pool) < collected_heap) {
                    collected_heap = (int64_t)(heap - pool);
                }
                if (left_behind > OXPHP_BAILOUT_LEAK_RETIRE_BYTES && judged) {
                    snprintf(msg, sizeof(msg),
                             "oxphp: worker %d retiring: the heap grew %" PRId64
                             " bytes, not counting the fibers it created, around "
                             "requests that were ended before their code returned, by "
                             "a fatal error, a time limit or a cancellation, and may "
                             "have kept what they held",
                             oxphp_bridge_get_worker_id(), left_behind);
                    if (sapi_module.log_message != NULL) {
                        sapi_module.log_message(msg, OXPHP_LOG_SERVER);
                    }
                    oxphp_bridge_schedule_exit();
                    break;
                }
                quiet_heap = heap;
                quiet_pool = pool;
                if (ctx->requests_done > served_at_start) {
                    warmed_up = true;
                }
            }
        }

        /* Named where the loop takes the exit rather than where it was asked
         * for: a fatal between two slices leaves by the catch below with an exit
         * asked for and not taken, which is the worker dying; and an exit asked
         * for as the parked requests are ended below, once the loop stopped for
         * the breaker, the memory cap or the server, is not what it stopped for. */
        if (ctx->exit_scheduled && !shut_down && ctx->exit_reason == 0) {
            ctx->exit_reason = 1;
        }
        oxphp_serve_loop_left = true;

        /* The worker takes no request from here on, through the parked ones'
         * ends below and the script's code after this call returns, until the
         * script enters a serve loop again. */
        oxphp_bridge_worker_loop_ended();

        /* Cleanup. The loop above can leave with requests this worker was
         * multiplexing still parked — at once on an exit of the runtime's own,
         * at the end of the retire grace on any other: end them first, each
         * into its own response, while the state they parked with is still
         * theirs to be given back. Then finalize whatever is left. */
        oxphp_scheduler_retire_fibers(&sched);
        oxphp_scheduler_destroy(&sched);
        zend_fcc_dtor(fcc);
    } zend_catch {
        /* A fatal error raised between two requests' slices — by an output
         * handler the reset ends, say — is raised where no request is left to
         * end, and leaves by a long jump.
         * What follows it is the worker script's own shutdown, which runs the
         * script's shutdown functions and the output handlers still open before
         * it stops the script's timer. (Not the destructors of the objects alive
         * at the fatal error: it marks them all destructed.) That timer is the
         * one the requests have been sharing, disarmed between their slices, so
         * without this they would run with no limit at all. The same shutdown
         * then writes and closes a session it finds open — and the one a request
         * parked with open is off the thread while that request waits, so it is
         * put back, or nothing closes it and the store's lock on it outlives the
         * worker. And the shutdown destroys putenv()'s table, which only ends
         * what the boot set if the boot's entries are in it again — they are
         * kept on this frame, which the long jump leaves; they go back before
         * the session does, whose write runs a save handler. And every stream
         * closed on this thread from here on — a persistent one after the
         * worker's heap is gone — walks the list of socket writes waiting on
         * one, whose entries are fibers this jump abandons. The cleanup above is
         * not run. */
        oxphp_scheduler_release_execution_timer(&sched);
        oxphp_scheduler_release_putenv(&sched);
        oxphp_scheduler_release_registrations(&sched);
        oxphp_cwd_leave();
        oxphp_umask_end();
        oxphp_regional_floor_leave();
        oxphp_scheduler_release_regional(&sched);
        oxphp_scheduler_return_session_holder(&sched);
        oxphp_scheduler_release_thread(&sched);
        oxphp_stream_waiters_abandon();
        zend_bailout();
    } zend_end_try();
    /* What the requests left of their error state is not the script's: the code
     * after the loop, and the shutdown functions it registered at boot, would
     * read the last request's error as their own. */
    oxphp_error_state_clear();
    oxphp_scheduler_release_execution_timer(&sched);
    oxphp_scheduler_release_putenv(&sched);
    oxphp_scheduler_release_registrations(&sched);
    oxphp_cwd_leave();
    oxphp_umask_end();
    oxphp_regional_floor_leave();
}

/* ─── Native plugin function dispatch ─────────────────────── */

/* {{{ oxphp_native_dispatch — zero-serialization handler for plugin functions.
 * Gets raw zval pointers and passes them directly to Rust via the native bridge.
 * No JSON encode/decode — Rust reads/writes zvals through C accessor functions. */
ZEND_FUNCTION(oxphp_native_dispatch)
{
    /* Get the function name from the Zend execute_data */
    const char *func_name = ZSTR_VAL(execute_data->func->common.function_name);

    /* Get raw args pointer — zvals start at ZEND_CALL_ARG position 1 */
    uint32_t argc = ZEND_NUM_ARGS();
    zval *args = (argc > 0) ? ZEND_CALL_ARG(execute_data, 1) : NULL;

    /* Dispatch to Rust via native bridge */
    oxphp_native_dispatch_fn_t dispatch = oxphp_bridge_get_native_dispatch();
    if (!dispatch) {
        php_error_docref(NULL, E_WARNING, "oxphp: native dispatch not set for %s", func_name);
        RETURN_NULL();
    }

    int rc = dispatch(func_name, args, argc, return_value);
    /* A bailout the handler's PHP callable ran into, held back until the
     * handler's Rust frames had returned (see OXPHP_SHARED_RUN_GUARDED in
     * the bridge). Raised again before anything reads rc: the request is
     * over, and the handler's error only says how it got out. */
    if (oxphp_bridge_take_deferred_bailout()) {
        zend_bailout();
    }
    if (rc != 0) {
        int has_exc = (EG(exception) != NULL) ? 1 : 0;
        /* If Rust already threw a PHP exception via oxphp_throw_exception(),
         * EG(exception) is set — just return and let Zend propagate it.
         * Otherwise fall back to a generic warning. */
        if (EG(exception)) {
            /* return_value may have been partially written — reset to null */
            zval_ptr_dtor(return_value);
            ZVAL_NULL(return_value);
            return;
        }
        php_error_docref(NULL, E_WARNING, "oxphp: dispatch failed for %s", func_name);
        zval_ptr_dtor(return_value);
        ZVAL_NULL(return_value);
    }
}
/* }}} */

/* {{{ arginfo for native plugin dispatch (variadic mixed) */
ZEND_BEGIN_ARG_INFO_EX(arginfo_oxphp_native_dispatch, 0, 0, 0)
    ZEND_ARG_VARIADIC_INFO(0, args)
ZEND_END_ARG_INFO()
/* }}} */

/* ─── Plugin class method dispatch ────────────────────────── */

/* {{{ arginfo for method dispatch (variadic mixed, same as native dispatch) */
ZEND_BEGIN_ARG_INFO_EX(arginfo_oxphp_method_dispatch, 0, 0, 0)
    ZEND_ARG_VARIADIC_INFO(0, args)
ZEND_END_ARG_INFO()
/* }}} */

/* {{{ oxphp_method_dispatch — single handler for all plugin class methods.
 * Routes calls through the Rust method dispatch callback using class_index
 * and method name to identify the target. */
ZEND_FUNCTION(oxphp_method_dispatch)
{
    const char *method_name = ZSTR_VAL(execute_data->func->common.function_name);
    uint32_t argc = ZEND_NUM_ARGS();
    zval *args = (argc > 0) ? ZEND_CALL_ARG(execute_data, 1) : NULL;

    void *rust_data = NULL;
    uint32_t class_index = 0;
    void *this_zval = NULL;

    /* For instance methods on classes registered with custom storage,
     * extract rust_data and class_index from the custom object wrapper —
     * O(1) read of the prefix that `oxphp_plugin_create_object` allocated.
     *
     * For instance methods on plugin classes WITHOUT custom storage
     * (e.g. exception classes that just hold PHP-level properties), the
     * underlying zend_object has no oxphp_custom_object prefix, so we
     * resolve class_index from the scope name via a linear scan and leave
     * rust_data NULL. The fast path is selected by checking whether the
     * class entry's `create_object` slot points to our custom hook —
     * that's exactly the bit set during registration for custom-storage
     * classes (see oxphp_register_class flow above).
     *
     * `this_zval` exposes the zval* of `$this` to the dispatch callback
     * so Rust handlers can read PHP-level properties via
     * oxphp_object_read_property. */
    if (Z_TYPE(execute_data->This) == IS_OBJECT) {
        this_zval = (void *)&execute_data->This;
        zend_class_entry *ce = Z_OBJCE(execute_data->This);
        if (ce->create_object == oxphp_plugin_create_object) {
            /* Fast path: O(1) prefix read for custom-storage classes. */
            oxphp_custom_object *intern = OXPHP_OBJ(Z_OBJ(execute_data->This));
            rust_data = intern->rust_data;
            class_index = intern->class_index;
        } else {
            /* Slow fallback: linear scan to resolve class_index from
             * scope name. Only for plugin classes without custom storage
             * (e.g. AggregateAsyncException, TimeoutException). */
            zend_class_entry *scope = execute_data->func->common.scope;
            int cls_count = oxphp_bridge_get_plugin_class_count();
            int found = 0;
            for (int i = 0; i < cls_count; i++) {
                const char *fqn = oxphp_bridge_get_class_fqn(i);
                if (fqn && scope && strcmp(ZSTR_VAL(scope->name), fqn) == 0) {
                    class_index = (uint32_t)i;
                    found = 1;
                    break;
                }
            }
            if (!found) {
                zend_throw_error(NULL,
                    "OxPHP plugin method %s::%s dispatched but class is not registered",
                    scope ? ZSTR_VAL(scope->name) : "?",
                    method_name);
                return;
            }
        }
    } else if (execute_data->func->common.scope) {
        /* Static method — find class_index from the scope CE.
         * Walk the plugin class CE array to find the match. */
        zend_class_entry *scope = execute_data->func->common.scope;
        int cls_count = oxphp_bridge_get_plugin_class_count();
        int found = 0;
        for (int i = 0; i < cls_count; i++) {
            const char *fqn = oxphp_bridge_get_class_fqn(i);
            if (fqn && strcmp(ZSTR_VAL(scope->name), fqn) == 0) {
                class_index = (uint32_t)i;
                found = 1;
                break;
            }
        }
        if (!found) {
            zend_throw_error(NULL,
                "OxPHP plugin static method %s::%s dispatched but class is not registered",
                ZSTR_VAL(scope->name),
                method_name);
            return;
        }
    }

    oxphp_method_dispatch_fn_t dispatch = oxphp_bridge_get_method_dispatch();
    if (!dispatch) {
        zend_throw_error(NULL, "OxPHP method dispatch not initialized");
        return;
    }

    int rc = dispatch(class_index, method_name, args, argc, return_value, rust_data, this_zval);
    /* See oxphp_native_dispatch. */
    if (oxphp_bridge_take_deferred_bailout()) {
        zend_bailout();
    }
    if (rc != 0 && !EG(exception)) {
        zend_throw_error(NULL, "Plugin method %s::%s failed",
            execute_data->func->common.scope
                ? ZSTR_VAL(execute_data->func->common.scope->name) : "?",
            method_name);
    }
}
/* }}} */

/* ─── Decorator System ────────────────────────────────────── */

/* {{{ AttributeInterface — method arginfo and entries */
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_decorator_before, 0, 1, IS_VOID, 0)
    ZEND_ARG_OBJ_INFO(0, ctx, OxPHP\\Decorator\\Context, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_decorator_after, 0, 1, IS_VOID, 0)
    ZEND_ARG_OBJ_INFO(0, ctx, OxPHP\\Decorator\\Context, 0)
ZEND_END_ARG_INFO()

static const zend_function_entry oxphp_decorator_interface_methods[] = {
    ZEND_ABSTRACT_ME(AttributeInterface, before, arginfo_decorator_before)
    ZEND_ABSTRACT_ME(AttributeInterface, after, arginfo_decorator_after)
    PHP_FE_END
};
/* }}} */

/* {{{ Context class methods */
static oxphp_dec_frame *oxphp_dec_stack_find(oxphp_dec_stack *stack, uint64_t call)
{
    for (uint32_t i = stack->depth; i-- > 0; ) {
        oxphp_dec_frame *rec = oxphp_dec_frame_at(stack, i);
        if (rec->call == call) {
            return rec;
        }
    }
    return NULL;
}

ZEND_METHOD(OxPHP_Decorator_Context, getParams) {
    ZEND_PARSE_PARAMETERS_NONE();

    /* The frame is read only while its call is recorded on the running context
     * or on one that resumed it, which waits in that resume until this one
     * suspends (zend_fiber_resume(), 8.4.29, 8.5.14, 8.6.1): a Fiber before() starts
     * finds the call. Anywhere else — another thread, a Context kept past its
     * call — the frame can be gone. */
    const oxphp_dec_ctx_object *ctx = oxphp_dec_ctx_from(Z_OBJ_P(ZEND_THIS));
    zend_fiber_context *context = OXPHP_DEC_EG()->current_fiber_context;
    oxphp_dec_frame *rec = NULL;
    while (rec == NULL) {
        if (context == NULL) {
            RETURN_EMPTY_ARRAY();
        }
        oxphp_dec_stack *stack = oxphp_dec_stack_of(context);
        if (stack != NULL && stack->id == ctx->stack_id) {
            rec = oxphp_dec_stack_find(stack, ctx->call);
            if (rec == NULL) {
                RETURN_EMPTY_ARRAY();
            }
        } else if (context->kind != zend_ce_fiber) {
            RETURN_EMPTY_ARRAY();
        } else {
            context = zend_fiber_from_context(context)->caller;
        }
    }

    /* Arguments past the declared parameters are moved behind the function's
     * variables as the call starts, and a variable the body unset has no value
     * (func_get_args(), 8.4.29, 8.5.14, 8.6.1). */
    zend_execute_data *ex = rec->execute_data;
    const zend_op_array *op_array = &ex->func->op_array;
    uint32_t argc = ZEND_CALL_NUM_ARGS(ex);

    array_init_size(return_value, argc);
    for (uint32_t i = 0; i < argc; i++) {
        zval *arg = i < op_array->num_args
            ? ZEND_CALL_VAR_NUM(ex, i)
            : ZEND_CALL_VAR_NUM(ex, op_array->last_var + op_array->T + (i - op_array->num_args));
        if (Z_TYPE_P(arg) == IS_UNDEF) {
            add_next_index_null(return_value);
            continue;
        }
        Z_TRY_ADDREF_P(arg);
        zend_hash_next_index_insert(Z_ARRVAL_P(return_value), arg);
    }
}

ZEND_METHOD(OxPHP_Decorator_Context, getResult) {
    ZEND_PARSE_PARAMETERS_NONE();

    zval *has_result = zend_read_property(oxphp_decorator_context_ce, Z_OBJ_P(ZEND_THIS),
        "_has_result", sizeof("_has_result")-1, 1, NULL);
    if (!has_result || Z_TYPE_P(has_result) != IS_TRUE) {
        RETURN_NULL();
    }

    zval *result = zend_read_property(oxphp_decorator_context_ce, Z_OBJ_P(ZEND_THIS),
        "_result", sizeof("_result")-1, 1, NULL);
    if (result && Z_TYPE_P(result) != IS_UNDEF) {
        RETURN_COPY(result);
    }
    RETURN_NULL();
}

ZEND_METHOD(OxPHP_Decorator_Context, hasResult) {
    ZEND_PARSE_PARAMETERS_NONE();

    zval *has_result = zend_read_property(oxphp_decorator_context_ce, Z_OBJ_P(ZEND_THIS),
        "_has_result", sizeof("_has_result")-1, 1, NULL);
    if (has_result && Z_TYPE_P(has_result) == IS_TRUE) {
        RETURN_TRUE;
    }
    RETURN_FALSE;
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_ctx_getParams, 0, 0, IS_ARRAY, 0)
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_ctx_getResult, 0, 0, IS_MIXED, 0)
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_ctx_hasResult, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

static const zend_function_entry oxphp_decorator_context_methods[] = {
    ZEND_ME(OxPHP_Decorator_Context, getParams, arginfo_ctx_getParams, ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Decorator_Context, getResult, arginfo_ctx_getResult, ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Decorator_Context, hasResult, arginfo_ctx_hasResult, ZEND_ACC_PUBLIC)
    PHP_FE_END
};
/* }}} */

/* {{{ oxphp_register_decorator(string $class): bool */
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_register_decorator, 0, 1, _IS_BOOL, 0)
    ZEND_ARG_TYPE_INFO(0, class, IS_STRING, 0)
ZEND_END_ARG_INFO()

PHP_FUNCTION(oxphp_register_decorator) {
    zend_string *class_name;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(class_name)
    ZEND_PARSE_PARAMETERS_END();

    zend_class_entry *ce = zend_lookup_class(class_name);
    if (!ce) {
        php_error_docref(NULL, E_WARNING, "Class '%s' not found", ZSTR_VAL(class_name));
        RETURN_FALSE;
    }

    if (!instanceof_function(ce, oxphp_decorator_interface_ce)) {
        php_error_docref(NULL, E_WARNING,
            "Class '%s' does not implement OxPHP\\Decorator\\AttributeInterface",
            ZSTR_VAL(class_name));
        RETURN_FALSE;
    }

    if (ce->ce_flags & ZEND_ACC_UNINSTANTIABLE) {
        php_error_docref(NULL, E_WARNING,
            "Class '%s' cannot be instantiated: a decorator must be a concrete class",
            ZSTR_VAL(class_name));
        RETURN_FALSE;
    }

    /* Register with Rust registry via bridge */
    uint32_t targets = 0x07; /* ALL by default */

    /* Try to read Attribute targets from the class */
    if (ce->attributes) {
        zend_string *attr_name = zend_string_init("Attribute", sizeof("Attribute")-1, 0);
        zend_attribute *attr = zend_get_attribute_str(ce->attributes,
            ZSTR_VAL(attr_name), ZSTR_LEN(attr_name));
        zend_string_release(attr_name);

        if (attr && attr->argc > 0) {
            zval tmp;
            if (SUCCESS == zend_get_attribute_value(&tmp, attr, 0, ce)) {
                targets = (uint32_t)zval_get_long(&tmp);
                zval_ptr_dtor(&tmp);
                /* Convert PHP target flags to our flags:
                 * PHP: TARGET_CLASS=1, TARGET_FUNCTION=2, TARGET_METHOD=4, etc.
                 * Ours: FUNCTION=0x01, METHOD=0x02, CLASS=0x04
                 * We need to remap. */
                uint32_t our_targets = 0;
                if (targets & 2)  our_targets |= 0x01; /* TARGET_FUNCTION -> FUNCTION */
                if (targets & 4)  our_targets |= 0x02; /* TARGET_METHOD -> METHOD */
                if (targets & 16) our_targets |= 0x04; /* TARGET_CLASS -> CLASS */
                targets = our_targets ? our_targets : 0x07; /* fallback to ALL */
            }
        }
    }

    oxphp_bridge_register_php_decorator(ZSTR_VAL(class_name), targets);

    RETURN_TRUE;
}
/* }}} */

/* {{{ Decorated calls */

/* Helper: create and populate a Context object for PHP decorators */
static void oxphp_create_decorator_context(zval *ctx_zval, oxphp_dec_frame *dctx, int for_after, zval *retval) {
    object_init_ex(ctx_zval, oxphp_decorator_context_ce);
    oxphp_dec_ctx_object *ctx = oxphp_dec_ctx_from(Z_OBJ_P(ctx_zval));
    ctx->stack_id = dctx->stack_id;
    ctx->call = dctx->call;

    /* Build full target name */
    char target_buf[512];
    if (dctx->class_name && dctx->target) {
        snprintf(target_buf, sizeof(target_buf), "%s::%s", dctx->class_name, dctx->target);
    } else if (dctx->target) {
        snprintf(target_buf, sizeof(target_buf), "%s", dctx->target);
    } else {
        target_buf[0] = '\0';
    }

    zend_update_property_string(oxphp_decorator_context_ce, Z_OBJ_P(ctx_zval),
        "target", sizeof("target")-1, target_buf);
    zend_update_property_string(oxphp_decorator_context_ce, Z_OBJ_P(ctx_zval),
        "class", sizeof("class")-1, dctx->class_name ? dctx->class_name : "");
    zend_update_property_string(oxphp_decorator_context_ce, Z_OBJ_P(ctx_zval),
        "method", sizeof("method")-1,
        dctx->class_name ? (dctx->target ? dctx->target : "") : "");
    zend_update_property_string(oxphp_decorator_context_ce, Z_OBJ_P(ctx_zval),
        "function", sizeof("function")-1,
        dctx->class_name ? "" : (dctx->target ? dctx->target : ""));
    zend_update_property_long(oxphp_decorator_context_ce, Z_OBJ_P(ctx_zval),
        "objectId", sizeof("objectId")-1, (zend_long)dctx->object_id);

    /* Request ID from bridge TLS */
    const char *req_id = oxphp_bridge_get_request_id();
    zend_update_property_string(oxphp_decorator_context_ce, Z_OBJ_P(ctx_zval),
        "requestId", sizeof("requestId")-1, req_id ? req_id : "");

    /* Trace ID — empty for now (trace context is in $_SERVER) */
    zend_update_property_string(oxphp_decorator_context_ce, Z_OBJ_P(ctx_zval),
        "traceId", sizeof("traceId")-1, "");

    /* Internal properties for result tracking */
    if (for_after && retval) {
        zend_update_property(oxphp_decorator_context_ce, Z_OBJ_P(ctx_zval),
            "_result", sizeof("_result")-1, retval);
        zend_update_property_bool(oxphp_decorator_context_ce, Z_OBJ_P(ctx_zval),
            "_has_result", sizeof("_has_result")-1, 1);
    } else {
        zend_update_property_bool(oxphp_decorator_context_ce, Z_OBJ_P(ctx_zval),
            "_has_result", sizeof("_has_result")-1, 0);
    }
}

static inline bool oxphp_dec_is_exit(zend_object *ex)
{
    return zend_is_unwind_exit(ex) || zend_is_graceful_exit(ex);
}

/* Drops what user code left in EG(exception) while an exception of the call is
 * set aside. Before 8.6, EG(prev_exception) belongs to whoever saved an exception
 * around this call (an autoload, zend_lookup_class_ex(), 8.4.28, 8.5.13), and
 * zend_clear_exception() would release it; 8.6 has no such slot. */
static void oxphp_dec_drop_raised(void)
{
#if PHP_VERSION_ID < 80600
    zend_object *prev = EG(prev_exception);
    EG(prev_exception) = NULL;
#endif
    oxphp_discard_pending_exception();
#if PHP_VERSION_ID < 80600
    EG(prev_exception) = prev;
#endif
}

/* Deletes a cached instance. Its destructor is user code, and what it throws has
 * no call to go to: it is dropped. An exit() stands, and false says so. */
static bool oxphp_dec_cache_del(zend_ulong key)
{
    zend_hash_index_del(&decorator_instance_cache_ht, key);
    if (EG(exception)) {
        if (oxphp_dec_is_exit(EG(exception))) {
            return false;
        }
        oxphp_dec_drop_raised();
    }
    return true;
}

/* Drops the cached instances of ids forgotten since this thread last looked:
 * the registry has no decorators left for them. False when a destructor called
 * exit(). */
static bool oxphp_dec_cache_sweep(void)
{
    uint32_t forgotten = __atomic_load_n(&oxphp_dec_forgotten, __ATOMIC_ACQUIRE);
    if (forgotten == oxphp_dec_forgotten_seen) {
        return true;
    }
    /* Before the destructors, which can come back here. */
    oxphp_dec_forgotten_seen = forgotten;
    oxphp_php_dec_count_fn_t count_fn = oxphp_bridge_get_php_decorator_count();
    if (!count_fn) {
        return true;
    }
    zend_ulong *keys = NULL;
    uint32_t nkeys = 0;
    zend_ulong key;
    ZEND_HASH_FOREACH_NUM_KEY(&decorator_instance_cache_ht, key) {
        if (count_fn((uintptr_t)(key >> 8)) == 0) {
            keys = erealloc(keys, sizeof(*keys) * (nkeys + 1));
            keys[nkeys++] = key;
        }
    } ZEND_HASH_FOREACH_END();
    bool ok = true;
    for (uint32_t i = 0; i < nkeys && ok; i++) {
        ok = oxphp_dec_cache_del(keys[i]);
    }
    if (keys) {
        efree(keys);
    }
    return ok;
}

/* Get or create the cached instance of the `attr_index`-th PHP decorator of
 * `fn_id`, constructed with the arguments of the attribute it was resolved
 * from. Returns a pointer into the cache, which a decorated call made by any
 * PHP code can grow: copy the zval before calling into PHP. NULL when the class
 * is not found, and when its constructor threw, with the exception standing. */
static zval *oxphp_get_cached_decorator(const char *class_name, uintptr_t fn_id,
                                         zend_function *decorated_func, uint32_t attr_index)
{
    oxphp_dec_cache_ensure_init();
    zend_ulong key = oxphp_dec_cache_key(fn_id, attr_index);
    size_t class_name_len = strlen(class_name);

    /* The class is checked because a later resolve of the same code and scope
     * can put another decorator at this index (oxphp_register_decorator() run
     * in between). */
    zval *existing = zend_hash_index_find(&decorator_instance_cache_ht, key);
    if (existing && Z_TYPE_P(existing) == IS_OBJECT) {
        zend_class_entry *existing_ce = Z_OBJCE_P(existing);
        if (existing_ce && ZSTR_LEN(existing_ce->name) == class_name_len &&
            memcmp(ZSTR_VAL(existing_ce->name), class_name, class_name_len) == 0) {
            return existing;
        }
    }

    /* class_name is a thread-local buffer that the decorated calls a destructor,
     * an autoloader or a constant expression below can make write over: read it
     * from this copy until the attribute is found. */
    zend_string *cls = zend_string_init(class_name, class_name_len, 0);

    if ((existing && !oxphp_dec_cache_del(key)) || !oxphp_dec_cache_sweep()) {
        zend_string_release(cls);
        return NULL;
    }

    zend_class_entry *ce = zend_lookup_class(cls);
    if (!ce) {
        zend_string_release(cls);
        return NULL;
    }

    /* Create instance in a scratch zval, then insert into the HT. */
    zval scratch;
    ZVAL_UNDEF(&scratch);
    zval *cached = &scratch;
    if (object_init_ex(cached, ce) != SUCCESS) {
        zend_string_release(cls);
        return NULL;
    }

    /* attr_index is the decorator's place among this function's PHP
     * decorators; its attribute is addressed by scope and occurrence. */
    zend_attribute *attr = NULL;
    oxphp_php_dec_attr_fn_t attr_fn = oxphp_bridge_get_php_decorator_attr();
    uint64_t attr_ref = attr_fn ? attr_fn(fn_id, attr_index) : UINT64_MAX;
    if (attr_ref != UINT64_MAX) {
        zend_class_entry *scope = decorated_func->common.scope;
        HashTable *attrs = (attr_ref >> 32)
            ? (scope ? scope->attributes : NULL)
            : decorated_func->common.attributes;
        attr = oxphp_bridge_lookup_nth_attribute(attrs, ZSTR_VAL(cls), (uint32_t)attr_ref);
    }
    zend_string_release(cls);

    /* Call constructor with attribute args if any */
    if (attr && attr->argc > 0) {
        zend_function *ctor = ce->constructor;
        if (ctor) {
            /* As ReflectionAttribute::newInstance() passes them
             * (zend_get_attribute_object, with the scope
             * ReflectionFunctionAbstract::getAttributes gives it; PHP
             * 8.4-8.6): positional arguments in order, named ones by name,
             * each evaluated in the decorated function's scope (`self::` is
             * the method's class). */
            zend_class_entry *attr_scope = decorated_func->common.scope;
            zval *args = safe_emalloc(attr->argc, sizeof(zval), 0);
            uint32_t argc = 0;
            HashTable *named_params = NULL;
            for (uint32_t i = 0; i < attr->argc; i++) {
                zval val;
                if (SUCCESS != zend_get_attribute_value(&val, attr, i, attr_scope)) {
                    ZVAL_NULL(&val);
                }
                if (attr->args[i].name) {
                    if (!named_params) {
                        named_params = zend_new_array(0);
                    }
                    zend_hash_add_new(named_params, attr->args[i].name, &val);
                } else {
                    ZVAL_COPY_VALUE(&args[argc++], &val);
                }
            }

            /* Call __construct */
            zval retval;
            ZVAL_UNDEF(&retval);
            zend_call_known_function(ctor, Z_OBJ_P(cached), ce, &retval,
                                     argc, args, named_params);
            zval_ptr_dtor(&retval);

            for (uint32_t i = 0; i < argc; i++) {
                zval_ptr_dtor(&args[i]);
            }
            efree(args);
            if (named_params) {
                zend_array_release(named_params);
            }
        }
    } else {
        /* No-arg constructor */
        zend_function *ctor = ce->constructor;
        if (ctor) {
            zval retval;
            ZVAL_UNDEF(&retval);
            zend_call_known_function(ctor, Z_OBJ_P(cached), ce, &retval, 0, NULL, NULL);
            zval_ptr_dtor(&retval);
        }
    }

    if (EG(exception)) {
        /* No __destruct() for an object whose constructor did not finish, as
         * after `new`. */
        zend_object_store_ctor_failed(Z_OBJ_P(cached));
        zval_ptr_dtor(cached);
        return NULL;
    }

    /* The code above can have called this function too, or been suspended while
     * another request did: the instance that call cached stays, its after()
     * looks for it. Ours goes before the table is read, as its destructor can
     * make the table grow. */
    if (zend_hash_index_exists(&decorator_instance_cache_ht, key)) {
        zval_ptr_dtor(cached);
        return EG(exception) ? NULL : zend_hash_index_find(&decorator_instance_cache_ht, key);
    }

    /* Insert into HT — HT takes ownership of the refcount bumped by
     * object_init_ex(). Return a stable pointer via the HT lookup. */
    return zend_hash_index_update(&decorator_instance_cache_ht, key, cached);
}

/* Set once a function is found to have decorators: until then no code is worth
 * telling the registry about when it is freed. */
static zend_atomic_bool oxphp_dec_any_resolved;

/* The id of the function's decorators, 0 when it has none. `own` leaves out those
 * of its class. */
static uintptr_t oxphp_dec_resolve(zend_function *func, bool own)
{
    /* Not the top-level code of a file or of eval(), which has no name: the
     * engine gives it the scope of the method that includes it
     * (ZEND_INCLUDE_OR_EVAL, 8.4.29, 8.5.14, 8.6.1), and that class's decorators are
     * for its methods. */
    if (!func->common.function_name) {
        return 0;
    }

    oxphp_decorator_resolve_fn_t resolve = oxphp_bridge_get_decorator_resolve();
    if (!resolve) {
        return 0;
    }

    /* Function/method and class attributes are kept in separate arrays so
     * Rust can count attribute occurrences independently per scope. A flat
     * list would lose the fn/class boundary, causing a repeated or
     * dual-scope attribute name to alias occurrence 0. */
    const char *fn_attr_names[64];
    uint32_t fn_attr_count = 0;
    if (func->common.attributes) {
        zend_attribute *attr;
        ZEND_HASH_FOREACH_PTR(func->common.attributes, attr) {
            /* The table holds the attributes of the parameters too, with an
             * offset, after the function's own (zend_compile_func_decl_ex(),
             * 8.4.29, 8.5.14, 8.6.1): occurrences of a name are counted right. */
            if (attr->offset == 0 && fn_attr_count < 64) {
                fn_attr_names[fn_attr_count++] = ZSTR_VAL(attr->name);
            }
        } ZEND_HASH_FOREACH_END();
    }

    /* Class attributes (for TARGET_CLASS) */
    const char *class_attr_names[64];
    uint32_t class_attr_count = 0;
    HashTable *class_attributes = !own && func->common.scope ? func->common.scope->attributes : NULL;
    if (class_attributes) {
        zend_attribute *attr;
        ZEND_HASH_FOREACH_PTR(class_attributes, attr) {
            if (class_attr_count < 64) {
                class_attr_names[class_attr_count++] = ZSTR_VAL(attr->name);
            }
        } ZEND_HASH_FOREACH_END();
    }

    if (fn_attr_count == 0 && class_attr_count == 0) {
        return 0;
    }

    /* Attribute resolver context — lets Rust read each matched
     * decorator's constructor arguments during resolve so per-attribute
     * parameters (e.g. #[SlowThreshold(ms: 250)]) reach the decorator. */
    ox_attr_resolver_ctx_t actx = {
        .scope       = func->common.scope,
        .fn_attrs    = func->common.attributes,
        .class_attrs = class_attributes,
    };

    uintptr_t fn_id = resolve((uintptr_t)func->op_array.opcodes, (uintptr_t)func->common.scope,
                              fn_attr_count > 0 ? fn_attr_names : NULL, fn_attr_count,
                              class_attr_count > 0 ? class_attr_names : NULL, class_attr_count,
                              &actx);
    if (!fn_id) {
        return 0;
    }
    zend_atomic_bool_store(&oxphp_dec_any_resolved, true);

    return fn_id;
}

/* A function's decorators are looked up at its first call and kept in its
 * run-time cache, which copies of the function share where they share its code
 * and scope, between threads too: the slot holds the registry's id, not
 * anything of this thread. 0 is "not looked up", 1 is "none", and an id is
 * shifted past that bit. */
static int oxphp_dec_op_array_slot = -1;

static zend_always_inline uintptr_t oxphp_dec_fn_id(zend_function *func, bool own)
{
    uintptr_t *slot = (uintptr_t *)&ZEND_OP_ARRAY_EXTENSION(&func->op_array, oxphp_dec_op_array_slot);
    uintptr_t known = __atomic_load_n(slot, __ATOMIC_RELAXED);
    if (UNEXPECTED(known == 0)) {
        known = (oxphp_dec_resolve(func, own) << 1) | 1;
        __atomic_store_n(slot, known, __ATOMIC_RELAXED);
    }
    return known >> 1;
}

/* The registry forgets the ids of code once the engine frees it, so that new
 * code given the same address is resolved afresh rather than handed the freed
 * code's decorators and instances. Called once per op_array, when the last
 * reference to its code goes (destroy_op_array(), 8.4.28, 8.5.13); code in
 * OPcache's shared memory is never freed. */
static void oxphp_decorator_op_array_dtor(zend_op_array *op_array)
{
    if (!zend_atomic_bool_load(&oxphp_dec_any_resolved)) {
        return;
    }
    oxphp_decorator_forget_fn_t forget = oxphp_bridge_get_decorator_forget();
    if (forget) {
        forget((uintptr_t)op_array->opcodes, oxphp_dec_retire);
    }
}

/* Calls after() on the PHP decorators of `rec` whose before() ran, innermost
 * first. `retval` is the call's result, NULL when it has none. None for a call
 * that exit() or a fiber's destruction unwinds.
 *
 * With an exception in flight — the call threw, or it was refused — each after()
 * runs with it set aside in the record, where a recovery from a fatal error in
 * after() finds it, and what an after() throws is dropped: the caller is owed
 * the exception it was going to get. Dropping one moves the frame's opline to
 * where that one was thrown, in after()'s code (zend_clear_exception(), 8.4.28,
 * 8.5.13), and a backtrace the next after() takes would show that line for this
 * call: the frame gets its opline back. An exit() in after() is not dropped: it
 * replaces the exception. On a normal return, an exception from after() is the
 * call's: it propagates, and the decorators outside skip their after(). */
static void oxphp_decorator_dispatch_after(oxphp_dec_frame *rec, zval *retval)
{
    if (rec->php_done == 0) {
        return;
    }
    zend_object *in_flight = EG(exception);
    if (in_flight && oxphp_dec_is_exit(in_flight)) {
        return;
    }

    zend_execute_data *frame = EG(current_execute_data);
    const zend_op *frame_opline = NULL;
    const zend_op *frame_throw_opline = NULL;
    if (in_flight) {
        frame_opline = frame->opline;
        frame_throw_opline = EG(opline_before_exception);
        rec->set_aside = in_flight;
        EG(exception) = NULL;
    }

    zval ctx_zval;
    oxphp_create_decorator_context(&ctx_zval, rec, 1, retval);

    for (uint32_t i = rec->php_done; i-- > 0; ) {
        if (rec->php_skipped[i / 64] & (UINT64_C(1) << (i % 64))) {
            continue;
        }
        zval *cached = zend_hash_index_find(&decorator_instance_cache_ht,
                                            oxphp_dec_cache_key(rec->fn_id, i));
        if (!cached || Z_TYPE_P(cached) != IS_OBJECT) {
            continue;
        }

        /* Own a copy — after() may resize the cache and invalidate this bucket
         * pointer. */
        zval instance;
        ZVAL_COPY(&instance, cached);
        zval after_ret;
        ZVAL_UNDEF(&after_ret);
        zend_call_method_with_1_params(Z_OBJ(instance), Z_OBJCE(instance),
                                       NULL, "after", &after_ret, &ctx_zval);
        zval_ptr_dtor(&after_ret);
        zval_ptr_dtor(&instance);

        if (EG(exception)) {
            if (!in_flight) {
                break;
            }
            if (oxphp_dec_is_exit(EG(exception))) {
                rec->set_aside = NULL;
                OBJ_RELEASE(in_flight);
                in_flight = NULL;
                break;
            }
            oxphp_dec_drop_raised();
            frame->opline = frame_opline;
            EG(opline_before_exception) = frame_throw_opline;
        }
    }

    zval_ptr_dtor(&ctx_zval);

    if (in_flight) {
        /* The context's release above is user code too: the destructor of an
         * object an after() put into one of its properties. */
        if (EG(exception)) {
            if (oxphp_dec_is_exit(EG(exception))) {
                rec->set_aside = NULL;
                OBJ_RELEASE(in_flight);
                return;
            }
            oxphp_dec_drop_raised();
            frame->opline = frame_opline;
            EG(opline_before_exception) = frame_throw_opline;
        }
        rec->set_aside = NULL;
        EG(exception) = in_flight;
    }
}

/* Ends the call `rec`, the newest on `stack`. */
static void oxphp_dec_finish(oxphp_dec_stack *stack, oxphp_dec_frame *rec, zval *retval)
{
    uint32_t index = stack->depth;
    uint64_t elapsed_ns = oxphp_dec_now_ns() - rec->timestamp_ns;
    /* exit() and a fiber ended while suspended unwind the frame with an engine
     * object that is not a Throwable (UnwindExit, GracefulExit), and the call
     * counts as finished. A memory_limit overrun unwinds it with UnwindExit too,
     * and ZEND_HAS_OOM() tells the two apart. That state belongs to the thread,
     * not to the call: while it is set, any such unwind counts as failed.
     * SYNC: php-src/Zend/zend_alloc.c zend_handle_delayed_oom() */
    zend_object *ex = EG(exception);
    int success = !ex || (oxphp_dec_is_exit(ex) && !ZEND_HAS_OOM());

    oxphp_dec_end_rust(rec, elapsed_ns, success, ex);
    /* A fatal in after() leaves this record in place, to be ended again as an
     * abandoned one. */
    rec->rust_begun = 0;

    oxphp_decorator_dispatch_after(rec, !ex ? retval : NULL);

    oxphp_dec_orphan(rec);
    stack->depth = index - 1;
}

/* Runs before() of the function `frame` is a call of. False when the call is
 * refused, with the exception thrown and the call ended. */
static bool oxphp_dec_begin(zend_execute_data *frame, uintptr_t fn_id)
{
    zend_executor_globals *eg = OXPHP_DEC_EG();
    oxphp_dec_stack *stack = oxphp_dec_stack_current(eg, true);
    if (UNEXPECTED(stack == NULL)) {
        return true;
    }
    if (stack->depth >= OXPHP_DEC_FRAMES_MAX) {
        zend_throw_exception_ex(oxphp_decorator_stack_overflow_ce, 0,
            "Decorator context stack overflow: more than %d levels of "
            "nested decorated calls", OXPHP_DEC_FRAMES_MAX);
        return false;
    }

    zend_function *func = frame->func;
    oxphp_dec_frame *rec = oxphp_dec_push(stack);
    rec->execute_data = frame;
    rec->stack_id = stack->id;
    rec->call = ++stack->calls;
    rec->fn_id = fn_id;
    rec->target = ZSTR_VAL(func->common.function_name);
    rec->class_name = func->common.scope ? ZSTR_VAL(func->common.scope->name) : NULL;
    rec->object_id = (Z_TYPE(frame->This) == IS_OBJECT) ? Z_OBJ(frame->This)->handle : 0;
    rec->php_done = 0;
    rec->php_skipped[0] = 0;
    rec->php_skipped[1] = 0;
    rec->rust_begun = 0;
    rec->set_aside = NULL;
    rec->timestamp_ns = oxphp_dec_now_ns();

    oxphp_decorator_begin_fn_t begin_fn = oxphp_bridge_get_decorator_begin();
    if (begin_fn) {
        int action = begin_fn(rec->fn_id, rec->target, rec->class_name,
                              rec->object_id, rec->timestamp_ns,
                              rec->rust_tokens, OXPHP_DECORATOR_RUST_MAX, &rec->rust_begun);
        if (action != 0) {
            size_t reason_len;
            const char *reason = oxphp_bridge_get_decorator_reject_reason(&reason_len);
            zend_throw_exception(oxphp_decorator_rejected_ce,
                reason_len > 0 ? reason : "Decorator rejected", 0);
            oxphp_bridge_clear_decorator_reject_reason();
            oxphp_dec_finish(stack, rec, NULL);
            return false;
        }
    }

    oxphp_php_dec_count_fn_t count_fn = oxphp_bridge_get_php_decorator_count();
    oxphp_php_dec_class_fn_t class_fn = oxphp_bridge_get_php_decorator_class();
    if (!count_fn || !class_fn) {
        return true;
    }
    uint32_t php_count = count_fn(rec->fn_id);
    for (uint32_t i = 0; i < php_count; i++) {
        const char *cls = class_fn(rec->fn_id, i);
        zval *dec_instance = cls ? oxphp_get_cached_decorator(cls, rec->fn_id, func, i) : NULL;
        if (!dec_instance) {
            if (EG(exception)) {
                /* Creating it threw (an autoloader, the constructor) or exited:
                 * this decorator never ran before(). */
                break;
            }
            rec->php_skipped[i / 64] |= UINT64_C(1) << (i % 64);
            rec->php_done = i + 1;
            continue;
        }

        /* before() below runs arbitrary PHP that may instantiate more
         * decorators and resize decorator_instance_cache_ht, which
         * reallocates its arData and invalidates this bucket pointer.
         * Hold an owned copy (refcount-bumped) so the instance survives
         * a resize for the duration of the call. */
        zval dec_local;
        ZVAL_COPY(&dec_local, dec_instance);

        zval ctx_zval;
        oxphp_create_decorator_context(&ctx_zval, rec, 0, NULL);

        zval retval;
        ZVAL_UNDEF(&retval);
        zend_call_method_with_1_params(
            Z_OBJ_P(&dec_local), Z_OBJCE_P(&dec_local),
            NULL, "before", &retval, &ctx_zval);
        zval_ptr_dtor(&retval);
        zval_ptr_dtor(&ctx_zval);
        zval_ptr_dtor(&dec_local);

        if (EG(exception)) {
            break;
        }
        rec->php_done = i + 1;
    }

    if (EG(exception)) {
        /* Refused by a before() that threw or by creating a decorator: the
         * decorators whose before() ran get after() as cleanup. */
        oxphp_dec_finish(stack, rec, NULL);
        return false;
    }
    return true;
}

/* Ends the call open on `frame`, if there is one: a call past the nesting limit,
 * a refused one, one a bailout abandoned and a generator between two resumes
 * have none. */
static void oxphp_dec_end(zend_execute_data *frame, zval *retval)
{
    oxphp_dec_stack *stack = oxphp_dec_stack_current(OXPHP_DEC_EG(), false);
    if (stack == NULL) {
        return;
    }
    /* Newest first. Records above this call's are of calls that get no end of
     * their own: a bailout went past them. */
    for (uint32_t index = stack->depth; index > 0; index--) {
        oxphp_dec_frame *rec = oxphp_dec_frame_at(stack, index - 1);
        if (rec->execute_data == frame) {
            oxphp_dec_drop_above(stack, index);
            oxphp_dec_finish(stack, rec, retval);
            return;
        }
    }
}

/* ── What the compiler inserts ──
 * oxphp_dec_ast_process() rewrites the body of every function that can turn out
 * to be decorated to
 *
 *     switch (\oxphp_decorator_enter()) { default: BODY }
 *
 * enter() runs before() and returns a guard object, null for a function with no
 * decorators. The subject of a switch lives in a temporary the engine frees on
 * every way out of the body: ahead of each return, when an exception, an exit()
 * or a destroyed fiber unwinds the frame. Freeing the guard ends the call. As
 * the first thing in the function, outside any try of BODY, enter() refuses the
 * call by throwing. All of them do nothing in a function with no decorators. A
 * script that calls one by name in a decorated function acts on that function's
 * own call: another before(), or an after() too early. */

static zend_object_handlers oxphp_dec_guard_handlers;

typedef struct {
    zend_object std;
    zend_execute_data *frame;
} oxphp_dec_guard;

/* An exception after() throws at a yield is for whoever resumed the generator,
 * but is thrown inside the body, where a try around the yield would catch it.
 * A GracefulExit goes through the body in its place: no catch matches it, and
 * `finally` blocks run (zend_dispatch_try_catch_finally_helper, 8.4.29, 8.5.14,
 * 8.6.1). It owns the exception, which is released with it where a `finally`
 * replaces it, and which oxphp_dec_exception_restore() puts back. */
static void oxphp_dec_exception_past_body(void)
{
    zend_object *ex = EG(exception);
    if (EXPECTED(ex == NULL) || oxphp_dec_is_exit(ex)) {
        return;
    }
    zval zv;
    ZVAL_OBJ(&zv, ex);
    EG(exception) = zend_create_graceful_exit();
    EG(exception)->properties = zend_new_array(1);
    zend_hash_next_index_insert_new(EG(exception)->properties, &zv);
}

/* The engine's own GracefulExit, of a destroyed fiber, has no properties. */
static void oxphp_dec_exception_restore(void)
{
    zend_object *exit = EG(exception);
    if (exit == NULL || !zend_is_graceful_exit(exit) || exit->properties == NULL) {
        return;
    }
    EG(exception) = Z_OBJ_P(zend_hash_index_find(exit->properties, 0));
    GC_ADDREF(EG(exception));
    OBJ_RELEASE(exit);
}

/* The value the frame is about to return. A return frees the subjects of the
 * switches around it once its value is computed and checked, right before the
 * RETURN (zend_compile_return(), 8.4.29, 8.5.14, 8.6.1); a function that
 * returns by reference checks the type again in between. The JIT can keep a
 * temporary in a register for a RETURN and leave its slot in the frame stale:
 * oxphp_dec_rewrite() makes the value the result of a call, which is written
 * there. A RETURN_BY_REF takes none from a register
 * (zend_jit_opline_supports_reg(), 8.4.29, 8.5.14, 8.6.1). */
static zval *oxphp_dec_pending_return(const zend_execute_data *frame, zval *null_zv)
{
    const zend_op_array *op_array = &frame->func->op_array;
    const zend_op *op = frame->opline;
    if (op < op_array->opcodes || op >= op_array->opcodes + op_array->last || op->opcode != ZEND_FREE) {
        return NULL;
    }
    op++;
    /* Ahead of the return a body ends with: under declare(ticks), and where a
     * debugger asked for it, in this order (zend_compile_stmt() and
     * zend_compile_func_decl_ex(), 8.4.29, 8.5.14, 8.6.1). */
    if (op->opcode == ZEND_TICKS) {
        op++;
    }
    if (op->opcode == ZEND_EXT_STMT) {
        op++;
    }
    if (op->opcode == ZEND_VERIFY_RETURN_TYPE && op->op1_type != IS_UNUSED) {
        op++;
    }
    if (op->opcode != ZEND_RETURN && op->opcode != ZEND_RETURN_BY_REF
            && op->opcode != ZEND_GENERATOR_RETURN) {
        return NULL;
    }
    if (op->op1_type == IS_CONST) {
        return RT_CONSTANT(op, op->op1);
    }
    zval *value = ZEND_CALL_VAR(frame, op->op1.var);
    ZVAL_DEREF(value);
    if (Z_TYPE_P(value) == IS_UNDEF) {
        ZVAL_NULL(null_zv);
        return null_zv;
    }
    return value;
}

/* In free_obj, not in a destructor: a fatal error in one request of a worker
 * marks every object on the thread as destructed (php_error_cb(), 8.4.29,
 * 8.5.14, 8.6.1), the guards of the other requests' calls among them, and those
 * calls still return. */
static void oxphp_dec_guard_free(zend_object *obj)
{
    oxphp_dec_guard *guard = (oxphp_dec_guard *)obj;
    zval null_zv;
    /* Anywhere else the frame is not leaving: the engine is freeing what is left
     * of a request. */
    if (guard->frame != NULL && EG(current_execute_data) == guard->frame) {
        zend_execute_data *frame = guard->frame;
        guard->frame = NULL;
        oxphp_dec_exception_restore();
        oxphp_dec_end(frame, EG(exception) ? NULL : oxphp_dec_pending_return(frame, &null_zv));
    }
    zend_object_std_dtor(obj);
}

/* The id of the decorators of the function `frame` is a call of, or 0. `own`
 * matters to the first lookup only, which is enter()'s. */
static zend_always_inline uintptr_t oxphp_dec_decorated(const zend_execute_data *frame, bool own)
{
    return EXPECTED(frame != NULL && frame->func != NULL && ZEND_USER_CODE(frame->func->type))
        ? oxphp_dec_fn_id(frame->func, own) : 0;
}

static zend_always_inline void oxphp_dec_enter(zend_execute_data *frame, bool own, zval *return_value)
{
    uintptr_t fn_id = oxphp_dec_decorated(frame, own);
    if (EXPECTED(fn_id == 0)) {
        return;
    }
    if (!oxphp_dec_begin(frame, fn_id)) {
        return;
    }
    oxphp_dec_guard *guard = emalloc(sizeof(oxphp_dec_guard));
    zend_object_std_init(&guard->std, zend_standard_class_def);
    guard->std.handlers = &oxphp_dec_guard_handlers;
    guard->frame = frame;
    ZVAL_OBJ(return_value, &guard->std);
}

/* For a call that ends other than by freeing its guard. A backtrace taken in
 * after() holds the guard as an argument of leave(), and can let go of it under
 * another call whose frame has the same address. */
static zend_always_inline void oxphp_dec_guard_done(zval *guard)
{
    if (Z_TYPE_P(guard) == IS_OBJECT && Z_OBJ_HT_P(guard) == &oxphp_dec_guard_handlers) {
        ((oxphp_dec_guard *)Z_OBJ_P(guard))->frame = NULL;
    }
}

/* Checks and converts what an arrow function returns against its return type, as
 * ZEND_VERIFY_RETURN_TYPE does. The engine's own check comes after leave(), too
 * late for after(), and finds nothing left to do. False with an exception
 * thrown. */
static bool oxphp_dec_check_return_type(zend_execute_data *frame, zval *result)
{
    zend_function *func = frame->func;
    if (!(func->common.fn_flags & ZEND_ACC_HAS_RETURN_TYPE) || (func->common.fn_flags & ZEND_ACC_GENERATOR)) {
        return true;
    }
    zend_type *type = &(func->common.arg_info - 1)->type;
    zend_reference *ref = Z_ISREF_P(result) ? Z_REF_P(result) : NULL;
    ZVAL_DEREF(result);
    if (EXPECTED(ZEND_TYPE_CONTAINS_CODE(*type, Z_TYPE_P(result)))) {
        return true;
    }
    /* `static` and strict_types are taken from the current frame, which is
     * leave()'s own where the call is not frameless. */
    zend_execute_data *current = EG(current_execute_data);
    EG(current_execute_data) = frame;
    if (ZEND_TYPE_CONTAINS_CODE(*type, IS_NEVER)) {
        zend_verify_never_error(func);
    } else {
#if PHP_VERSION_ID < 80500
        /* A slot for each class the type names, required in a release build
         * (HAVE_CACHE_SLOT, zend_execute.c, 8.4.29). */
        uint32_t classes = 1;
        if (ZEND_TYPE_HAS_LIST(*type)) {
            zend_type *part;
            classes = 0;
            ZEND_TYPE_LIST_FOREACH(ZEND_TYPE_LIST(*type), part) {
                classes += ZEND_TYPE_HAS_LIST(*part) ? ZEND_TYPE_LIST(*part)->num_types : 1;
            } ZEND_TYPE_LIST_FOREACH_END();
        }
        void **slots = ecalloc(classes, sizeof(void *));
        const bool valid = zend_check_user_type_slow(type, result, ref, slots, true);
        efree(slots);
#else
        const bool valid = zend_check_user_type_slow(type, result, ref, true);
#endif
        if (!valid) {
            zend_verify_return_error(func, result);
        }
    }
    EG(current_execute_data) = current;
    return EG(exception) == NULL;
}

/* An arrow function's body is an expression: `fn() => EXPR` becomes
 * `fn() => \oxphp_decorator_leave(\oxphp_decorator_enter(), EXPR)`. The first
 * argument is held, and freed when EXPR throws, as a switch's subject is. */
static zend_always_inline void oxphp_dec_leave(zend_execute_data *frame, zval *guard, zval *value, zval *return_value)
{
    oxphp_dec_guard_done(guard);
    ZVAL_COPY_DEREF(return_value, value);
    if (UNEXPECTED(oxphp_dec_decorated(frame, false) != 0)) {
        oxphp_dec_end(frame, oxphp_dec_check_return_type(frame, return_value) ? return_value : NULL);
    }
}

/* In a generator each resume is a call. `yield VALUE` becomes
 * `\oxphp_decorator_resume(yield \oxphp_decorator_suspend(VALUE))`: suspend()
 * ends the call with the value as its result, resume() begins the next one, and
 * refuses it by throwing where the generator is paused. A `yield from` has no
 * result of its own. An exception that leaves the yield, from Generator::throw()
 * or from what a `yield from` reads, skips resume(): what the body then runs, up
 * to its next yield, is part of no call. */
static zend_always_inline void oxphp_dec_suspend(zend_execute_data *frame, zval *value, zval *return_value)
{
    ZVAL_COPY_DEREF(return_value, value);
    if (UNEXPECTED(oxphp_dec_decorated(frame, false) != 0)) {
        const zend_op *next = frame->opline + 1;
        /* After an ordinary call, where a debugger asked for it. */
        if (next->opcode == ZEND_EXT_FCALL_END) {
            next++;
        }
        oxphp_dec_end(frame, next->opcode == ZEND_YIELD_FROM ? NULL : return_value);
        oxphp_dec_exception_past_body();
    }
}

static zend_always_inline void oxphp_dec_resume(zend_execute_data *frame, zval *value, zval *return_value)
{
    ZVAL_COPY_DEREF(return_value, value);
    uintptr_t fn_id = oxphp_dec_decorated(frame, false);
    if (UNEXPECTED(fn_id != 0)) {
        oxphp_dec_begin(frame, fn_id);
    }
}

/* Frameless (8.4+): the VM calls the handler with no frame of its own, which
 * keeps an undecorated candidate cheap. Where an extension has replaced
 * zend_execute_internal, the compiler emits an ordinary call instead
 * (find_frameless_function_info(), 8.4.29, 8.5.14, 8.6.1). */
ZEND_FRAMELESS_FUNCTION(oxphp_decorator_enter, 0)
{
    oxphp_dec_enter(EG(current_execute_data), false, return_value);
}

/* For a closure not declared in a class that decorates its methods: bound to
 * such a class, it does not become one of them. */
ZEND_FRAMELESS_FUNCTION(oxphp_decorator_enter_own, 0)
{
    oxphp_dec_enter(EG(current_execute_data), true, return_value);
}

ZEND_FRAMELESS_FUNCTION(oxphp_decorator_leave, 2)
{
    oxphp_dec_leave(EG(current_execute_data), arg1, arg2, return_value);
}

/* `return EXPR` becomes `return \oxphp_decorator_copy(EXPR)`: after() runs before
 * the RETURN reads its operand, and can change what a reference holds (the
 * compiler does the same ahead of a finally, zend_compile_return()); and see
 * oxphp_dec_pending_return(). */
ZEND_FRAMELESS_FUNCTION(oxphp_decorator_copy, 1)
{
    ZVAL_COPY_DEREF(return_value, arg1);
}

ZEND_FRAMELESS_FUNCTION(oxphp_decorator_suspend, 1)
{
    oxphp_dec_suspend(EG(current_execute_data), arg1, return_value);
}

/* No return type: OPcache infers the type of a call's result from it. */
ZEND_BEGIN_ARG_INFO_EX(arginfo_oxphp_decorator_enter, 0, 0, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_INFO_EX(arginfo_oxphp_decorator_leave, 0, 0, 2)
    ZEND_ARG_INFO(0, guard)
    ZEND_ARG_INFO(0, value)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_INFO_EX(arginfo_oxphp_decorator_value, 0, 0, 1)
    ZEND_ARG_INFO(0, value)
ZEND_END_ARG_INFO()

/* For functions that return, and generators that yield, by reference. */
ZEND_BEGIN_ARG_INFO_EX(arginfo_oxphp_decorator_leave_ref, 0, 1, 2)
    ZEND_ARG_INFO(0, guard)
    ZEND_ARG_INFO(ZEND_SEND_PREFER_REF, value)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_INFO_EX(arginfo_oxphp_decorator_suspend_ref, 0, 1, 0)
    ZEND_ARG_INFO(ZEND_SEND_PREFER_REF, value)
ZEND_END_ARG_INFO()

PHP_FUNCTION(oxphp_decorator_enter)
{
    ZEND_PARSE_PARAMETERS_NONE();
    oxphp_dec_enter(EX(prev_execute_data), false, return_value);
}

PHP_FUNCTION(oxphp_decorator_enter_own)
{
    ZEND_PARSE_PARAMETERS_NONE();
    oxphp_dec_enter(EX(prev_execute_data), true, return_value);
}

PHP_FUNCTION(oxphp_decorator_leave)
{
    zval *guard, *value;
    ZEND_PARSE_PARAMETERS_START(2, 2)
        Z_PARAM_ZVAL(guard)
        Z_PARAM_ZVAL(value)
    ZEND_PARSE_PARAMETERS_END();
    oxphp_dec_leave(EX(prev_execute_data), guard, value, return_value);
}

PHP_FUNCTION(oxphp_decorator_copy)
{
    zval *value;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ZVAL(value)
    ZEND_PARSE_PARAMETERS_END();
    ZVAL_COPY_DEREF(return_value, value);
}

PHP_FUNCTION(oxphp_decorator_suspend)
{
    zval *value;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ZVAL(value)
    ZEND_PARSE_PARAMETERS_END();
    oxphp_dec_suspend(EX(prev_execute_data), value, return_value);
}

/* Never frameless: that would make the result a temporary, and an argument
 * `f(yield)` for a by-reference parameter an Error where a yield, as any call,
 * gets a notice (zend_compile_args(), 8.4.29, 8.5.14, 8.6.1). */
PHP_FUNCTION(oxphp_decorator_resume)
{
    zval *value;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ZVAL(value)
    ZEND_PARSE_PARAMETERS_END();
    oxphp_dec_resume(EX(prev_execute_data), value, return_value);
}

/* The reference itself goes through, where there is one: the opcode the result
 * goes to gives its own notice where there is not. */
static void oxphp_dec_end_by_ref(zend_execute_data *frame, zval *value, zval *return_value)
{
    ZVAL_COPY(return_value, value);
    if (oxphp_dec_decorated(frame, false) != 0) {
        const bool valid = oxphp_dec_check_return_type(frame, return_value);
        zval *result = return_value;
        ZVAL_DEREF(result);
        oxphp_dec_end(frame, valid ? result : NULL);
    }
}

PHP_FUNCTION(oxphp_decorator_leave_ref)
{
    zval *guard, *value;
    ZEND_PARSE_PARAMETERS_START(2, 2)
        Z_PARAM_ZVAL(guard)
        Z_PARAM_ZVAL(value)
    ZEND_PARSE_PARAMETERS_END();
    oxphp_dec_guard_done(guard);
    oxphp_dec_end_by_ref(EX(prev_execute_data), value, return_value);
}

/* With no argument for a `yield` of nothing, which gives no notice. */
PHP_FUNCTION(oxphp_decorator_suspend_ref)
{
    zval *value = NULL;
    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_ZVAL(value)
    ZEND_PARSE_PARAMETERS_END();
    zval nothing;
    ZVAL_UNDEF(&nothing);
    if (value == NULL) {
        ZVAL_NEW_EMPTY_REF(&nothing);
        ZVAL_NULL(Z_REFVAL(nothing));
        value = &nothing;
    }
    oxphp_dec_end_by_ref(EX(prev_execute_data), value, return_value);
    oxphp_dec_exception_past_body();
    zval_ptr_dtor(&nothing);
}

static const zend_frameless_function_info oxphp_dec_flf_enter[] = {
    { ZEND_FRAMELESS_FUNCTION_NAME(oxphp_decorator_enter, 0), 0 }, { 0 }
};
static const zend_frameless_function_info oxphp_dec_flf_enter_own[] = {
    { ZEND_FRAMELESS_FUNCTION_NAME(oxphp_decorator_enter_own, 0), 0 }, { 0 }
};
static const zend_frameless_function_info oxphp_dec_flf_leave[] = {
    { ZEND_FRAMELESS_FUNCTION_NAME(oxphp_decorator_leave, 2), 2 }, { 0 }
};
static const zend_frameless_function_info oxphp_dec_flf_copy[] = {
    { ZEND_FRAMELESS_FUNCTION_NAME(oxphp_decorator_copy, 1), 1 }, { 0 }
};
static const zend_frameless_function_info oxphp_dec_flf_suspend[] = {
    { ZEND_FRAMELESS_FUNCTION_NAME(oxphp_decorator_suspend, 1), 1 }, { 0 }
};

static zend_ast_process_t oxphp_dec_prev_ast_process = NULL;

/* Where in a file oxphp_dec_walk() is. */
typedef struct {
    /* Methods here can be decorated through the attributes of their class. */
    bool in_decorated_class;
    /* The property whose hooks are being visited. */
    zend_string *property;
    /* The statements of the file. */
    zend_ast *file;
} oxphp_dec_scope;

/* The compiler's own check, with its message (zend_check_stack_limit(), 8.4.29,
 * 8.5.14, 8.6.1). It comes too late: the hook runs first, and an expression too
 * deep for the stack would end the process here. */
static zend_always_inline void oxphp_dec_check_stack(zend_ast *ast)
{
#ifdef ZEND_CHECK_STACK_LIMIT
    if (UNEXPECTED(zend_call_stack_overflowed(EG(stack_limit)))) {
        CG(zend_lineno) = zend_ast_get_lineno(ast);
        const uintptr_t base = (uintptr_t)EG(stack_base), limit = (uintptr_t)EG(stack_limit);
        zend_error_noreturn(E_COMPILE_ERROR,
            "Maximum call stack size of %zu bytes (zend.max_allowed_stack_size - zend.reserved_stack_size) "
            "reached during compilation. Try splitting expression", (size_t)(base > limit ? base - limit : 0));
    }
#endif
}

static zend_ast *oxphp_dec_str_ast(const char *str, zend_ast_attr attr)
{
    zval zv;
    ZVAL_STRING(&zv, str);
    return zend_ast_create_zval_ex(&zv, attr);
}

static zend_ast *oxphp_dec_call_ast(const char *name, zend_ast *arg1, zend_ast *arg2)
{
    zend_ast *args = arg2 ? zend_ast_create_list(2, ZEND_AST_ARG_LIST, arg1, arg2)
        : arg1 ? zend_ast_create_list(1, ZEND_AST_ARG_LIST, arg1)
        : zend_ast_create_list(0, ZEND_AST_ARG_LIST);
    return zend_ast_create(ZEND_AST_CALL, oxphp_dec_str_ast(name, ZEND_NAME_FQ), args);
}

/* What the namespaces and the imports of a file make of one unqualified name. */
typedef struct {
    zend_string *name;
    uint32_t namespaces;
    bool namespaced;
    bool imported;
    bool taken;
} oxphp_dec_import;

static void oxphp_dec_find_import(zend_ast *statements, oxphp_dec_import *import)
{
    if (statements == NULL || statements->kind != ZEND_AST_STMT_LIST) {
        return;
    }
    const zend_ast_list *list = zend_ast_get_list(statements);
    for (uint32_t i = 0; i < list->children; i++) {
        zend_ast *ast = list->child[i];
        if (ast == NULL) {
            continue;
        }
        if (ast->kind == ZEND_AST_NAMESPACE) {
            import->namespaces++;
            import->namespaced |= ast->child[0] != NULL;
            oxphp_dec_find_import(ast->child[1], import);
            continue;
        }
        const bool group = ast->kind == ZEND_AST_GROUP_USE;
        if (!group && ast->kind != ZEND_AST_USE) {
            continue;
        }
        const zend_ast_list *uses = zend_ast_get_list(group ? ast->child[1] : ast);
        for (uint32_t u = 0; u < uses->children; u++) {
            const zend_ast *use = uses->child[u];
            const zend_ast_attr type = ast->attr ? ast->attr : use->attr;
            if (type != ZEND_SYMBOL_CLASS) {
                continue;
            }
            const zend_string *full = zend_ast_get_str(use->child[0]);
            const char *alias = ZSTR_VAL(use->child[1] ? zend_ast_get_str(use->child[1]) : full);
            const char *separator = strrchr(alias, '\\');
            if (strcasecmp(separator ? separator + 1 : alias, ZSTR_VAL(import->name)) != 0) {
                continue;
            }
            if (!group && zend_string_equals_ci(full, import->name)) {
                import->imported = true;
            } else {
                import->taken = true;
            }
        }
    }
}

/* Whether an attribute's name is one of the engine's own. Names are not resolved
 * yet: an unqualified `Override` is the engine's when the file imports it, or
 * has no namespace. One the file could mean something else by is not. */
static bool oxphp_dec_is_engine_attribute(zend_ast *name, zend_ast *file)
{
    static const char *const engine[] = {
        "Attribute", "Override", "Deprecated", "ReturnTypeWillChange", "AllowDynamicProperties",
        "SensitiveParameter",
#if PHP_VERSION_ID >= 80500
        "NoDiscard", "DelayedTargetValidation",
#endif
    };
    bool known = false;
    for (size_t e = 0; !known && e < sizeof(engine) / sizeof(*engine); e++) {
        known = strcasecmp(ZSTR_VAL(zend_ast_get_str(name)), engine[e]) == 0;
    }
    if (!known || name->attr == ZEND_NAME_FQ) {
        return known;
    }
    if (name->attr != ZEND_NAME_NOT_FQ) {
        return false;
    }
    oxphp_dec_import import = { .name = zend_ast_get_str(name) };
    oxphp_dec_find_import(file, &import);
    return !import.taken && import.namespaces <= 1 && (import.imported || !import.namespaced);
}

/* Whether an attribute list names anything but the engine's own attributes. */
static bool oxphp_dec_attributes_candidate(zend_ast *attributes, zend_ast *file)
{
    if (attributes == NULL) {
        return false;
    }
    const zend_ast_list *groups = zend_ast_get_list(attributes);
    for (uint32_t g = 0; g < groups->children; g++) {
        const zend_ast_list *group = zend_ast_get_list(groups->child[g]);
        for (uint32_t i = 0; i < group->children; i++) {
            if (!oxphp_dec_is_engine_attribute(group->child[i]->child[0], file)) {
                return true;
            }
        }
    }
    return false;
}

/* Whether a returned value or a yielded key is a literal, which after() cannot
 * change and the compiler keeps out of the frame. */
static bool oxphp_dec_is_literal(const zend_ast *ast)
{
    if (ast->kind == ZEND_AST_ZVAL) {
        return true;
    }
    if (ast->kind != ZEND_AST_CONST) {
        return false;
    }
    zend_string *name = zend_ast_get_str(ast->child[0]);
    return zend_string_equals_literal_ci(name, "null") || zend_string_equals_literal_ci(name, "true")
        || zend_string_equals_literal_ci(name, "false");
}

/* What oxphp_dec_rewrite() is told of a body, and what it finds. */
typedef struct {
    /* Not where the function returns by reference. A generator returns by value
     * always: there `yields_by_ref` is what the flag means. */
    bool copy_returns;
    bool yields_by_ref;
    /* The loops and switches around the current node. */
    uint32_t loops;
    /* A `break` or `continue` leaves more of them than there are. */
    bool stray_jump;
} oxphp_dec_body;

/* Rewrites the yields and the returns of a body, not those of functions declared
 * in it. */
static void oxphp_dec_rewrite(zend_ast **ast_ptr, oxphp_dec_body *body)
{
    zend_ast *ast = *ast_ptr;
    if (ast == NULL || zend_ast_is_special(ast)) {
        return;
    }
    oxphp_dec_check_stack(ast);
#if PHP_VERSION_ID >= 80600
    if (ast->kind == ZEND_AST_CALLABLE_CONVERT) {
        oxphp_dec_rewrite(&((zend_ast_fcc *)ast)->args, body);
        return;
    }
#endif
    if (zend_ast_is_list(ast)) {
        zend_ast_list *list = zend_ast_get_list(ast);
        for (uint32_t i = 0; i < list->children; i++) {
            oxphp_dec_rewrite(&list->child[i], body);
        }
        return;
    }
    if (ast->kind == ZEND_AST_BREAK || ast->kind == ZEND_AST_CONTINUE) {
        /* A level that is not a positive integer, the compiler rejects. */
        const zval *level = ast->child[0] && ast->child[0]->kind == ZEND_AST_ZVAL
            ? zend_ast_get_zval(ast->child[0]) : NULL;
        body->stray_jump |= (level && Z_TYPE_P(level) == IS_LONG ? Z_LVAL_P(level) : 1) > (zend_long)body->loops;
        return;
    }
    const bool loop = ast->kind == ZEND_AST_WHILE || ast->kind == ZEND_AST_DO_WHILE
        || ast->kind == ZEND_AST_FOR || ast->kind == ZEND_AST_FOREACH || ast->kind == ZEND_AST_SWITCH;
    zend_ast **copied = ast->kind == ZEND_AST_RETURN && body->copy_returns ? &ast->child[0]
        : ast->kind == ZEND_AST_YIELD ? &ast->child[1] : NULL;
    const bool copy = copied != NULL && *copied != NULL && !oxphp_dec_is_literal(*copied);
    uint32_t children = zend_ast_get_num_children(ast);
    body->loops += loop;
    for (uint32_t i = 0; i < children; i++) {
        oxphp_dec_rewrite(&ast->child[i], body);
    }
    body->loops -= loop;
    CG(zend_lineno) = zend_ast_get_lineno(ast);
    if (copy) {
        *copied = oxphp_dec_call_ast("oxphp_decorator_copy", *copied, NULL);
    }
    if (ast->kind != ZEND_AST_YIELD && ast->kind != ZEND_AST_YIELD_FROM) {
        return;
    }
    zend_ast *value = ast->child[0];
    const bool by_ref = body->yields_by_ref && ast->kind == ZEND_AST_YIELD;
    if (value == NULL && !by_ref) {
        zval null_zv;
        ZVAL_NULL(&null_zv);
        value = zend_ast_create_zval(&null_zv);
    }
    ast->child[0] = oxphp_dec_call_ast(
        by_ref ? "oxphp_decorator_suspend_ref" : "oxphp_decorator_suspend", value, NULL);
    *ast_ptr = oxphp_dec_call_ast("oxphp_decorator_resume", ast, NULL);
}

static void oxphp_dec_wrap(zend_ast_decl *decl, const oxphp_dec_scope *scope)
{
    zend_ast *body = decl->child[2];
    if (body == NULL) {
        return;
    }
    const uint32_t lineno = CG(zend_lineno);
    const bool by_ref = decl->flags & ZEND_ACC_RETURN_REFERENCE;
    const bool generator = decl->flags & ZEND_ACC_GENERATOR;
    oxphp_dec_body found = { .copy_returns = generator || !by_ref, .yields_by_ref = by_ref };

    CG(zend_lineno) = decl->start_lineno;
    const bool closure = decl->kind == ZEND_AST_CLOSURE || decl->kind == ZEND_AST_ARROW_FUNC;
    zend_ast *enter = oxphp_dec_call_ast(closure && !scope->in_decorated_class
        ? "oxphp_decorator_enter_own" : "oxphp_decorator_enter", NULL, NULL);

    if (decl->kind == ZEND_AST_ARROW_FUNC) {
        oxphp_dec_rewrite(&body, &found);
        decl->child[2] = oxphp_dec_call_ast(by_ref && !generator
            ? "oxphp_decorator_leave_ref" : "oxphp_decorator_leave", enter, body);
        CG(zend_lineno) = lineno;
        return;
    }

    if (body->kind == ZEND_AST_PROPERTY_HOOK_SHORT_BODY) {
        /* The statement the compiler makes of it (zend_compile_property_hooks(),
         * 8.4.29, 8.5.14, 8.6.1). A name it does not know, it rejects. */
        CG(zend_lineno) = zend_ast_get_lineno(body);
        if (zend_string_equals_literal_ci(decl->name, "get")) {
            body = zend_ast_create(ZEND_AST_RETURN, body->child[0]);
        } else if (zend_string_equals_literal_ci(decl->name, "set") && scope->property) {
            body = zend_ast_create(ZEND_AST_ASSIGN,
                zend_ast_create(ZEND_AST_PROP,
                    zend_ast_create(ZEND_AST_VAR, oxphp_dec_str_ast("this", 0)),
                    zend_ast_create_zval_from_str(zend_string_copy(scope->property))),
                body->child[0]);
        } else {
            CG(zend_lineno) = lineno;
            return;
        }
        body = zend_ast_create_list(1, ZEND_AST_STMT_LIST, body);
        CG(zend_lineno) = decl->start_lineno;
    }
    oxphp_dec_rewrite(&body, &found);
    if (found.stray_jump) {
        /* It would find the switch below, and leave the function. Without that
         * switch the compiler rejects it. */
        CG(zend_lineno) = lineno;
        return;
    }
    CG(zend_lineno) = decl->start_lineno;
    if (by_ref && !generator) {
        /* A return by reference holds a pointer into the variable it returns
         * from, which after() can reallocate. Inside a try with a finally the
         * compiler makes a reference of it first (zend_compile_return()). */
        body = zend_ast_create(ZEND_AST_TRY, body, zend_ast_create_list(0, ZEND_AST_CATCH_LIST),
                               zend_ast_create_list(0, ZEND_AST_STMT_LIST));
    }
    if (zend_execute_internal) {
        /* An ordinary call then, not a frameless one. OPcache lets go of its
         * result at once where the FREE is in the same block of a body that has
         * no branch (zend_optimize_block(), 8.4.29, 8.5.14, 8.6.1), and after()
         * would run ahead of BODY: `?? null` puts a branch between them. */
        zval null_zv;
        ZVAL_NULL(&null_zv);
        enter = zend_ast_create(ZEND_AST_COALESCE, enter, zend_ast_create_zval(&null_zv));
    }
    decl->child[2] = zend_ast_create_list(1, ZEND_AST_STMT_LIST,
        zend_ast_create(ZEND_AST_SWITCH, enter,
            zend_ast_create_list(1, ZEND_AST_SWITCH_LIST,
                zend_ast_create(ZEND_AST_SWITCH_CASE, NULL, body))));
    CG(zend_lineno) = lineno;
}

static void oxphp_dec_walk(zend_ast *ast, const oxphp_dec_scope *scope);

static void oxphp_dec_walk_children(zend_ast *ast, const oxphp_dec_scope *scope)
{
    uint32_t children = zend_ast_get_num_children(ast);
    for (uint32_t i = 0; i < children; i++) {
        oxphp_dec_walk(ast->child[i], scope);
    }
}

/* What changes the scope. Apart from oxphp_dec_walk() to keep the frame of that
 * one small, see there. */
static zend_never_inline void oxphp_dec_walk_scope(zend_ast *ast, oxphp_dec_scope scope)
{
    zend_ast_decl *decl = (zend_ast_decl *)ast;
    switch (ast->kind) {
        case ZEND_AST_PROP_ELEM:
            scope.property = zend_ast_get_str(ast->child[0]);
            oxphp_dec_walk_children(ast, &scope);
            return;
        case ZEND_AST_PARAM:
            scope.property = zend_ast_get_str(ast->child[1]);
            oxphp_dec_walk_children(ast, &scope);
            return;
        case ZEND_AST_CLASS:
            /* A trait's methods are compiled once, before it is known which
             * classes use them, and are decorated through those. */
            scope.in_decorated_class = (decl->flags & ZEND_ACC_TRAIT)
                || oxphp_dec_attributes_candidate(decl->child[3], scope.file);
            oxphp_dec_walk(decl->child[2], &scope);
            oxphp_dec_walk(decl->child[3], &scope);
            return;
        default:
            if (ast->kind == ZEND_AST_FUNC_DECL) {
                scope.in_decorated_class = false;
            }
            oxphp_dec_walk(decl->child[0], &scope);
            oxphp_dec_walk(decl->child[2], &scope);
            oxphp_dec_walk(decl->child[4], &scope);
            if (scope.in_decorated_class || oxphp_dec_attributes_candidate(decl->child[4], scope.file)) {
                oxphp_dec_wrap(decl, &scope);
            }
            return;
    }
}

/* Runs over all code, decorated or not. A level must take no more of the stack
 * than it does in the compiler, or code that compiles without this hook would
 * be refused with it. */
static void oxphp_dec_walk(zend_ast *ast, const oxphp_dec_scope *scope)
{
    if (ast == NULL) {
        return;
    }
    oxphp_dec_check_stack(ast);
    switch (ast->kind) {
        case ZEND_AST_CLASS:
        case ZEND_AST_FUNC_DECL:
        case ZEND_AST_CLOSURE:
        case ZEND_AST_METHOD:
        case ZEND_AST_ARROW_FUNC:
        case ZEND_AST_PROPERTY_HOOK:
        case ZEND_AST_PROP_ELEM:
        case ZEND_AST_PARAM:
            oxphp_dec_walk_scope(ast, *scope);
            return;
        default:
            break;
    }
    if (zend_ast_is_special(ast)) {
        return;
    }
#if PHP_VERSION_ID >= 80600
    /* A partial application, `f(ARG, ?)`: its arguments are not children. */
    if (ast->kind == ZEND_AST_CALLABLE_CONVERT) {
        oxphp_dec_walk(((zend_ast_fcc *)ast)->args, scope);
        return;
    }
#endif
    if (zend_ast_is_list(ast)) {
        zend_ast_list *list = zend_ast_get_list(ast);
        for (uint32_t i = 0; i < list->children; i++) {
            oxphp_dec_walk(list->child[i], scope);
        }
        return;
    }
    oxphp_dec_walk_children(ast, scope);
}

static void oxphp_dec_ast_process(zend_ast *ast)
{
    oxphp_dec_walk(ast, &(oxphp_dec_scope){ .file = ast });
    if (oxphp_dec_prev_ast_process) {
        oxphp_dec_prev_ast_process(ast);
    }
}
/* }}} */

/* Bridge-shaped adapter for the async driver's idle backoff (see
 * oxphp_bridge_set_async_io_backoff_fn). The budget is clamped rather than
 * cast: a value that overflowed a signed long would arm the backoff's timer
 * with a negative interval, which fails immediately and turns the driver's
 * backoff into a spin. One second is far beyond any sensible idle interval. */
static int oxphp_async_io_backoff_bridge(uint64_t ns) {
    const uint64_t max_backoff_ns = 1000000000ULL;
    if (ns > max_backoff_ns) ns = max_backoff_ns;

    return oxphp_async_sched_io_backoff((int64_t) ns) ? 1 : 0;
}

/* Longest await timeout, in seconds, that sets a deadline: 1e9 s, about 31.7
 * years. A longer one, INF included, waits without a limit. Kept equal to
 * AWAIT_TIMEOUT_MAX_SECS in src/async_types.rs, which applies the same rule
 * to the awaits Rust times. It also keeps the conversion below defined: a
 * double past UINT64_MAX cannot be cast to uint64_t, and 1e9 s in nanoseconds
 * leaves the sum with the current time far below it. */
#define OXPHP_AWAIT_TIMEOUT_MAX_S 1e9

/* Fiber-aware await helper. Called from Rust handler via FFI.
 * Returns: 0 = fiber handled it (retval populated), 1 = cannot park here (caller does blocking),
 *         -1 = error (exception details in bridge TLS), -2 = timeout,
 *         OXPHP_FIBER_UNWIND = go back to PHP (see it) */
int oxphp_fiber_suspend_for_await(int64_t promise_id, double timeout, void *retval) {
    /* Not where it can park — see oxphp_in_oxphp_fiber(). Returns this
     * function's own "not suspendable" code, not 0, which here means "done via
     * fiber": the caller does a blocking await. */
    if (!oxphp_fiber_can_park()) return 1;
    /* Out of memory — see oxphp_fiber_sleep_us. */
    if (oxphp_park_refused_for_oom()) return OXPHP_FIBER_UNWIND;
    /* A bailout held back for the plugin stub below (OXPHP_SHARED_RUN_GUARDED),
     * from something Rust released before this park. An await's own promise
     * cleanup returns before it gets here (bailout_held_back in
     * src/php/sapi.rs); this stops one from any other release. Parked, the
     * fiber would hand the thread to another request, whose next plugin call
     * would raise it. Unwound, the handler returns to the stub, which raises
     * it. Asked here and in the yield below, the two parks Rust reaches; the
     * other suspend points are reached from running PHP, where none is held
     * back, or, for Shared\Pool::acquire, through a guarded helper that
     * refuses while one is. */
    if (oxphp_bridge_deferred_bailout_pending()) return OXPHP_FIBER_UNWIND;

    oxphp_request_fiber *self = oxphp_current_fiber;
    self->suspend_reason = OXPHP_SUSPEND_AWAIT;
    self->suspend_data.promise_id = promise_id;

    /* Arm a per-call deadline so the scheduler can unwind this await if the
     * awaited promise does not settle in time. A timeout <= 0, NAN, or one
     * above OXPHP_AWAIT_TIMEOUT_MAX_S means "wait forever" (no deadline).
     * Without this the cooperative fiber path would ignore the timeout
     * entirely and block until the promise settles or the outer await budget
     * elapsed — losing the inner timeout in composition. */
    if (timeout > 0.0 && timeout <= OXPHP_AWAIT_TIMEOUT_MAX_S) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
        self->await_deadline_ns = now_ns + (uint64_t)(timeout * 1000000000.0);
    } else {
        self->await_deadline_ns = 0;
    }

    oxphp_current_fiber = NULL;
    if (oxphp_fiber_park(self) != 0) {
        /* Unwinding: an exception is already pending. Return to PHP without
         * adding one of our own so the VM tears the request down through the
         * loop's zend_try, which already recognises a graceful exit. */
        return OXPHP_FIBER_UNWIND;
    }
    /* --- RESUMED by scheduler when promise result is ready, when the task was
     * cancelled (awaiter gave up), or when the per-call deadline elapsed. Disarm
     * the deadline first; then unwind on cancel/timeout by signalling the caller
     * to throw instead of consuming a result. */
    self->await_deadline_ns = 0;
    /* Drain: bail uncatchably before touching the (unsettled) promise result. */
    if (self->drain_kill) {
        oxphp_fiber_drain_bail(self);
    }
    if (oxphp_fiber_take_cancel(self)) {
        return -3; /* cancelled */
    }
    if (self->timed_out) {
        self->timed_out = false;
        return -2; /* timed out */
    }

    int rc = oxphp_bridge_await_dispatch(promise_id, 0.0, (zval *)retval);
    return rc; /* 0, -1, -2 or OXPHP_FIBER_UNWIND, as above */
}

/* Cooperative yield: suspend the current task fiber for one scheduler cycle
 * (a ~1ms timer) so other fibers / nested tasks can make progress, then
 * resume. Used by the fiber-aware await_race / await_any poll loops to avoid
 * pinning the worker while waiting for one of several promises to settle.
 * Returns 1 if it suspended (in a fiber), 0 where it cannot park (caller falls
 * back to blocking), -3 if the task was cancelled while yielded,
 * OXPHP_FIBER_UNWIND to go back to PHP (see it). */
int oxphp_fiber_suspend_for_yield(void) {
    /* Not where it can park — see oxphp_in_oxphp_fiber(). The caller falls
     * back to blocking. */
    if (!oxphp_fiber_can_park()) return 0;
    /* Out of memory — see oxphp_fiber_sleep_us. */
    if (oxphp_park_refused_for_oom()) return OXPHP_FIBER_UNWIND;
    /* A bailout held back — see oxphp_fiber_suspend_for_await. */
    if (oxphp_bridge_deferred_bailout_pending()) return OXPHP_FIBER_UNWIND;

    oxphp_request_fiber *self = oxphp_current_fiber;
    uint64_t timer_id = oxphp_bridge_timer_register(1); /* ~1ms; resumed by tick */
    self->suspend_reason = OXPHP_SUSPEND_SLEEP;
    self->suspend_data.timer_id = timer_id;

    oxphp_current_fiber = NULL;
    if (oxphp_fiber_park(self) != 0) {
        /* Unwinding: an exception is already pending. Return to PHP without
         * adding one of our own so the VM tears the request down through the
         * loop's zend_try, which already recognises a graceful exit. */
        return OXPHP_FIBER_UNWIND;
    }
    /* --- RESUMED on the next scheduler tick once the timer expires --- */
    if (self->drain_kill) {
        oxphp_fiber_drain_bail(self);
    }
    if (oxphp_fiber_take_cancel(self)) {
        return -3; /* cancelled */
    }
    return 1;
}

/* ─── Request arginfo ────────────────────────────────────── */
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_method, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_path, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_fullUri, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_scheme, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_host, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_port, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_queryString, 0, 0, IS_STRING, 1)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_isSecure, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_isMethod, 0, 1, _IS_BOOL, 0)
    ZEND_ARG_TYPE_INFO(0, method, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_httpProtocol, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_httpProtocolVersion, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_query, 0, 0, IS_MIXED, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, key, IS_STRING, 1, "null")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, default, IS_MIXED, 0, "null")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_payload, 0, 0, IS_MIXED, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, key, IS_STRING, 1, "null")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, default, IS_MIXED, 0, "null")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_header, 0, 1, IS_STRING, 1)
    ZEND_ARG_TYPE_INFO(0, name, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, default, IS_STRING, 1, "null")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_headers, 0, 0, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_hasHeader, 0, 1, _IS_BOOL, 0)
    ZEND_ARG_TYPE_INFO(0, name, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_cookie, 0, 1, IS_STRING, 1)
    ZEND_ARG_TYPE_INFO(0, name, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, default, IS_STRING, 1, "null")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_cookies, 0, 0, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_body, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_contentType, 0, 0, IS_STRING, 1)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_ip, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_startTime, 0, 0, IS_MIXED, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, asFloat, _IS_BOOL, 0, "false")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_req_attributes, 0, 0,
    OxPHP\\Http\\AttributesInterface, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_req_session, 0, 0,
    OxPHP\\Http\\SessionInterface, 1)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_req_file, 0, 1,
    OxPHP\\Http\\UploadedFileInterface, 1)
    ZEND_ARG_TYPE_INFO(0, name, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_files, 0, 0, IS_ARRAY, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, name, IS_STRING, 1, "null")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_scriptName, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_scriptFilename, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_pathInfo, 0, 0, IS_STRING, 1)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_remotePort, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_req_deniedPattern, 0, 0, IS_STRING, 1)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_req_traceContext, 0, 0,
    OxPHP\\Http\\TraceContextInterface, 1)
ZEND_END_ARG_INFO()

/* ─── Request method entries ─────────────────────────────── */
static const zend_function_entry oxphp_http_request_methods[] = {
    ZEND_ME(OxPHP_Http_Request, method,              arginfo_req_method,              ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, path,                arginfo_req_path,                ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, fullUri,             arginfo_req_fullUri,             ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, scheme,              arginfo_req_scheme,              ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, host,                arginfo_req_host,                ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, port,                arginfo_req_port,                ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, queryString,         arginfo_req_queryString,         ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, isSecure,            arginfo_req_isSecure,            ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, isMethod,            arginfo_req_isMethod,            ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, httpProtocol,        arginfo_req_httpProtocol,        ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, httpProtocolVersion, arginfo_req_httpProtocolVersion, ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, query,               arginfo_req_query,               ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, payload,             arginfo_req_payload,             ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, header,              arginfo_req_header,              ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, headers,             arginfo_req_headers,             ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, hasHeader,           arginfo_req_hasHeader,           ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, cookie,              arginfo_req_cookie,              ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, cookies,             arginfo_req_cookies,             ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, body,                arginfo_req_body,                ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, contentType,         arginfo_req_contentType,         ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, ip,                  arginfo_req_ip,                  ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, startTime,           arginfo_req_startTime,           ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, attributes,          arginfo_req_attributes,          ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, session,             arginfo_req_session,             ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, file,                arginfo_req_file,                ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, files,               arginfo_req_files,               ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, scriptName,          arginfo_req_scriptName,          ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, scriptFilename,      arginfo_req_scriptFilename,      ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, pathInfo,            arginfo_req_pathInfo,            ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, remotePort,          arginfo_req_remotePort,          ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, deniedPattern,       arginfo_req_deniedPattern,       ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Request, traceContext,        arginfo_req_traceContext,        ZEND_ACC_PUBLIC)
    PHP_FE_END
};

/* ─── Attributes arginfo and method entries ────────────────── */

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_attr_get, 0, 1, IS_MIXED, 0)
    ZEND_ARG_TYPE_INFO(0, key, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, default, IS_MIXED, 0, "null")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_attr_set, 0, 2, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, key, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, value, IS_MIXED, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_attr_has, 0, 1, _IS_BOOL, 0)
    ZEND_ARG_TYPE_INFO(0, key, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_attr_remove, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, key, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_attr_all, 0, 0, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

static const zend_function_entry oxphp_http_attributes_methods[] = {
    ZEND_ME(OxPHP_Http_Attributes, get,    arginfo_attr_get,    ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Attributes, set,    arginfo_attr_set,    ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Attributes, has,    arginfo_attr_has,    ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Attributes, remove, arginfo_attr_remove, ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Attributes, all,    arginfo_attr_all,    ZEND_ACC_PUBLIC)
    PHP_FE_END
};

/* ─── Session arginfo and method entries ───────────────────── */

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_session_id, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_session_name, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

static const zend_function_entry oxphp_http_session_methods[] = {
    ZEND_ME(OxPHP_Http_Session, id,   arginfo_session_id,   ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Session, name, arginfo_session_name, ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Session, get,  arginfo_attr_get,     ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Session, has,  arginfo_attr_has,     ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_Session, all,  arginfo_attr_all,     ZEND_ACC_PUBLIC)
    PHP_FE_END
};

/* ─── UploadedFile arginfo and method entries ──────────────── */

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_uf_name, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_uf_clientType, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_uf_type, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_uf_size, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_uf_tmpPath, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_uf_error, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_uf_isValid, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_uf_moveTo, 0, 1, _IS_BOOL, 0)
    ZEND_ARG_TYPE_INFO(0, destination, IS_STRING, 0)
ZEND_END_ARG_INFO()

static const zend_function_entry oxphp_http_uploaded_file_methods[] = {
    ZEND_ME(OxPHP_Http_UploadedFile, name,       arginfo_uf_name,       ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_UploadedFile, clientType, arginfo_uf_clientType, ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_UploadedFile, type,       arginfo_uf_type,       ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_UploadedFile, size,       arginfo_uf_size,       ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_UploadedFile, tmpPath,    arginfo_uf_tmpPath,    ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_UploadedFile, error,      arginfo_uf_error,      ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_UploadedFile, isValid,    arginfo_uf_isValid,    ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_UploadedFile, moveTo,     arginfo_uf_moveTo,    ZEND_ACC_PUBLIC)
    PHP_FE_END
};

/* ─── TraceContext arginfo and method entries ──────────────── */

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_tc_traceId, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_tc_spanId, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_tc_parentSpanId, 0, 0, IS_STRING, 1)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_tc_traceparent, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

static const zend_function_entry oxphp_http_trace_context_methods[] = {
    ZEND_ME(OxPHP_Http_TraceContext, traceId,      arginfo_tc_traceId,      ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_TraceContext, spanId,       arginfo_tc_spanId,       ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_TraceContext, parentSpanId, arginfo_tc_parentSpanId, ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Http_TraceContext, traceparent,  arginfo_tc_traceparent,  ZEND_ACC_PUBLIC)
    PHP_FE_END
};

/* ─── Interface method entries ──────────────────────────── */

static const zend_function_entry oxphp_http_attributes_iface_methods[] = {
    ZEND_ABSTRACT_ME(AttributesInterface, get,    arginfo_attr_get)
    ZEND_ABSTRACT_ME(AttributesInterface, set,    arginfo_attr_set)
    ZEND_ABSTRACT_ME(AttributesInterface, has,    arginfo_attr_has)
    ZEND_ABSTRACT_ME(AttributesInterface, remove, arginfo_attr_remove)
    ZEND_ABSTRACT_ME(AttributesInterface, all,    arginfo_attr_all)
    PHP_FE_END
};

static const zend_function_entry oxphp_http_session_iface_methods[] = {
    ZEND_ABSTRACT_ME(SessionInterface, id,   arginfo_session_id)
    ZEND_ABSTRACT_ME(SessionInterface, name, arginfo_session_name)
    ZEND_ABSTRACT_ME(SessionInterface, get,  arginfo_attr_get)
    ZEND_ABSTRACT_ME(SessionInterface, has,  arginfo_attr_has)
    ZEND_ABSTRACT_ME(SessionInterface, all,  arginfo_attr_all)
    PHP_FE_END
};

static const zend_function_entry oxphp_http_uploaded_file_iface_methods[] = {
    ZEND_ABSTRACT_ME(UploadedFileInterface, name,       arginfo_uf_name)
    ZEND_ABSTRACT_ME(UploadedFileInterface, clientType, arginfo_uf_clientType)
    ZEND_ABSTRACT_ME(UploadedFileInterface, type,       arginfo_uf_type)
    ZEND_ABSTRACT_ME(UploadedFileInterface, size,       arginfo_uf_size)
    ZEND_ABSTRACT_ME(UploadedFileInterface, tmpPath,    arginfo_uf_tmpPath)
    ZEND_ABSTRACT_ME(UploadedFileInterface, error,      arginfo_uf_error)
    ZEND_ABSTRACT_ME(UploadedFileInterface, isValid,    arginfo_uf_isValid)
    ZEND_ABSTRACT_ME(UploadedFileInterface, moveTo,     arginfo_uf_moveTo)
    PHP_FE_END
};

static const zend_function_entry oxphp_http_trace_context_iface_methods[] = {
    ZEND_ABSTRACT_ME(TraceContextInterface, traceId,      arginfo_tc_traceId)
    ZEND_ABSTRACT_ME(TraceContextInterface, spanId,       arginfo_tc_spanId)
    ZEND_ABSTRACT_ME(TraceContextInterface, parentSpanId, arginfo_tc_parentSpanId)
    ZEND_ABSTRACT_ME(TraceContextInterface, traceparent,  arginfo_tc_traceparent)
    PHP_FE_END
};

static const zend_function_entry oxphp_http_request_iface_methods[] = {
    ZEND_ABSTRACT_ME(RequestInterface, method,              arginfo_req_method)
    ZEND_ABSTRACT_ME(RequestInterface, path,                arginfo_req_path)
    ZEND_ABSTRACT_ME(RequestInterface, fullUri,             arginfo_req_fullUri)
    ZEND_ABSTRACT_ME(RequestInterface, scheme,              arginfo_req_scheme)
    ZEND_ABSTRACT_ME(RequestInterface, host,                arginfo_req_host)
    ZEND_ABSTRACT_ME(RequestInterface, port,                arginfo_req_port)
    ZEND_ABSTRACT_ME(RequestInterface, queryString,         arginfo_req_queryString)
    ZEND_ABSTRACT_ME(RequestInterface, isSecure,            arginfo_req_isSecure)
    ZEND_ABSTRACT_ME(RequestInterface, isMethod,            arginfo_req_isMethod)
    ZEND_ABSTRACT_ME(RequestInterface, httpProtocol,        arginfo_req_httpProtocol)
    ZEND_ABSTRACT_ME(RequestInterface, httpProtocolVersion, arginfo_req_httpProtocolVersion)
    ZEND_ABSTRACT_ME(RequestInterface, query,               arginfo_req_query)
    ZEND_ABSTRACT_ME(RequestInterface, payload,             arginfo_req_payload)
    ZEND_ABSTRACT_ME(RequestInterface, header,              arginfo_req_header)
    ZEND_ABSTRACT_ME(RequestInterface, headers,             arginfo_req_headers)
    ZEND_ABSTRACT_ME(RequestInterface, hasHeader,           arginfo_req_hasHeader)
    ZEND_ABSTRACT_ME(RequestInterface, cookie,              arginfo_req_cookie)
    ZEND_ABSTRACT_ME(RequestInterface, cookies,             arginfo_req_cookies)
    ZEND_ABSTRACT_ME(RequestInterface, body,                arginfo_req_body)
    ZEND_ABSTRACT_ME(RequestInterface, contentType,         arginfo_req_contentType)
    ZEND_ABSTRACT_ME(RequestInterface, ip,                  arginfo_req_ip)
    ZEND_ABSTRACT_ME(RequestInterface, startTime,           arginfo_req_startTime)
    ZEND_ABSTRACT_ME(RequestInterface, attributes,          arginfo_req_attributes)
    ZEND_ABSTRACT_ME(RequestInterface, session,             arginfo_req_session)
    ZEND_ABSTRACT_ME(RequestInterface, file,                arginfo_req_file)
    ZEND_ABSTRACT_ME(RequestInterface, files,               arginfo_req_files)
    ZEND_ABSTRACT_ME(RequestInterface, scriptName,          arginfo_req_scriptName)
    ZEND_ABSTRACT_ME(RequestInterface, scriptFilename,      arginfo_req_scriptFilename)
    ZEND_ABSTRACT_ME(RequestInterface, pathInfo,            arginfo_req_pathInfo)
    ZEND_ABSTRACT_ME(RequestInterface, remotePort,          arginfo_req_remotePort)
    ZEND_ABSTRACT_ME(RequestInterface, deniedPattern,       arginfo_req_deniedPattern)
    ZEND_ABSTRACT_ME(RequestInterface, traceContext,        arginfo_req_traceContext)
    PHP_FE_END
};

/* ─── OxPHP\Server\Worker — ZEND_METHOD implementations ─────── */

/* {{{ OxPHP\Server\Worker::current(): OxPHP\Server\Worker
 * One instance per PHP request on this thread, created on the request's first
 * call — see oxphp_worker_singleton. */
ZEND_METHOD(OxPHP_Server_Worker, current) {
    ZEND_PARSE_PARAMETERS_NONE();

    if (Z_ISUNDEF(oxphp_worker_singleton)) {
        object_init_ex(&oxphp_worker_singleton, oxphp_worker_ce);
    }

    /* Return a copy of the cached zval; bump refcount so the caller's
     * eventual zval_ptr_dtor doesn't free our singleton. */
    ZVAL_COPY(return_value, &oxphp_worker_singleton);
}
/* }}} */

/* {{{ OxPHP\Server\Worker::isWorkerMode(): bool */
ZEND_METHOD(OxPHP_Server_Worker, isWorkerMode) {
    ZEND_PARSE_PARAMETERS_NONE();
    RETURN_BOOL(oxphp_bridge_is_worker_mode());
}
/* }}} */

/* {{{ OxPHP\Server\Worker::id(): int */
ZEND_METHOD(OxPHP_Server_Worker, id) {
    ZEND_PARSE_PARAMETERS_NONE();
    RETURN_LONG((zend_long)oxphp_bridge_get_worker_id());
}
/* }}} */

/* {{{ OxPHP\Server\Worker::startTime(): float */
ZEND_METHOD(OxPHP_Server_Worker, startTime) {
    ZEND_PARSE_PARAMETERS_NONE();
    RETURN_DOUBLE(oxphp_bridge_get_worker_start_time());
}
/* }}} */

/* {{{ OxPHP\Server\Worker::requestCount(): int */
ZEND_METHOD(OxPHP_Server_Worker, requestCount) {
    ZEND_PARSE_PARAMETERS_NONE();
    /* Single source of truth: bridge counter, incremented at request
     * start by Rust (both modes). 1-based per OS thread. */
    RETURN_LONG((zend_long)oxphp_bridge_get_requests_done());
}
/* }}} */

/* {{{ OxPHP\Server\Worker::memoryUsage(): int */
ZEND_METHOD(OxPHP_Server_Worker, memoryUsage) {
    ZEND_PARSE_PARAMETERS_NONE();
    /* Live Zend allocator usage — the same source the per-worker memory
     * gauge is sampled from at the end of each request, read here at the
     * moment the script asks. */
    RETURN_LONG((zend_long)zend_memory_usage(0));
}
/* }}} */

/* {{{ OxPHP\Server\Worker::rss(): int */
ZEND_METHOD(OxPHP_Server_Worker, rss) {
    ZEND_PARSE_PARAMETERS_NONE();
    RETURN_LONG((zend_long)oxphp_bridge_get_rss_bytes());
}
/* }}} */

/* {{{ OxPHP\Server\Worker::maxMemoryBytes(): int */
ZEND_METHOD(OxPHP_Server_Worker, maxMemoryBytes) {
    ZEND_PARSE_PARAMETERS_NONE();
    RETURN_LONG((zend_long)oxphp_bridge_get_max_memory_bytes());
}
/* }}} */

/* {{{ OxPHP\Server\Worker::scheduleExit(): void
 * Mark the worker for graceful exit: see the serve loop's retire grace.
 * No-op outside worker mode (script is exiting anyway). Idempotent. */
ZEND_METHOD(OxPHP_Server_Worker, scheduleExit) {
    ZEND_PARSE_PARAMETERS_NONE();
    if (!oxphp_bridge_is_worker_mode()) {
        return;
    }
    oxphp_bridge_schedule_planned_exit();
}
/* }}} */

/* {{{ OxPHP\Server\Worker::isExitScheduled(): bool
 * True once an exit is scheduled for the current worker, the cap's included
 * from the moment the loop begins retiring for it, which exitReason() names
 * already: through the shutdown functions of the requests the retire ends too.
 * Always false in traditional mode. */
ZEND_METHOD(OxPHP_Server_Worker, isExitScheduled) {
    ZEND_PARSE_PARAMETERS_NONE();
    RETURN_BOOL(oxphp_bridge_is_exit_scheduled() || oxphp_serve_loop_retire_for != 0);
}
/* }}} */

/* {{{ OxPHP\Server\Worker::exitReason(): ?string
 * Returns null when no exit pending; otherwise one of
 * 'scheduled' | 'max_memory' | 'error'. Always null in traditional mode.
 * An exit not yet taken reads as the reason the loop is to leave with: the
 * loop records the reason only as it leaves. */
ZEND_METHOD(OxPHP_Server_Worker, exitReason) {
    ZEND_PARSE_PARAMETERS_NONE();
    uint8_t r = oxphp_bridge_get_exit_reason();
    if (r == 0 && !oxphp_serve_loop_left) {
        r = oxphp_serve_loop_retire_for;
        if (r == 0 && oxphp_bridge_is_exit_scheduled()) {
            r = 1;
        }
    }
    switch (r) {
        case 1: RETURN_STRING("scheduled");
        case 2: RETURN_STRING("max_memory");
        case 3: RETURN_STRING("error");
        default: RETURN_NULL();
    }
}
/* }}} */

/* {{{ OxPHP\Server\Worker::serve(callable $handler): void
 * Enter the worker request-dispatch loop. Throws InvalidServeContextException
 * when called outside worker mode or re-entered on the same thread. */
ZEND_METHOD(OxPHP_Server_Worker, serve) {
    zend_fcall_info fci;
    zend_fcall_info_cache fcc;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_FUNC(fci, fcc)
    ZEND_PARSE_PARAMETERS_END();

    if (!oxphp_bridge_is_worker_mode()) {
        zend_throw_exception(
            oxphp_invalid_serve_ctx_exc_ce,
            "Worker::serve() is only valid in worker mode "
            "(set WORKER_MODE_ENABLED=true and ENTRY_FILE=...)",
            0
        );
        RETURN_THROWS();
    }

    if (oxphp_serve_in_progress) {
        zend_throw_exception(
            oxphp_invalid_serve_ctx_exc_ce,
            "Worker::serve() is already running on this thread "
            "(nested calls are not supported)",
            0
        );
        RETURN_THROWS();
    }

    oxphp_serve_in_progress = true;
    zend_try {
        oxphp_serve_loop(&fci, &fcc);
    } zend_catch {
        oxphp_serve_in_progress = false;
        oxphp_serve_loop_left = true;
        zend_bailout();
    } zend_end_try();
    oxphp_serve_in_progress = false;
}
/* }}} */

ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_oxphp_worker_current, 0, 0,
    OxPHP\\Server\\Worker, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_worker_isWorkerMode, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

/* Class method arginfo; free-function `oxphp_worker_id()` already owns
 * `arginfo_oxphp_worker_id`, so the class entry uses a distinct symbol. */
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_serverworker_id, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_worker_startTime, 0, 0, IS_DOUBLE, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_worker_requestCount, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_worker_memoryUsage, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_worker_rss, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_worker_maxMemoryBytes, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_worker_scheduleExit, 0, 0, IS_VOID, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_worker_isExitScheduled, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_worker_exitReason, 0, 0, IS_STRING, 1)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_worker_serve, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, handler, IS_CALLABLE, 0)
ZEND_END_ARG_INFO()

/* OxPHP\Server\Worker — methods added by subsequent tasks. Kept extensible
 * (file-scope, not static const) so additional method handlers can append
 * entries. */
static zend_function_entry oxphp_worker_methods[] = {
    ZEND_ME(OxPHP_Server_Worker, current,            arginfo_oxphp_worker_current,
            ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    ZEND_ME(OxPHP_Server_Worker, isWorkerMode,       arginfo_oxphp_worker_isWorkerMode,
            ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    ZEND_ME(OxPHP_Server_Worker, id,                 arginfo_oxphp_serverworker_id,
            ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Server_Worker, startTime,          arginfo_oxphp_worker_startTime,
            ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Server_Worker, requestCount,       arginfo_oxphp_worker_requestCount,
            ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Server_Worker, memoryUsage,        arginfo_oxphp_worker_memoryUsage,
            ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Server_Worker, rss,                arginfo_oxphp_worker_rss,
            ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Server_Worker, maxMemoryBytes,     arginfo_oxphp_worker_maxMemoryBytes,
            ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Server_Worker, scheduleExit,       arginfo_oxphp_worker_scheduleExit,
            ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Server_Worker, isExitScheduled,    arginfo_oxphp_worker_isExitScheduled,
            ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Server_Worker, exitReason,         arginfo_oxphp_worker_exitReason,
            ZEND_ACC_PUBLIC)
    ZEND_ME(OxPHP_Server_Worker, serve,              arginfo_oxphp_worker_serve,
            ZEND_ACC_PUBLIC)
    PHP_FE_END
};

/* Forward-declare clone-disallow handler for OxPHP\Server\Worker. */
static zend_object *oxphp_worker_clone_object(zend_object *object);

/* {{{ arginfo */
ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_oxphp_http_request, 0, 0,
    OxPHP\\Http\\RequestInterface, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_superglobals_enabled, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_request_id, 0, 0, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_worker_id, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_server_info, 0, 0, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_finish_request, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_is_worker, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_is_streaming, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_stream_start, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_stream_flush, 0, 0, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_sleep, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, seconds, IS_DOUBLE, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_usleep, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, microseconds, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_oxphp_worker, 0, 1, _IS_BOOL, 0)
    ZEND_ARG_CALLABLE_INFO(0, handler, 0)
ZEND_END_ARG_INFO()

/* }}} */

/* {{{ function entries */
static const zend_function_entry oxphp_sapi_functions[] = {
    PHP_FE(oxphp_http_request,      arginfo_oxphp_http_request)
    PHP_FE(oxphp_superglobals_enabled, arginfo_oxphp_superglobals_enabled)
    PHP_FE(oxphp_request_id,        arginfo_oxphp_request_id)
    PHP_FE(oxphp_worker_id,         arginfo_oxphp_worker_id)
    PHP_FE(oxphp_server_info,       arginfo_oxphp_server_info)
    PHP_FE(oxphp_finish_request,    arginfo_oxphp_finish_request)
    PHP_FE(oxphp_is_worker,          arginfo_oxphp_is_worker)
    PHP_FE(oxphp_is_streaming,      arginfo_oxphp_is_streaming)
    PHP_FE(oxphp_stream_start,      arginfo_oxphp_stream_start)
    PHP_FE(oxphp_stream_flush,      arginfo_oxphp_stream_flush)
    PHP_FE(oxphp_sleep,             arginfo_oxphp_sleep)
    PHP_FE(oxphp_usleep,            arginfo_oxphp_usleep)
    PHP_FE(oxphp_worker,            arginfo_oxphp_worker)
    PHP_FE(oxphp_register_decorator,     arginfo_oxphp_register_decorator)
    ZEND_FRAMELESS_FE(oxphp_decorator_enter, arginfo_oxphp_decorator_enter, 0, oxphp_dec_flf_enter, NULL)
    ZEND_FRAMELESS_FE(oxphp_decorator_enter_own, arginfo_oxphp_decorator_enter, 0, oxphp_dec_flf_enter_own, NULL)
    ZEND_FRAMELESS_FE(oxphp_decorator_leave, arginfo_oxphp_decorator_leave, 0, oxphp_dec_flf_leave, NULL)
    ZEND_FRAMELESS_FE(oxphp_decorator_copy, arginfo_oxphp_decorator_value, 0, oxphp_dec_flf_copy, NULL)
    ZEND_FRAMELESS_FE(oxphp_decorator_suspend, arginfo_oxphp_decorator_value, 0, oxphp_dec_flf_suspend, NULL)
    PHP_FE(oxphp_decorator_resume,       arginfo_oxphp_decorator_value)
    PHP_FE(oxphp_decorator_leave_ref,    arginfo_oxphp_decorator_leave_ref)
    PHP_FE(oxphp_decorator_suspend_ref,  arginfo_oxphp_decorator_suspend_ref)
    PHP_FE_END
};
/* }}} */

/* {{{ module info */
PHP_MINFO_FUNCTION(oxphp_sapi)
{
    php_info_print_table_start();
    php_info_print_table_header(2, "OxPHP SAPI Extension", "enabled");
    php_info_print_table_row(2, "Version", PHP_OXPHP_SAPI_VERSION);
    php_info_print_table_end();
}
/* }}} */

/* ─── Dynamic arginfo builder for return types ──────────────
 * Maps OXPHP_RT_* bridge constants to PHP's Zend type codes and
 * allocates a one-element zend_internal_arg_info array encoding
 * the return type. Returns NULL for OXPHP_RT_NONE (no type). */
static int oxphp_rt_to_zend(int rt) {
    switch (rt) {
        case OXPHP_RT_NULL:     return IS_NULL;
        case OXPHP_RT_BOOL:     return _IS_BOOL;
        case OXPHP_RT_INT:      return IS_LONG;
        case OXPHP_RT_FLOAT:    return IS_DOUBLE;
        case OXPHP_RT_STRING:   return IS_STRING;
        case OXPHP_RT_ARRAY:    return IS_ARRAY;
        case OXPHP_RT_OBJECT:   return IS_OBJECT;
        case OXPHP_RT_MIXED:    return IS_MIXED;
        case OXPHP_RT_VOID:     return IS_VOID;
        case OXPHP_RT_CALLABLE: return IS_CALLABLE;
        case OXPHP_RT_ITERABLE: return IS_ITERABLE;
        case OXPHP_RT_NEVER:    return IS_NEVER;
        case OXPHP_RT_FALSE:    return IS_FALSE;
        case OXPHP_RT_TRUE:     return IS_TRUE;
        case OXPHP_RT_SELF:     return IS_STATIC; /* self/static → IS_STATIC for internals */
        case OXPHP_RT_STATIC:   return IS_STATIC;
        case OXPHP_RT_PARENT:   return IS_STATIC;
        default:                return -1;
    }
}

/* Compute the return type_mask the same way ZEND_TYPE_INIT_CODE does,
 * special cases included. The special cases are load-bearing: a declared
 * internal return type is a contract the engine trusts, and encoding
 * `mixed` as a raw `1u << IS_MIXED` yields a bit that belongs to no
 * MAY_BE_* type — the optimizer derives an empty type set from it, so
 * JIT-compiled traces skip freeing the returned value (hot await loops
 * then leak one result allocation per iteration) and Reflection
 * segfaults materializing the type. */
static uint32_t oxphp_return_type_mask(int zend_type, int nullable) {
    uint32_t mask;
    if (zend_type == _IS_BOOL) {
        mask = MAY_BE_FALSE | MAY_BE_TRUE;
    } else if (zend_type == IS_ITERABLE) {
        mask = _ZEND_TYPE_ITERABLE_BIT;
    } else if (zend_type == IS_MIXED) {
        mask = MAY_BE_ANY;
    } else {
        mask = (1u << zend_type);
    }
    if (nullable) {
        mask |= MAY_BE_NULL;
    }
    return mask;
}

static const zend_internal_arg_info *oxphp_build_return_arginfo(int rt, int nullable) {
    if (rt == OXPHP_RT_NONE) return NULL;

    int zend_type = oxphp_rt_to_zend(rt);
    if (zend_type < 0) return NULL;

    uint32_t mask = oxphp_return_type_mask(zend_type, nullable);

    /* Allocate one entry: the return type info (element [0] of arginfo array).
     * Uses calloc (module-level allocation, not request-level). */
    zend_internal_arg_info *info = calloc(1, sizeof(zend_internal_arg_info));
    if (!info) return NULL;

    info[0].name = (const char *)(zend_uintptr_t)(0); /* required_num_args = 0 */
    info[0].type.type_mask = mask;
    /* ptr and ce_cache are zeroed by calloc */

    return info;
}
/* }}} */

/* {{{ Build a full per-method/function arginfo with parameter names.
 *
 * Returns a `(1 + total_params)` array. Slot 0 carries the return type info;
 * slots 1..total_params carry each parameter's name and an MAY_BE_ANY type
 * mask so existing callers that pass mismatched types are not rejected at
 * the PHP layer (the dispatch hop into Rust is what enforces typing today).
 * The variadic bit is set on the last slot when `is_variadic` is true.
 *
 * `param_defaults[i]` is the PHP literal of a parameter's default value, or
 * NULL for one without. The engine parses it to fill a parameter that a named
 * call skipped and to answer ReflectionParameter::getDefaultValue(); without
 * it, a named call that skips the parameter to pass a later one throws
 * ArgumentCountError.
 *
 * `param_names[i]` and `param_defaults[i]` must point to long-lived storage —
 * the bridge strdup's both at registration time, so the pointers can be
 * borrowed directly.
 */
static const zend_internal_arg_info *oxphp_build_method_arginfo(
    int required_params, int total_params, int is_variadic,
    int return_type, int return_nullable,
    const char * const *param_names,
    const char * const *param_defaults)
{
    if (total_params <= 0) {
        return oxphp_build_return_arginfo(return_type, return_nullable);
    }

    int slots = 1 + total_params;
    zend_internal_arg_info *info = calloc(slots, sizeof(zend_internal_arg_info));
    if (!info) return NULL;

    /* Slot 0: return-type. The `name` field encodes required_num_args here
     * (per PHP's internal convention used by ZEND_BEGIN_ARG_INFO_EX). */
    info[0].name = (const char *)(zend_uintptr_t)required_params;
    uint32_t return_mask = 0;
    int return_zend_type = oxphp_rt_to_zend(return_type);
    if (return_type != OXPHP_RT_NONE && return_zend_type >= 0) {
        return_mask = oxphp_return_type_mask(return_zend_type, return_nullable);
    }
    info[0].type.type_mask = return_mask;

    /* Slots 1..total_params: per-parameter info. */
    for (int i = 0; i < total_params; i++) {
        const char *pname = (param_names && param_names[i]) ? param_names[i] : "_";
        info[1 + i].name = pname;
        uint32_t mask = MAY_BE_ANY;
        if (is_variadic && i == total_params - 1) {
            mask |= _ZEND_IS_VARIADIC_BIT;
        }
        info[1 + i].type.type_mask = mask;
        info[1 + i].default_value = param_defaults ? param_defaults[i] : NULL;
    }

    return info;
}
/* }}} */

/* Clone-disallow handler for OxPHP\Server\Worker. */
static zend_object *oxphp_worker_clone_object(zend_object *object) {
    (void)object;
    zend_throw_error(NULL, "Cloning OxPHP\\Server\\Worker is not allowed");
    /* Engine's ZEND_CLONE opcode dereferences the return value
     * unconditionally before checking for the thrown exception on the
     * next opcode. Return a fresh empty object to satisfy the contract;
     * it will be GC'd before any user code observes it. */
    return zend_objects_new(oxphp_worker_ce);
}

/* ── Entry check on async pool threads ──
 * An async pool thread never ran the script, so a user function reached there
 * along a path the dispatch-time check does not follow can name a function or
 * class only that script declares, and INIT_FCALL / DECLARE_CLASS dereference
 * NULL for it (oxphp_bridge_function_missing_here()). So each user function is
 * checked as it is entered on such a thread. An exception thrown from an
 * observer's begin handler does not stop the function, and pointing EX(opline)
 * elsewhere from there is not seen either: ZEND_DO_UCALL enters with the opline
 * it loaded before begin ran, held in the global register with
 * HAVE_GCC_GLOBAL_REGS (gcc on x86_64 and aarch64) and in a local on 8.5
 * without it; only 8.4 without it reads EX(opline) again (zend_vm_execute.h,
 * 8.4.27, 8.5.12). So begin marks the frame and raises vm_interrupt, which the
 * VM and the JIT check right after begin; the interrupt handler throws from
 * inside the frame. */
static __thread zend_execute_data *oxphp_entry_refused_frame = NULL;
static __thread zend_function *oxphp_entry_refused_func = NULL;
static __thread zend_string *oxphp_entry_refused_msg = NULL;

/* Drops the mark. One no interrupt took is left when the VM answers the
 * interrupt begin raised with a timeout or a pending out-of-memory error, which
 * it handles without calling the interrupt function (zend_interrupt_helper,
 * 8.4.27, 8.5.12). */
static void oxphp_entry_refusal_drop(void)
{
    if (oxphp_entry_refused_msg) {
        zend_string_release_ex(oxphp_entry_refused_msg, 0);
    }
    oxphp_entry_refused_msg = NULL;
    oxphp_entry_refused_frame = NULL;
    oxphp_entry_refused_func = NULL;
}

static void oxphp_entry_refuse_begin(zend_execute_data *execute_data)
{
    /* Init's choice is kept in the function's run-time cache, which code outside
     * OPcache's shared memory shares between threads. */
    if (!oxphp_bridge_is_async_worker()) {
        return;
    }
    /* A mark a timeout or an out-of-memory error left behind would match a later
     * call of this function in the same stack slot, mid-body. An async thread
     * runs one request for its whole life, so no RSHUTDOWN comes in between. */
    oxphp_entry_refusal_drop();
    /* NULL once this thread has loaded what was missing. The handler stays
     * installed then: removing it would also stop the check on the threads that
     * share a run-time cache with this one (code outside OPcache's shared
     * memory). */
    zend_string *missing = oxphp_bridge_function_missing_here(&execute_data->func->op_array);
    if (!missing) {
        return;
    }
    oxphp_entry_refused_frame = execute_data;
    oxphp_entry_refused_func = execute_data->func;
    oxphp_entry_refused_msg = missing;
    zend_atomic_bool_store_ex(&EG(vm_interrupt), true);
}

/* The decision is kept in the function's run-time cache: a thread's own for code
 * in OPcache's shared memory, so an async thread's tables, which only grow over
 * its single long request, keep a function that passed once passing. Code outside
 * it shares one cache between threads and is checked or not as the first thread
 * to run it decided. */
static zend_observer_fcall_handlers oxphp_entry_check_observer_init(zend_execute_data *execute_data)
{
    zend_function *func = execute_data->func;
    if (!func || func->type != ZEND_USER_FUNCTION || !oxphp_bridge_is_async_worker()) {
        return (zend_observer_fcall_handlers){NULL, NULL};
    }
    zend_string *missing = oxphp_bridge_function_missing_here(&func->op_array);
    if (!missing) {
        return (zend_observer_fcall_handlers){NULL, NULL};
    }
    zend_string_release_ex(missing, 0);
    return (zend_observer_fcall_handlers){oxphp_entry_refuse_begin, NULL};
}

/* PHP starts zend_extensions after every module, in the order they were
 * registered, and observers are fixed once they have all started
 * (php_module_startup(), 8.4.27, 8.5.12). Registered from this module's startup,
 * this one comes after every zend_extension php.ini loads, so the entry check's
 * begin runs after the begin of every observer the modules and those
 * zend_extensions register. Begin handlers run in slot order, and two kinds come
 * after it: those of a zend_extension that a module started after this one
 * registers, and those added to a function at run time, which
 * zend_observer_add_begin_handler() puts in the first free slot
 * (zend_observer.c, 8.4.27, 8.5.12). Either can run PHP before the interrupt
 * begin raises. */
static int oxphp_entry_check_startup(zend_extension *extension)
{
    (void) extension;
    /* Only async pool threads are checked, and there are none without a pool. */
    if (oxphp_bridge_has_async_pool()) {
        zend_observer_fcall_register(oxphp_entry_check_observer_init);
    }
    return SUCCESS;
}

/* php -v and php -m list it under its name. */
static zend_extension oxphp_entry_check_extension = {
    .name = "OxPHP",
    .version = PHP_OXPHP_SAPI_VERSION,
    .author = "OxPHP",
    .URL = "https://github.com/oxphp/oxphp",
    .copyright = "Copyright (c) OxPHP",
    .startup = oxphp_entry_check_startup,
    .op_array_dtor = oxphp_decorator_op_array_dtor,
    .resource_number = -1,
};

/* Unwinds a frame that has run no opcode yet, the exception already thrown. With
 * no opline before the exception, HANDLE_EXCEPTION leaves the function through
 * none of its try or finally blocks and releases none of its temporaries
 * (op_num -1; zend_vm_def.h, 8.4.27, 8.5.12). A rethrow would unwind from the
 * first opcode instead: into a try the body starts with, and releasing the string
 * a ROPE_INIT there has not written. */
static void oxphp_unwind_unstarted_frame(zend_execute_data *execute_data)
{
    execute_data->opline = EG(exception_op);
    EG(opline_before_exception) = NULL;
}

/* Throws the refusal when execute_data is the frame oxphp_entry_refuse_begin()
 * marked. The first interrupt after begin is that frame's, before its first
 * opcode, unless PHP code ran in between: a begin handler that runs after this
 * one (oxphp_entry_check_startup()), or an interrupt function installed after
 * this module's that runs PHP first. A mark that interrupt finds on another frame is dropped, and the
 * function it was made for runs unchecked. */
static void oxphp_entry_refuse_in_frame(zend_execute_data *execute_data)
{
    if (!oxphp_entry_refused_msg) {
        return;
    }
    bool here = execute_data == oxphp_entry_refused_frame
        && execute_data->func == oxphp_entry_refused_func;
    if (here && !EG(exception)) {
        zend_throw_error(NULL, "%s", ZSTR_VAL(oxphp_entry_refused_msg));
    }
    oxphp_entry_refusal_drop();
    if (here) {
        oxphp_unwind_unstarted_frame(execute_data);
    }
}

/* ── Sub-design A: zend_interrupt_function override ──
 * Centralised cancellation bailout. When a CancelReason is set on
 * the active request and EG(vm_interrupt) becomes 1, Zend calls
 * this handler at the next opcode boundary. We mirror to
 * PG(connection_status) and bail through zend_error_noreturn — the same
 * path as a regular PHP fatal error, so registered shutdown handlers run.
 * A client leaving is the exception: until the drain deadline has passed it
 * is only recorded here, and the request is ended, if at all, at its next
 * write. */

static void (*orig_zend_interrupt_function)(zend_execute_data*) = NULL;

static const char* oxphp_cancel_reason_label(oxphp_cancel_reason_t r)
{
    switch (r) {
        case OXPHP_CANCEL_CLIENT_ABORT: return "client_abort";
        case OXPHP_CANCEL_TIMEOUT:      return "timeout";
        case OXPHP_CANCEL_SHUTDOWN:     return "shutdown";
        case OXPHP_CANCEL_STUCK:        return "stuck";
        case OXPHP_CANCEL_USER:         return "user_cancel";
        default:                        return "unknown";
    }
}

static void oxphp_zend_interrupt_handler(zend_execute_data *execute_data)
{
    /* Progress signal for the supervisor. It raises this thread's
     * vm_interrupt once a scan for a request near or past its stuck
     * threshold, and reads whether the tick moved by the next scan: the VM
     * answers where it would notice max_execution_time — a loop's back edge,
     * an internal call's return — and a thread inside one C call does not,
     * unless that call invokes a callable: a PHP one answers as it starts
     * running, an internal one when it returns (zend_call_function checks the
     * flag after it). First, before anything here can unwind: every interrupt
     * that reaches the handler is an answer, whoever raised it. */
    oxphp_bridge_tick();

    if (execute_data) {
        oxphp_entry_refuse_in_frame(execute_data);
    }

    /* zend_call_function() pushes the frame of a callable it resolves itself when
     * resolving it threw yet found it valid, and the frame then runs with the
     * exception pending (8.4.27, 8.5.12). The scope-callable check raises the
     * interrupt when it throws, so such a frame meets it before its first opcode
     * (execute_ex()) and leaves from there, past its own try. Only a frame that
     * has not started: the VM also checks the interrupt as it jumps to a catch
     * with the exception still pending, and unwinding from that catch would skip
     * it. A frame starts at most num_args opcodes in, past the RECVs it skips
     * (i_init_func_execute_data()). zend_call_function() also calls this with the
     * frame of an internal function, which keeps no opline. */
    if (EG(exception) && execute_data && execute_data->func
            && ZEND_USER_CODE(execute_data->func->common.type)) {
        zend_op_array *op_array = &execute_data->func->op_array;
        if (op_array->fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE) {
            if (execute_data->opline == op_array->opcodes) {
                /* ZEND_CALL_TRAMPOLINE does not run on a frame unwound here: release what
                 * it would, and clear what zend_free_trampoline() clears to hand
                 * EG(trampoline) back. A trampoline allocated because EG(trampoline) was
                 * taken stays allocated: the frame still unwinds through it. */
                zend_vm_stack_free_args(execute_data);
                zend_string_release_ex(op_array->function_name, 0);
                op_array->function_name = NULL;
                op_array->attributes = NULL;
                zend_rethrow_exception(execute_data);
            }
        } else if (execute_data->opline >= op_array->opcodes
                && execute_data->opline <= op_array->opcodes + op_array->num_args) {
            oxphp_unwind_unstarted_frame(execute_data);
        }
    }

    /* Path B: per-fiber async cancellation. A timed-out awaiter sets the
     * running task fiber's shared cancel cell and kicks this worker thread's
     * vm_interrupt cross-thread (the scheduler loop can't reach a CPU-bound
     * fiber). The kick fires in whichever fiber is running, so unwind only if
     * it is the cancelled one — throwing a PHP exception that the VM propagates
     * up this fiber's stack to its scheduler entry (rejected task), exactly like
     * a suspend-point cancel. cancel_cell is NULL for HTTP request fibers and
     * for the scheduler context, so this is a no-op there.
     *
     * Latency bound: the kick is honoured only at opcode boundaries (loop
     * backedges, call boundaries). A fiber stuck inside a single long C call —
     * a catastrophic preg_match, a large gzuncompress, a blocking
     * fread/fwrite/PDO query — is interrupted only when that call returns,
     * because C functions do not poll vm_interrupt from inside their own loops.
     * This is the same limit as PHP's own max_execution_time (SIGALRM sets
     * EG(timed_out), also acted on at opcode boundaries); a threaded SAPI
     * cannot kill a worker mid-C-call without corrupting Zend allocator state.
     * So for a cancelled task: side effects across opcode boundaries are
     * prevented (the throw lands before the next PHP statement), but those
     * inside the one in-flight C call complete before the fiber unwinds. */
    /* memory_order_acquire pairs with the awaiter's Release store of the cancel
     * flag (Rust side): once we observe it set, the publish is visible without
     * relying on vm_interrupt's barrier to carry it. */
    if (oxphp_current_fiber != NULL
        && oxphp_current_fiber->cancel_cell != NULL
        && atomic_load_explicit(oxphp_current_fiber->cancel_cell,
                                memory_order_acquire)) {
        oxphp_throw_exception("OxPHP\\Async\\AsyncException",
                              "Async task cancelled", 0);
        return; /* VM checks EG(exception) on return → unwinds this fiber only */
    }

    /* On a scheduler's own frame, between slices: what runs there — a
     * collection, a destructor of what a finished request left — belongs to no
     * request, so there is none to end. A reason read here is another
     * request's, and so is a deadline the timer raised, which the next slice
     * clears (oxphp_exec_timer_enter()). Unwinding would end whatever was
     * running there and, outside the few windows that recover from a fatal,
     * the worker with every request parked on it. A hard drain's kick spent
     * here is raised again as each request resumes. */
    if (oxphp_current_fiber == NULL && oxphp_schedulers_on_thread > 0) {
        if (orig_zend_interrupt_function) {
            orig_zend_interrupt_function(execute_data);
        }
        return;
    }

    /* Already unwound for its cancellation: what runs now — its shutdown
     * functions — is what that unwind lets run, and the reason cell, still
     * set, is not a new cancellation. Such interrupts are passed on as when
     * there is none. EG(timed_out) is handed to zend_timeout() as the engine
     * would have: the engine answers it before calling the handler, so it is
     * found raised here only when the timer fired between the two, and claimed
     * below it would be lost, the cell already holding a reason. A request
     * unwound before the drain deadline is not let through once the deadline
     * has passed: it goes on below and the hard kick ends its cleanup too
     * (see oxphp_unwound_t). */
    if (oxphp_cancel_already_delivered()) {
        if (zend_atomic_bool_load_ex(&EG(timed_out))) {
            zend_timeout();
        }
        if (orig_zend_interrupt_function) {
            orig_zend_interrupt_function(execute_data);
        }
        return;
    }

    /* max_execution_time: the engine checks EG(timed_out) before it calls
     * this handler and answers it with zend_timeout() itself, so the flag is
     * found raised here only when the timer fired between that check and this
     * call. Convert it to the cancellation reason and claim the flag so
     * zend_timeout() does not fire as well. */
    if (zend_atomic_bool_load_ex(&EG(timed_out))) {
        oxphp_bridge_set_cancel_reason(OXPHP_CANCEL_TIMEOUT);
        zend_atomic_bool_store_ex(&EG(timed_out), false);
    }

    oxphp_cancel_reason_t reason = oxphp_bridge_get_cancel_reason();

    /* Hard-drain broadcast kick: the drain deadline passed and Rust raised
     * vm_interrupt on every worker with requests in flight. Under fiber
     * multiplexing the registry slot names only the most recently prepared
     * request, so no per-request reason may have reached the cell of the
     * request actually running here — self-cancel it (CAS, first writer
     * wins; if the cell already holds a reason, that reason is used). */
    if (reason == OXPHP_CANCEL_NONE && oxphp_bridge_is_drain_hard()) {
        oxphp_bridge_set_cancel_reason(OXPHP_CANCEL_SHUTDOWN);
        reason = oxphp_bridge_get_cancel_reason();
    }

    if (reason == OXPHP_CANCEL_NONE) {
        if (orig_zend_interrupt_function) {
            orig_zend_interrupt_function(execute_data);
        }
        return;
    }

    if (reason == OXPHP_CANCEL_CLIENT_ABORT) {
        PG(connection_status) |= PHP_CONNECTION_ABORTED;
        /* A client leaving never ends a request here, in any mode and for any
         * response shape. Whether it ends the request at all is decided at the
         * request's next write, by oxphp_mark_cancelled_bailout() — which is
         * also where PHP's own SAPIs find out: they call
         * php_handle_aborted_connection() only when a write to the client
         * fails, never from the middle of execution.
         *
         * Here is the middle of execution: whatever opcode the request happens
         * to be at, including the one between sending a command over a
         * persistent connection (pfsockopen, a persistent Redis client)
         * and reading its reply. Persistent resources outlive the request in
         * every mode, so a request ended there leaves the reply in the socket,
         * and every later request on this thread reads the reply meant for the
         * one before it — for good. A write is the point PHP-FPM ends such a
         * request at too, so it is the one point code written for PHP already
         * has to live with.
         *
         * What waiting for the write costs is the rest of the request. A
         * stream's loop is bounded by its writes, so unless it called
         * ignore_user_abort(true) it still ends at the next one; a request
         * that does not write again runs to its end, as it would under
         * PHP-FPM, and can stop early through connection_aborted(), which the
         * bit set above answers once the interrupt has reached this request
         * (a parked one gets the bit at its next write instead). Unwinding
         * here was also the heavier of the two endings: a fatal rather than a
         * bare bailout, whose error callback marks every object on the thread
         * as already destructed.
         *
         * A client leaving does not let a request outlive the server, though.
         * Once the drain deadline has passed, the hard kick must be able to
         * unwind a request whose cell already holds CLIENT_ABORT
         * (first-writer-wins), or it survives until the forced process exit. */
        if (!oxphp_bridge_is_drain_hard()) {
            /* The request goes on, so the interrupt is passed on as it is
             * when there is no cancellation: the reason stays set for the rest
             * of the request, and every later interrupt comes through here —
             * pcntl's async signals included. */
            if (orig_zend_interrupt_function) {
                orig_zend_interrupt_function(execute_data);
            }
            return;
        }
    } else if (reason == OXPHP_CANCEL_TIMEOUT) {
        PG(connection_status) |= PHP_CONNECTION_TIMEOUT;
    } else {
        /* OXPHP_CANCEL_SHUTDOWN / _STUCK / _USER: the connection is no
         * longer being serviced (server going away, supervisor giving up,
         * userland-initiated cancel). Mirror to PHP_CONNECTION_ABORTED so
         * shutdown handlers calling connection_aborted() / connection_status()
         * observe a non-zero state instead of PHP_CONNECTION_NORMAL. */
        PG(connection_status) |= PHP_CONNECTION_ABORTED;
    }

    /* The request is ending because the server said so and not because the
     * handler failed, and the unwind below is a bailout — which is what the
     * consecutive-error breaker counts. Mark it so the breaker stays neutral,
     * for a drain as for a deadline: a dependency gone slow makes every
     * request run into max_execution_time, and that is not a worker that needs
     * replacing. Three in a row would otherwise retire it and re-run the whole
     * bootstrap, over and over, for as long as the incident lasted.
     *
     * _STUCK is deliberately excluded and keeps counting. It means a supervisor
     * gave up on this request, which is a statement about the worker rather than
     * about the client or the dependency — the one cancellation that IS evidence
     * the worker should go. Nothing raises it today (the supervisor only
     * classifies and exports metrics), so this decides what happens when
     * something does, rather than changing anything now.
     *
     * Every request unwound here is a RUNNING one (a write that ends a request
     * marks it on its own path), and a worker serving requests one at a time
     * has nothing but running requests.
     * A suspended fiber is not reached from here at all: the drain sweeps mark
     * the ones they force-resume themselves, and no other cancellation reaches a
     * suspended fiber in the first place — the deadline is delivered by
     * vm_interrupt, which needs an opcode boundary the fiber is not at, and
     * what a client leaving does to a request is decided at its next write
     * rather than here. That gap is a known one and is not this flag's to
     * close. */
    if (oxphp_current_fiber != NULL && reason != OXPHP_CANCEL_STUCK) {
        oxphp_current_fiber->cancelled = true;
    }
    oxphp_raise_cancellation(oxphp_cancel_reason_label(reason));
}

/* Registered as the bridge's request-end check. Answers whether what the
 * engine will do at its next interrupt check ends the request or task running
 * here — the same decisions, in the same order, as the handler above, plus the
 * max_execution_time case the engine handles itself (zend_fcall_interrupt calls
 * zend_timeout() for EG(timed_out) before it ever reaches the handler).
 *
 * For native waits that are not an opcode boundary and so never reach either:
 * a Shared\Mutex::withLock() waiting on a lock nobody will release would
 * otherwise hold the worker thread past its deadline for good. The wait leaves,
 * returns to the VM, and the interrupt that is already pending does the rest.
 *
 * A client leaving is not an end, for the reason the handler gives: it ends a
 * request only at a write, unless a hard drain is under way.
 *
 * Nothing counts unless an interrupt is still pending. These states outlive
 * the interrupt that acted on them: a task's cancel flag and a request's cancel
 * reason stay set after the unwind, and the hard-drain latch is process-wide
 * while only busy request workers are kicked. Read on their own they would turn
 * away a `finally` block or shutdown function that runs after the unwind and
 * needs a lock to clean up. The engine clears vm_interrupt before it calls the
 * handler (zend_interrupt_helper, zend_fcall_interrupt), so a set byte is one
 * it has yet to act on — but not necessarily a cancellation: the supervisor
 * raises it once a scan on a request near or past its stuck threshold, the
 * request's cleanup included. So a request already unwound for its
 * cancellation is not pending, whatever its reason cell still says — unless
 * the drain deadline has passed since, which ends its cleanup too.
 *
 * The cost: a task cancel whose kick was taken by another fiber on this thread,
 * or raised before the task published its interrupt address, is not seen here.
 * Such a task waits as it did before this check and is cancelled at its next
 * suspend point once the lock is acquired. */
static int oxphp_request_end_pending(void)
{
    if (!zend_atomic_bool_load_ex(&EG(vm_interrupt))) {
        return 0;
    }
    if (oxphp_current_fiber != NULL
        && oxphp_current_fiber->cancel_cell != NULL
        && atomic_load_explicit(oxphp_current_fiber->cancel_cell,
                                memory_order_acquire)) {
        return 1;
    }
    if (zend_atomic_bool_load_ex(&EG(timed_out))) {
        return 1;
    }
    if (oxphp_cancel_already_delivered()) {
        return 0;
    }
    if (oxphp_bridge_is_drain_hard()) {
        return 1;
    }
    oxphp_cancel_reason_t reason = oxphp_bridge_get_cancel_reason();
    return reason != OXPHP_CANCEL_NONE && reason != OXPHP_CANCEL_CLIENT_ABORT;
}

/* The same mark, for the cancellation that does not come through the handler
 * above. The SAPI's write and flush wrappers read the request's cancel cell
 * themselves and end the request there, with a bare bailout: a request whose
 * client hung up while the worker was inside a call the interrupt cannot
 * preempt reaches its next write before the next opcode. The coroutine then
 * catches a bailout carrying nothing, files it as
 * handler_failed, and three of them retire the worker — for a client going
 * away, which the consecutive-error breaker is not meant to count.
 *
 * Same rule as above and deliberately so, _STUCK included: that one is a
 * statement about the worker rather than about the client, and stays counted
 * wherever it is delivered. The bridge calls this immediately before the
 * bailout, so a fiber marked here is the fiber the bailout unwinds.
 *
 * One rule this arm needs and the interrupt handler does not: a request that has
 * already reported a fatal is left alone. The interrupt unwinds a running
 * handler, so there is nothing before it to overwrite; this one is reached from
 * any write, shutdown-function writes and the message a fatal displays on its
 * way out included. Reading such a request as a cancellation would wipe a
 * failure that was established correctly — the engine state the fatal left is
 * not put back by a client leaving afterwards, and an application that fatals on
 * every request would keep its worker for as long as clients kept hanging up.
 * Same rule, and for the same reason, as the one the shutdown window applies to
 * a deadline.
 *
 * Which is why what is asked here is whether a fatal was reported, and not
 * whether the fiber's failure flag is up. That flag is raised where the bailout
 * is caught, and the catch is downstream of this: displaying a fatal's own
 * message is a write, so a request dying of one arrives here with nothing on the
 * fiber saying so yet. Asking for the flag would answer for a fatal from an
 * earlier window of the same request and let every other one through — which
 * covers a slow shutdown function after a fatal handler, and nothing else.
 *
 * What this raises is a claim rather than the verdict: unlike the interrupt
 * handler, which only ever reaches a running handler, this arm is reached from
 * any write at all — the flush the request loop does after the handler and the
 * shutdown functions are through included. A request that got that far finished,
 * and has to keep clearing the consecutive-error run whether or not anyone was
 * left to read what it produced. The loop is the only place that knows which of
 * the two this is, so it decides; see cancel_bailout_pending. */
static int oxphp_mark_cancelled_bailout(oxphp_cancel_reason_t reason) {
    /* A request its time limit has ended is unwound already, and what writes is the
     * rest of that: the error's own display, a buffer sent at the end, its shutdown
     * functions. Ended here as well, it would lose all of them, and the memory the
     * engine frees once the error has been shown. While it has a client: PHP takes the
     * limit off ahead of the shutdown functions, so one that writes for as long as
     * there is somebody to read has nothing else to end it. The reason cell goes on
     * naming the limit, so the response itself is asked. */
    if (reason == OXPHP_CANCEL_TIMEOUT && oxphp_cancel_already_delivered()) {
        if (!oxphp_bridge_client_gone()) {
            return 0;
        }
        reason = OXPHP_CANCEL_CLIENT_ABORT;
    }

    /* A client that leaves does not get to leave the worker inconsistent.
     *
     * Userland keeps state across a call the only way the language offers —
     * a static — and puts the cleanup in `finally`, which is the construct
     * that runs however the block is left. Every way but this one: ending the
     * request from inside a write is a bailout, and a bailout is a longjmp.
     * Under a SAPI that resets the request straight afterwards that costs
     * nothing, which is why upstream ends it here too. A worker does not
     * reset it, so the mark stays up for the rest of that worker's life and
     * the code that reads it quietly stops doing its job.
     *
     * So the script finishes instead, with its output discarded — the same
     * thing upstream does under ignore_user_abort, made the default here
     * because the safety of the other default is a request teardown worker
     * mode does not perform. A script that would rather stop early can see
     * this through connection_aborted() and return, which is a return and
     * therefore runs every `finally` on the way out.
     *
     * Outside worker mode every request gets that teardown, so the rule there
     * is upstream's: the request is ended unless it called
     * ignore_user_abort(true), and one that did runs on.
     *
     * Upstream pairs its bailout with php_output_set_status(PHP_OUTPUT_DISABLED)
     * so the writes that follow go nowhere. That step is not taken here, in
     * either mode. In worker mode it cannot be: output status belongs to the
     * thread, and a worker has other requests standing on the same one —
     * disabling it for this request empties their responses. The writes are
     * left to run, in either mode: a stream's are dropped at the flush by the
     * side that knows the connection is gone, and anything else is held with
     * the response like any other output and dropped when the response finds
     * no one to take it — so what a request writes after its client left is
     * held in memory until the request ends.
     *
     * Only for a client that left. A timeout, a drain or a supervisor giving
     * up all mean the script must stop being run (what a timeout leaves to run is
     * let through above), and a hard drain kick has
     * to be able to unwind a request whose cell already holds CLIENT_ABORT.
     *
     * And not for a request that is streaming. Letting a request finish is
     * safe because it was going to finish anyway; a stream is the one shape
     * that was not. Its loop is bounded by the client it is writing to and by
     * nothing else — the reason that ends it is the only reason it ever ends,
     * so declining to end it here pins the worker thread for the life of the
     * process. A stream is therefore still ended here, which is also what
     * this project documents for it: the flush that finds its client gone
     * does not return, and a `finally` around it does not run.
     *
     * Unless the stream asked otherwise. ignore_user_abort(true) is how a script
     * says it has a bound of its own and means to outlive its client, in every
     * mode and under every SAPI, so a request that made the call is let through
     * here as the interrupt arm lets it through. PG(ignore_user_abort) answers
     * for the running request alone: an ini directive a request changes is
     * taken off the thread while it is parked and put back when it finishes
     * (see oxphp_fiber_park_ini), so a call made by one request is never read
     * as another's. What still bounds such a stream is the hard phase of a
     * drain, which ends it whatever it asked.
     *
     * Nor once the stream has been ended, for the destructors and the rest of
     * the user code the worker runs as it recovers from that: the loop the
     * client bounded is over, and what runs is the request's end (see
     * oxphp_fiber_recovery_absorbs_writes()). For a while only: under
     * set_time_limit(0), which a stream usually calls, nothing else bounds that
     * end short of the hard phase of a drain, so a loop in there that only a
     * failed write would end has its writes fail past the grace that function
     * gives. connection_aborted(), raised just below, is what can tell it to
     * stop sooner. */
    if (reason == OXPHP_CANCEL_CLIENT_ABORT) {
        /* Before the verdict, not after it, which is also the order upstream
         * takes: connection_aborted() has to answer truthfully whichever way
         * the verdict goes, and the whole point of letting the script finish
         * is that it can ask. The interrupt arm sets the same bit, but a
         * request that was parked when its client left reaches this arm
         * without ever passing through that one — the interrupt is a single
         * thread-wide byte, and whichever request runs an opcode first spends
         * it. Unlike the output status above, this field is the request's own:
         * it is saved and restored across a fiber switch and cleared when a
         * request starts, so writing it here cannot reach a neighbour. */
        PG(connection_status) |= PHP_CONNECTION_ABORTED;
    }

    if (reason == OXPHP_CANCEL_CLIENT_ABORT
        && !oxphp_bridge_is_drain_hard()
        && (PG(ignore_user_abort)
            || (oxphp_bridge_is_worker_mode()
                && (!oxphp_bridge_is_streaming()
                    || oxphp_fiber_recovery_absorbs_writes())))) {
        return 0;
    }

    /* A drain that has raised its interrupt for a request it has not unwound
     * yet ends it there, at the engine's next look, with the error a stream
     * the drain ends anywhere else gets — the one its shutdown functions read.
     * A write made before that look goes out rather than ending the request
     * bare, with no error at all. Only one made by script code itself, an
     * `echo`: the engine looks at every jump and every call, so such writes
     * run out before it does, or before the request's own code ends, where
     * the look is made for it (oxphp_bridge_settle_drain_interrupt()). A write
     * from inside an internal function — a readfile() of a source with no end
     * — may never return to a look, and still ends the request here, as does
     * one with nothing pending or once the request has been unwound. */
    zend_execute_data *writer = EG(current_execute_data);
    if (reason == OXPHP_CANCEL_SHUTDOWN
        && *oxphp_cancel_delivered_slot() == OXPHP_UNWOUND_NONE
        && zend_atomic_bool_load_ex(&EG(vm_interrupt))
        && writer != NULL && writer->func != NULL
        && ZEND_USER_CODE(writer->func->type)) {
        return 0;
    }

    /* Whatever the verdict below: the frames are left behind either way. */
    oxphp_fiber_record_cancel_bailout_frame();

    if (oxphp_current_fiber != NULL
        && reason != OXPHP_CANCEL_STUCK
        && !oxphp_current_fiber->fatal_reported) {
        oxphp_current_fiber->cancel_bailout_pending = true;
    }

    /* The bridge bails on this answer: the request is unwound for its
     * cancellation here as surely as by the interrupt handler. */
    oxphp_cancel_mark_delivered();
    return 1;
}

/* Wrap the max_execution_time ini handler, which is what set_time_limit(),
 * ini_set() and ini_restore() all reach, so that a thread which does not count
 * its limit down off the engine's one per-thread timer still hears of a new
 * one. A serving worker gives each of its requests a deadline of its own, and
 * the request that changed its limit has to have that deadline moved with it
 * (see oxphp_fiber_time_limit_changed()). An async pool thread keeps no
 * deadline at all, so the timer upstream just armed comes straight back off.
 * Everywhere else this is a pass-through. */
static PHP_INI_MH((*orig_OnUpdateTimeout)) = NULL;

static PHP_INI_MH(oxphp_OnUpdateTimeout)
{
    /* Run upstream first — it updates EG(timeout_seconds) and (re)arms the
     * engine's timer via zend_set_timeout. None of that is skipped; for a pool
     * thread the second branch below then takes the timer it armed straight
     * back off, so what is left there is the directive updated and no deadline
     * armed. */
    int rc = orig_OnUpdateTimeout(entry, new_value, mh_arg1, mh_arg2,
                                  mh_arg3, stage);

    /* The engine arms the timer at every stage but startup and deactivate, and
     * of those only the runtime one reaches a serving worker: OxPHP applies no
     * per-directory, per-host or .htaccess ini. The deactivate stage is the
     * worker putting the directive back — as the request that changed it ends,
     * or between requests — which stops the timer and never arms it; the
     * request ending, if any, has its own deadline armed again. */
    if (rc == SUCCESS && stage == PHP_INI_STAGE_RUNTIME && oxphp_serve_in_progress) {
        oxphp_fiber_time_limit_changed();
    } else if (rc == SUCCESS && stage == PHP_INI_STAGE_DEACTIVATE && oxphp_serve_in_progress) {
        oxphp_fiber_time_limit_put_back();
    }

    /* Neither stage reaches the branch below as the code stands, and neither
     * check is what keeps it from doing so. The startup stage runs for every
     * directive on every new ZTS thread, from zend_new_thread_end_handler via
     * zend_ini_refresh_caches — which is inside the ts_resource_ex() call that
     * a pool thread makes before it marks itself one, so the flag the branch
     * reads is still 0 there. These checks say instead what the branch would
     * mean per stage, so that none of it rests on that initialisation order.
     * At startup upstream only records EG(timeout_seconds), for the thread's
     * own request startup to arm with later; zeroing the field there would
     * mean the timer is never armed at all, which is a different design and
     * not this one. At the deactivate stage upstream disarms and deliberately
     * does not re-arm, so there would be nothing to take off. */
    if (stage == PHP_INI_STAGE_STARTUP || stage == PHP_INI_STAGE_DEACTIVATE) {
        return rc;
    }
    if (oxphp_bridge_is_async_worker()) {
        /* An execution timer is the thread's, not the task's: the engine keeps
         * one per thread, and a pool thread runs every task of its life inside
         * the single request it opened at startup. So a limit set from inside
         * one task would be counted down against whichever task happens to be
         * executing opcodes when it runs out — including a task that set no
         * limit and a task that was already running when this one armed. There
         * is no per-task deadline for upstream to arm here, so the thread keeps
         * none: a task bounds itself through the await it is driven by. */
        oxphp_async_drop_execution_timer();
    }
    return rc;
}

/* {{{ MINIT — register plugin functions with native dispatch handler.
 * Plugin functions must be registered here (not RINIT) so OPcache's
 * compile-time optimization of function_exists('literal') can see them. */
PHP_MINIT_FUNCTION(oxphp_sapi)
{
    oxphp_bridge_env_intern();

    /* Register plugin functions (populated by Rust before php_module_startup) */
    int count = oxphp_bridge_get_plugin_fn_count();
    if (count > 0) {
        /* Use calloc (not ecalloc) — MINIT is module-level, not request-level. */
        zend_function_entry *entries = calloc(count + 1, sizeof(zend_function_entry));
        if (entries) {
            for (int i = 0; i < count; i++) {
                entries[i].fname = oxphp_bridge_get_plugin_fn_name(i);
                entries[i].handler = ZEND_FN(oxphp_native_dispatch);
                entries[i].arg_info = (const zend_internal_arg_info *)arginfo_oxphp_native_dispatch;
                /* num_args MUST match arginfo entry count. arginfo_oxphp_native_dispatch
                   is variadic with 0 required args, so num_args must be 0. Setting it to
                   the actual param count causes out-of-bounds read in arginfo → SIGSEGV. */
                entries[i].num_args = 0;
                entries[i].flags = 0;
            }
            /* Sentinel: last entry is all-zeroes (from calloc). */
            zend_register_functions(NULL, entries, NULL, MODULE_PERSISTENT);
            free(entries);
        }
    }

    /* ═══════════════════════════════════════════════════════════
     * Register builder-based plugin functions (new API)
     * ═══════════════════════════════════════════════════════════ */
    {
        int fn_count = oxphp_bridge_get_plugin_function_count();
        if (fn_count > 0) {
            zend_function_entry *fn_entries = calloc(fn_count + 1, sizeof(zend_function_entry));
            if (fn_entries) {
                for (int i = 0; i < fn_count; i++) {
                    fn_entries[i].fname = oxphp_bridge_get_plugin_function_fqn(i);
                    fn_entries[i].handler = ZEND_FN(oxphp_native_dispatch);
                    int rt = oxphp_bridge_get_plugin_function_return_type(i);
                    int rn = oxphp_bridge_get_plugin_function_return_nullable(i);
                    int total = oxphp_bridge_get_plugin_function_total(i);
                    int required = oxphp_bridge_get_plugin_function_required(i);
                    int is_variadic = oxphp_bridge_get_plugin_function_is_variadic(i);
                    const char **pnames = NULL;
                    const char **pdefaults = NULL;
                    if (total > 0) {
                        pnames = calloc(total, sizeof(const char *));
                        if (pnames) {
                            for (int p = 0; p < total; p++) {
                                pnames[p] = oxphp_bridge_get_plugin_function_param_name(i, p);
                            }
                        }
                        pdefaults = calloc(total, sizeof(const char *));
                        if (pdefaults) {
                            for (int p = 0; p < total; p++) {
                                pdefaults[p] = oxphp_bridge_get_plugin_function_param_default(i, p);
                            }
                        }
                    }
                    const zend_internal_arg_info *info = oxphp_build_method_arginfo(
                        required, total, is_variadic, rt, rn, pnames, pdefaults);
                    free((void *)pnames);
                    free((void *)pdefaults);
                    fn_entries[i].arg_info = info
                        ? info
                        : (const zend_internal_arg_info *)arginfo_oxphp_native_dispatch;
                    /* num_args MUST equal the number of param slots in arg_info[1..],
                     * otherwise PHP indexes past the array. With param names
                     * present, that's `total`. With no params, fall back to 0. */
                    fn_entries[i].num_args = info ? (uint32_t)total : 0;
                    fn_entries[i].flags = 0;
                }
                zend_register_functions(NULL, fn_entries, NULL, MODULE_PERSISTENT);
                free(fn_entries);
            }
        }
    }

    /* ═══════════════════════════════════════════════════════════
     * Register plugin interfaces
     * ═══════════════════════════════════════════════════════════ */
    {
        int iface_count = oxphp_bridge_get_plugin_interface_count();
        for (int i = 0; i < iface_count; i++) {
            const char *fqn = oxphp_bridge_get_interface_fqn(i);
            const char *parent = oxphp_bridge_get_interface_parent(i);
            if (!fqn) continue;

            /* Build method entries for the interface */
            int mcount = oxphp_bridge_get_interface_method_count(i);
            zend_function_entry *methods = calloc(mcount + 1, sizeof(zend_function_entry));
            if (methods) {
                for (int m = 0; m < mcount; m++) {
                    methods[m].fname = oxphp_bridge_get_interface_method_name(i, m);
                    methods[m].handler = NULL; /* interface methods have no handler */
                    int rt = oxphp_bridge_get_interface_method_return_type(i, m);
                    int rn = oxphp_bridge_get_interface_method_return_nullable(i, m);
                    int total = oxphp_bridge_get_interface_method_total(i, m);
                    int required = oxphp_bridge_get_interface_method_required(i, m);
                    int is_variadic = oxphp_bridge_get_interface_method_is_variadic(i, m);
                    const char **pnames = NULL;
                    const char **pdefaults = NULL;
                    if (total > 0) {
                        pnames = calloc(total, sizeof(const char *));
                        if (pnames) {
                            for (int p = 0; p < total; p++) {
                                pnames[p] = oxphp_bridge_get_interface_method_param_name(i, m, p);
                            }
                        }
                        pdefaults = calloc(total, sizeof(const char *));
                        if (pdefaults) {
                            for (int p = 0; p < total; p++) {
                                pdefaults[p] = oxphp_bridge_get_interface_method_param_default(i, m, p);
                            }
                        }
                    }
                    const zend_internal_arg_info *info = oxphp_build_method_arginfo(
                        required, total, is_variadic, rt, rn, pnames, pdefaults);
                    free((void *)pnames);
                    free((void *)pdefaults);
                    methods[m].arg_info = info
                        ? info
                        : (const zend_internal_arg_info *)arginfo_oxphp_method_dispatch;
                    methods[m].num_args = info ? (uint32_t)total : 0;
                    methods[m].flags = oxphp_bridge_get_interface_method_flags(i, m)
                                     | ZEND_ACC_ABSTRACT | ZEND_ACC_PUBLIC;
                }
            }

            zend_class_entry tmp_ce;
            INIT_CLASS_ENTRY_EX(tmp_ce, fqn, strlen(fqn), methods);

            zend_class_entry *iface_ce;
            if (parent) {
                size_t plen = strlen(parent);
                char *lc = emalloc(plen + 1);
                zend_str_tolower_copy(lc, parent, plen);
                zend_class_entry *parent_ce = zend_hash_str_find_ptr(CG(class_table), lc, plen);
                efree(lc);
                iface_ce = zend_register_internal_interface(&tmp_ce);
                if (parent_ce) {
                    zend_class_implements(iface_ce, 1, parent_ce);
                }
            } else {
                iface_ce = zend_register_internal_interface(&tmp_ce);
            }

            /* Register interface constants */
            int kcount = oxphp_bridge_get_interface_constant_count(i);
            for (int k = 0; k < kcount; k++) {
                const char *kname = oxphp_bridge_get_interface_constant_name(i, k);
                const char *kval = oxphp_bridge_get_interface_constant_value(i, k);
                if (kname && kval) {
                    zval zv;
                    char *endptr;
                    long lval = strtol(kval, &endptr, 10);
                    if (*endptr == '\0' && kval[0] != '\0') {
                        ZVAL_LONG(&zv, lval);
                    } else {
                        ZVAL_STRING(&zv, kval);
                    }
                    zend_declare_class_constant(iface_ce, kname, strlen(kname), &zv);
                }
            }

            free(methods);
        }
    }

    /* ═══════════════════════════════════════════════════════════
     * Register plugin enums
     * ═══════════════════════════════════════════════════════════ */
    {
        int enum_count = oxphp_bridge_get_plugin_enum_count();
        for (int i = 0; i < enum_count; i++) {
            const char *fqn = oxphp_bridge_get_enum_fqn(i);
            int backing = oxphp_bridge_get_enum_backing_type(i);
            if (!fqn) continue;

            /* Build method entries */
            int mcount = oxphp_bridge_get_enum_method_count(i);
            zend_function_entry *methods = calloc(mcount + 1, sizeof(zend_function_entry));
            if (methods) {
                for (int m = 0; m < mcount; m++) {
                    methods[m].fname = oxphp_bridge_get_enum_method_name(i, m);
                    methods[m].handler = ZEND_FN(oxphp_method_dispatch);
                    int rt = oxphp_bridge_get_enum_method_return_type(i, m);
                    int rn = oxphp_bridge_get_enum_method_return_nullable(i, m);
                    int total = oxphp_bridge_get_enum_method_total(i, m);
                    int required = oxphp_bridge_get_enum_method_required(i, m);
                    int is_variadic = oxphp_bridge_get_enum_method_is_variadic(i, m);
                    const char **pnames = NULL;
                    const char **pdefaults = NULL;
                    if (total > 0) {
                        pnames = calloc(total, sizeof(const char *));
                        if (pnames) {
                            for (int p = 0; p < total; p++) {
                                pnames[p] = oxphp_bridge_get_enum_method_param_name(i, m, p);
                            }
                        }
                        pdefaults = calloc(total, sizeof(const char *));
                        if (pdefaults) {
                            for (int p = 0; p < total; p++) {
                                pdefaults[p] = oxphp_bridge_get_enum_method_param_default(i, m, p);
                            }
                        }
                    }
                    const zend_internal_arg_info *info = oxphp_build_method_arginfo(
                        required, total, is_variadic, rt, rn, pnames, pdefaults);
                    free((void *)pnames);
                    free((void *)pdefaults);
                    methods[m].arg_info = info
                        ? info
                        : (const zend_internal_arg_info *)arginfo_oxphp_method_dispatch;
                    methods[m].num_args = info ? (uint32_t)total : 0;
                    methods[m].flags = oxphp_bridge_get_enum_method_flags(i, m);
                }
            }

            /* backing: 0=unit, 4=IS_LONG, 6=IS_STRING */
            zend_class_entry *enum_ce = zend_register_internal_enum(
                fqn, backing == 0 ? IS_UNDEF : (zend_uchar)backing, methods);

            /* Implement interfaces */
            int icount = oxphp_bridge_get_enum_interface_count(i);
            for (int j = 0; j < icount; j++) {
                const char *ifqn = oxphp_bridge_get_enum_interface_fqn(i, j);
                if (ifqn) {
                    size_t ilen = strlen(ifqn);
                    char *lc = emalloc(ilen + 1);
                    zend_str_tolower_copy(lc, ifqn, ilen);
                    zend_class_entry *iface_ce = zend_hash_str_find_ptr(CG(class_table), lc, ilen);
                    efree(lc);
                    if (iface_ce) {
                        zend_class_implements(enum_ce, 1, iface_ce);
                    }
                }
            }

            /* Add cases */
            int ccount = oxphp_bridge_get_enum_case_count(i);
            for (int c = 0; c < ccount; c++) {
                const char *cname = oxphp_bridge_get_enum_case_name(i, c);
                const char *cval = oxphp_bridge_get_enum_case_value(i, c);
                if (!cname) continue;

                if (backing == 0) {
                    /* Unit enum */
                    zend_enum_add_case_cstr(enum_ce, cname, NULL);
                } else if (backing == 4) {
                    /* Int-backed */
                    zval zv;
                    ZVAL_LONG(&zv, cval ? strtol(cval, NULL, 10) : 0);
                    zend_enum_add_case_cstr(enum_ce, cname, &zv);
                } else if (backing == 6) {
                    /* String-backed */
                    zval zv;
                    ZVAL_STRING(&zv, cval ? cval : "");
                    zend_enum_add_case_cstr(enum_ce, cname, &zv);
                    zval_ptr_dtor(&zv);
                }
            }

            free(methods);
        }
    }

    /* Register OxPHP\Shared\Shareable interface BEFORE plugin classes so
     * `.implements("OxPHP\\Shared\\Shareable")` on Counter/Flag/Once can
     * resolve during the plugin class registration loop below. Without
     * this the interface lookup in the loop returns NULL and
     * zend_class_implements is skipped silently. */
    if (oxphp_shareable_register_ce() == FAILURE) {
        return FAILURE;
    }

    /* ═══════════════════════════════════════════════════════════
     * Register plugin classes
     * ═══════════════════════════════════════════════════════════ */
    {
        int cls_count = oxphp_bridge_get_plugin_class_count();
        if (cls_count > 0) {
            /* Initialize custom object infrastructure in the bridge */
            oxphp_plugin_init_custom_objects(cls_count);

            for (int i = 0; i < cls_count; i++) {
                const char *fqn = oxphp_bridge_get_class_fqn(i);
                const char *parent_fqn = oxphp_bridge_get_class_parent(i);
                uint32_t cls_flags = oxphp_bridge_get_class_flags(i);
                int has_custom = oxphp_bridge_get_class_has_custom_object(i);
                if (!fqn) continue;

                /* Build method entries */
                int mcount = oxphp_bridge_get_class_method_count(i);
                zend_function_entry *methods = calloc(mcount + 1, sizeof(zend_function_entry));
                if (methods) {
                    for (int m = 0; m < mcount; m++) {
                        methods[m].fname = oxphp_bridge_get_class_method_name(i, m);
                        methods[m].handler = ZEND_FN(oxphp_method_dispatch);
                        int rt = oxphp_bridge_get_class_method_return_type(i, m);
                        int rn = oxphp_bridge_get_class_method_return_nullable(i, m);
                        int total = oxphp_bridge_get_class_method_total(i, m);
                        int required = oxphp_bridge_get_class_method_required(i, m);
                        int is_variadic = oxphp_bridge_get_class_method_is_variadic(i, m);
                        const char **pnames = NULL;
                        const char **pdefaults = NULL;
                        if (total > 0) {
                            pnames = calloc(total, sizeof(const char *));
                            if (pnames) {
                                for (int p = 0; p < total; p++) {
                                    pnames[p] = oxphp_bridge_get_class_method_param_name(i, m, p);
                                }
                            }
                            pdefaults = calloc(total, sizeof(const char *));
                            if (pdefaults) {
                                for (int p = 0; p < total; p++) {
                                    pdefaults[p] = oxphp_bridge_get_class_method_param_default(i, m, p);
                                }
                            }
                        }
                        const zend_internal_arg_info *info = oxphp_build_method_arginfo(
                            required, total, is_variadic, rt, rn, pnames, pdefaults);
                        free((void *)pnames);
                        free((void *)pdefaults);
                        methods[m].arg_info = info
                            ? info
                            : (const zend_internal_arg_info *)arginfo_oxphp_method_dispatch;
                        methods[m].num_args = info ? (uint32_t)total : 0;
                        methods[m].flags = oxphp_bridge_get_class_method_visibility(i, m)
                                         | oxphp_bridge_get_class_method_flags(i, m);
                    }
                }

                zend_class_entry tmp_ce;

                /* Look up parent class entry if specified.
                 * During MINIT, zend_lookup_class() is unsafe (triggers autoload/executor init).
                 * Use direct class_table lookup instead. Names must be lowercased for the
                 * hash lookup (PHP class names are case-insensitive). */
                zend_class_entry *parent_ce = NULL;
                if (parent_fqn) {
                    size_t parent_len = strlen(parent_fqn);
                    char *lc_parent = emalloc(parent_len + 1);
                    zend_str_tolower_copy(lc_parent, parent_fqn, parent_len);
                    parent_ce = zend_hash_str_find_ptr(CG(class_table), lc_parent, parent_len);
                    efree(lc_parent);
                }

                INIT_CLASS_ENTRY_EX(tmp_ce, fqn, strlen(fqn), methods);
                zend_class_entry *cls_ce = zend_register_internal_class_ex(&tmp_ce, parent_ce);

                /* Wire BorrowedProxy CE for async borrow mechanism */
                if (strcmp(fqn, "OxPHP\\Async\\BorrowedProxy") == 0) {
                    oxphp_bridge_set_borrow_proxy_ce(cls_ce);
                }

                /* Apply class flags */
                cls_ce->ce_flags |= cls_flags;

                /* Store CE in our lookup array */
                oxphp_plugin_set_class_ce(i, cls_ce);

                /* Set up object handlers */
                zend_object_handlers *handlers = oxphp_plugin_get_handlers(i);
                if (has_custom) {
                    cls_ce->create_object = oxphp_plugin_create_object;
                    handlers->free_obj = oxphp_plugin_free_object;
                    handlers->clone_obj = oxphp_plugin_clone_object;
                    cls_ce->default_object_handlers = handlers;
                }
                /* No `else`: for classes without custom storage, leave
                 * default_object_handlers inherited from the parent.
                 * Overriding with our custom-handlers slot (which has
                 * offset = offsetof(oxphp_custom_object, std) = 16 to
                 * reach the outer wrapper) would poison plain zend_object
                 * allocations (e.g. `new TypeException()` created via
                 * zend_throw_exception), since those objects have no
                 * oxphp_custom_object prefix — PHP's property/GC paths
                 * read `handlers->offset` and compute a wrong outer ptr,
                 * causing SIGSEGV once the exception is freed. */

                /* Implement interfaces */
                int icount = oxphp_bridge_get_class_interface_count(i);
                for (int j = 0; j < icount; j++) {
                    const char *ifqn = oxphp_bridge_get_class_interface_fqn(i, j);
                    if (ifqn) {
                        size_t ilen = strlen(ifqn);
                        char *lc = emalloc(ilen + 1);
                        zend_str_tolower_copy(lc, ifqn, ilen);
                        zend_class_entry *iface_ce = zend_hash_str_find_ptr(CG(class_table), lc, ilen);
                        efree(lc);
                        if (iface_ce) {
                            zend_class_implements(cls_ce, 1, iface_ce);
                        }
                    }
                }

                /* Declare properties */
                int pcount = oxphp_bridge_get_class_property_count(i);
                for (int p = 0; p < pcount; p++) {
                    const char *pname = oxphp_bridge_get_class_property_name(i, p);
                    uint32_t pvis = oxphp_bridge_get_class_property_visibility(i, p);
                    uint32_t pmods = oxphp_bridge_get_class_property_modifiers(i, p);
                    const char *pdefault = oxphp_bridge_get_class_property_default(i, p);
                    if (!pname) continue;

                    uint32_t access = pvis | pmods;
                    if (pdefault) {
                        /* Try to parse as int, float, bool, null, or fall back to string */
                        char *endptr;
                        long lval = strtol(pdefault, &endptr, 10);
                        if (*endptr == '\0' && pdefault[0] != '\0') {
                            zend_declare_property_long(cls_ce, pname, strlen(pname), lval, access);
                        } else if (strcmp(pdefault, "true") == 0) {
                            zend_declare_property_bool(cls_ce, pname, strlen(pname), 1, access);
                        } else if (strcmp(pdefault, "false") == 0) {
                            zend_declare_property_bool(cls_ce, pname, strlen(pname), 0, access);
                        } else if (strcmp(pdefault, "null") == 0) {
                            zend_declare_property_null(cls_ce, pname, strlen(pname), access);
                        } else {
                            double dval = strtod(pdefault, &endptr);
                            if (*endptr == '\0' && pdefault[0] != '\0') {
                                zend_declare_property_double(cls_ce, pname, strlen(pname), dval, access);
                            } else {
                                zend_declare_property_string(cls_ce, pname, strlen(pname), pdefault, access);
                            }
                        }
                    } else {
                        zend_declare_property_null(cls_ce, pname, strlen(pname), access);
                    }
                }

                /* Declare class constants */
                int kcount = oxphp_bridge_get_class_constant_count(i);
                for (int k = 0; k < kcount; k++) {
                    const char *kname = oxphp_bridge_get_class_constant_name(i, k);
                    const char *kval = oxphp_bridge_get_class_constant_value(i, k);
                    if (!kname || !kval) continue;

                    zval zv;
                    char *endptr;
                    long lval = strtol(kval, &endptr, 10);
                    if (*endptr == '\0' && kval[0] != '\0') {
                        ZVAL_LONG(&zv, lval);
                    } else if (strcmp(kval, "true") == 0) {
                        ZVAL_TRUE(&zv);
                    } else if (strcmp(kval, "false") == 0) {
                        ZVAL_FALSE(&zv);
                    } else if (strcmp(kval, "null") == 0) {
                        ZVAL_NULL(&zv);
                    } else {
                        ZVAL_STRING(&zv, kval);
                    }
                    zend_declare_class_constant(cls_ce, kname, strlen(kname), &zv);
                }

                free(methods);
            }
        }
    }

    /* ═══════════════════════════════════════════════════════════
     * Register plugin attributes
     * ═══════════════════════════════════════════════════════════ */
    {
        int attr_count = oxphp_bridge_get_plugin_attribute_count();
        for (int i = 0; i < attr_count; i++) {
            const char *fqn = oxphp_bridge_get_attribute_fqn(i);
            uint32_t targets = oxphp_bridge_get_attribute_targets(i);
            int is_repeatable = oxphp_bridge_get_attribute_is_repeatable(i);
            if (!fqn) continue;

            /* Attributes are registered as internal classes first,
             * then marked as attributes via zend_mark_internal_attribute(). */

            /* Build param entries as constructor arginfo — for now just use variadic */
            zend_function_entry *attr_methods = calloc(1, sizeof(zend_function_entry));
            /* sentinel only — no methods needed for simple attributes */

            zend_class_entry tmp_ce;
            INIT_CLASS_ENTRY_EX(tmp_ce, fqn, strlen(fqn), attr_methods);
            zend_class_entry *attr_ce = zend_register_internal_class(&tmp_ce);

            /* Mark as attribute with targets */
            attr_ce->ce_flags |= ZEND_ACC_NO_DYNAMIC_PROPERTIES;

            /* Build the target flags for registration */
            uint32_t attr_flags = targets;
            if (is_repeatable) {
                attr_flags |= ZEND_ATTRIBUTE_IS_REPEATABLE;
            }

            zend_internal_attribute *attr = zend_internal_attribute_register(attr_ce, attr_flags);
            (void)attr;

            /* Declare attribute properties */
            int pcount = oxphp_bridge_get_attribute_property_count(i);
            for (int p = 0; p < pcount; p++) {
                const char *pname = oxphp_bridge_get_attribute_property_name(i, p);
                uint32_t pvis = oxphp_bridge_get_attribute_property_visibility(i, p);
                if (pname) {
                    zend_declare_property_null(attr_ce, pname, strlen(pname), pvis);
                }
            }

            free(attr_methods);
        }
    }

    zend_class_entry ce;

    /* OxPHP\Http\Exception\NoActiveRequestException */
    INIT_NS_CLASS_ENTRY(ce, "OxPHP\\Http\\Exception", "NoActiveRequestException", NULL);
    oxphp_no_active_request_ce = zend_register_internal_class_ex(&ce, spl_ce_RuntimeException);

    /* OxPHP\Http\Exception\AsyncContextException extends NoActiveRequestException */
    INIT_NS_CLASS_ENTRY(ce, "OxPHP\\Http\\Exception", "AsyncContextException", NULL);
    oxphp_async_context_exc_ce = zend_register_internal_class_ex(&ce, oxphp_no_active_request_ce);

    /* OxPHP\Http\Exception\WorkerIdleException extends NoActiveRequestException */
    INIT_NS_CLASS_ENTRY(ce, "OxPHP\\Http\\Exception", "WorkerIdleException", NULL);
    oxphp_worker_idle_exc_ce = zend_register_internal_class_ex(&ce, oxphp_no_active_request_ce);

    /* OxPHP\Server\Exception\InvalidServeContextException extends \RuntimeException */
    INIT_NS_CLASS_ENTRY(ce, "OxPHP\\Server\\Exception", "InvalidServeContextException", NULL);
    oxphp_invalid_serve_ctx_exc_ce = zend_register_internal_class_ex(&ce, spl_ce_RuntimeException);

    /* OxPHP\Server\Worker — final, non-cloneable. Methods added by subsequent
     * tasks via the file-scope oxphp_worker_methods table. */
    {
        zend_class_entry tmp_worker_ce;
        INIT_CLASS_ENTRY(tmp_worker_ce, "OxPHP\\Server\\Worker", oxphp_worker_methods);
        oxphp_worker_ce = zend_register_internal_class(&tmp_worker_ce);
        oxphp_worker_ce->ce_flags |= ZEND_ACC_FINAL;

        memcpy(&oxphp_worker_object_handlers, zend_get_std_object_handlers(),
               sizeof(zend_object_handlers));
        oxphp_worker_object_handlers.clone_obj = oxphp_worker_clone_object;
        oxphp_worker_ce->default_object_handlers = &oxphp_worker_object_handlers;
    }

    /* ─── HTTP Interfaces (must register before classes) ───── */
    {
        zend_class_entry tmp_ce;

        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Http", "AttributesInterface",
            oxphp_http_attributes_iface_methods);
        oxphp_http_attributes_iface_ce = zend_register_internal_interface(&tmp_ce);

        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Http", "SessionInterface",
            oxphp_http_session_iface_methods);
        oxphp_http_session_iface_ce = zend_register_internal_interface(&tmp_ce);

        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Http", "UploadedFileInterface",
            oxphp_http_uploaded_file_iface_methods);
        oxphp_http_uploaded_file_iface_ce = zend_register_internal_interface(&tmp_ce);

        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Http", "TraceContextInterface",
            oxphp_http_trace_context_iface_methods);
        oxphp_http_trace_context_iface_ce = zend_register_internal_interface(&tmp_ce);

        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Http", "RequestInterface",
            oxphp_http_request_iface_methods);
        oxphp_http_request_iface_ce = zend_register_internal_interface(&tmp_ce);
    }

    /* OxPHP\Http\Request */
    {
        zend_class_entry tmp_ce;
        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Http", "Request",
            oxphp_http_request_methods);
        oxphp_http_request_ce = zend_register_internal_class(&tmp_ce);
        oxphp_http_request_ce->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NOT_SERIALIZABLE;
        zend_class_implements(oxphp_http_request_ce, 1, oxphp_http_request_iface_ce);
        memcpy(&oxphp_http_request_handlers, &std_object_handlers, sizeof(zend_object_handlers));
        oxphp_http_request_handlers.offset = offsetof(oxphp_http_request_obj, std);
        oxphp_http_request_handlers.clone_obj = NULL;
        oxphp_http_request_ce->create_object = oxphp_http_request_create;
        oxphp_http_request_ce->default_object_handlers = &oxphp_http_request_handlers;

        /* Internal cache properties (hidden, used for lazy caching) */
        zend_declare_property_null(oxphp_http_request_ce,
            "_query_cache", sizeof("_query_cache")-1, ZEND_ACC_PROTECTED);
        zend_declare_property_null(oxphp_http_request_ce,
            "_payload_cache", sizeof("_payload_cache")-1, ZEND_ACC_PROTECTED);
        zend_declare_property_bool(oxphp_http_request_ce,
            "_payload_parsed", sizeof("_payload_parsed")-1, 0, ZEND_ACC_PROTECTED);
        zend_declare_property_null(oxphp_http_request_ce,
            "_attributes", sizeof("_attributes")-1, ZEND_ACC_PROTECTED);
    }

    /* OxPHP\Http\Attributes */
    {
        zend_class_entry tmp_ce;
        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Http", "Attributes",
            oxphp_http_attributes_methods);
        oxphp_http_attributes_ce = zend_register_internal_class(&tmp_ce);
        oxphp_http_attributes_ce->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NOT_SERIALIZABLE;
        zend_class_implements(oxphp_http_attributes_ce, 1, oxphp_http_attributes_iface_ce);
        memcpy(&oxphp_http_attributes_handlers, &std_object_handlers, sizeof(zend_object_handlers));
        oxphp_http_attributes_handlers.clone_obj = NULL;
        oxphp_http_attributes_ce->default_object_handlers = &oxphp_http_attributes_handlers;
        zend_declare_property_null(oxphp_http_attributes_ce,
            "_store", sizeof("_store")-1, ZEND_ACC_PROTECTED);
    }

    /* OxPHP\Http\Session */
    {
        zend_class_entry tmp_ce;
        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Http", "Session",
            oxphp_http_session_methods);
        oxphp_http_session_ce = zend_register_internal_class(&tmp_ce);
        oxphp_http_session_ce->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NOT_SERIALIZABLE;
        zend_class_implements(oxphp_http_session_ce, 1, oxphp_http_session_iface_ce);
        memcpy(&oxphp_http_session_handlers, &std_object_handlers, sizeof(zend_object_handlers));
        oxphp_http_session_handlers.clone_obj = NULL;
        oxphp_http_session_ce->default_object_handlers = &oxphp_http_session_handlers;
    }

    /* OxPHP\Http\UploadedFile */
    {
        zend_class_entry tmp_ce;
        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Http", "UploadedFile",
            oxphp_http_uploaded_file_methods);
        oxphp_http_uploaded_file_ce = zend_register_internal_class(&tmp_ce);
        oxphp_http_uploaded_file_ce->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NOT_SERIALIZABLE;
        zend_class_implements(oxphp_http_uploaded_file_ce, 1, oxphp_http_uploaded_file_iface_ce);
        memcpy(&oxphp_http_uploaded_file_handlers, &std_object_handlers, sizeof(zend_object_handlers));
        oxphp_http_uploaded_file_handlers.clone_obj = NULL;
        oxphp_http_uploaded_file_ce->default_object_handlers = &oxphp_http_uploaded_file_handlers;

        zend_declare_property_string(oxphp_http_uploaded_file_ce,
            "name", sizeof("name")-1, "", ZEND_ACC_PROTECTED);
        zend_declare_property_string(oxphp_http_uploaded_file_ce,
            "clientType", sizeof("clientType")-1, "", ZEND_ACC_PROTECTED);
        zend_declare_property_long(oxphp_http_uploaded_file_ce,
            "size", sizeof("size")-1, 0, ZEND_ACC_PROTECTED);
        zend_declare_property_string(oxphp_http_uploaded_file_ce,
            "tmpPath", sizeof("tmpPath")-1, "", ZEND_ACC_PROTECTED);
        zend_declare_property_long(oxphp_http_uploaded_file_ce,
            "error", sizeof("error")-1, 4 /* UPLOAD_ERR_NO_FILE */, ZEND_ACC_PROTECTED);
        zend_declare_property_null(oxphp_http_uploaded_file_ce,
            "_type", sizeof("_type")-1, ZEND_ACC_PROTECTED);
        zend_declare_property_null(oxphp_http_uploaded_file_ce,
            "_movedTo", sizeof("_movedTo")-1, ZEND_ACC_PROTECTED);
    }

    /* OxPHP\Http\TraceContext */
    {
        zend_class_entry tmp_ce;
        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Http", "TraceContext",
            oxphp_http_trace_context_methods);
        oxphp_http_trace_context_ce = zend_register_internal_class(&tmp_ce);
        oxphp_http_trace_context_ce->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NOT_SERIALIZABLE;
        zend_class_implements(oxphp_http_trace_context_ce, 1, oxphp_http_trace_context_iface_ce);

        /* Typed as the getters return: array_walk() gives a reference to a
         * typed property its type, so a write through it is coerced or
         * refused and the getters' return types hold. */
        zval def;
        zend_string *name;

        ZVAL_EMPTY_STRING(&def);
        name = zend_string_init("traceId", sizeof("traceId")-1, 1);
        zend_declare_typed_property(oxphp_http_trace_context_ce, name, &def,
            ZEND_ACC_PROTECTED, NULL, (zend_type) ZEND_TYPE_INIT_MASK(MAY_BE_STRING));
        zend_string_release(name);

        name = zend_string_init("spanId", sizeof("spanId")-1, 1);
        zend_declare_typed_property(oxphp_http_trace_context_ce, name, &def,
            ZEND_ACC_PROTECTED, NULL, (zend_type) ZEND_TYPE_INIT_MASK(MAY_BE_STRING));
        zend_string_release(name);

        name = zend_string_init("traceparent", sizeof("traceparent")-1, 1);
        zend_declare_typed_property(oxphp_http_trace_context_ce, name, &def,
            ZEND_ACC_PROTECTED, NULL, (zend_type) ZEND_TYPE_INIT_MASK(MAY_BE_STRING));
        zend_string_release(name);

        ZVAL_NULL(&def);
        name = zend_string_init("parentSpanId", sizeof("parentSpanId")-1, 1);
        zend_declare_typed_property(oxphp_http_trace_context_ce, name, &def,
            ZEND_ACC_PROTECTED, NULL, (zend_type) ZEND_TYPE_INIT_MASK(MAY_BE_STRING | MAY_BE_NULL));
        zend_string_release(name);
    }

    /* OxPHP\Shared\Shareable interface is registered earlier in MINIT
     * (before the plugin class loop) so .implements() can resolve during
     * plugin class registration — see the earlier oxphp_shareable_register_ce
     * call for rationale. */

    /* OxPHP\Decorator\AttributeInterface */
    {
        zend_class_entry tmp_ce;
        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Decorator", "AttributeInterface",
            oxphp_decorator_interface_methods);
        oxphp_decorator_interface_ce = zend_register_internal_interface(&tmp_ce);
    }

    /* OxPHP\Decorator\Context */
    {
        zend_class_entry tmp_ce;
        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Decorator", "Context",
            oxphp_decorator_context_methods);
        oxphp_decorator_context_ce = zend_register_internal_class(&tmp_ce);
        oxphp_decorator_context_ce->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NOT_SERIALIZABLE;
        memcpy(&oxphp_decorator_context_handlers, &std_object_handlers, sizeof(zend_object_handlers));
        oxphp_decorator_context_handlers.offset = offsetof(oxphp_dec_ctx_object, std);
        oxphp_decorator_context_handlers.clone_obj = NULL;
        oxphp_decorator_context_ce->create_object = oxphp_dec_ctx_create;
        oxphp_decorator_context_ce->default_object_handlers = &oxphp_decorator_context_handlers;

        /* Declare public properties with string defaults */
        zend_declare_property_string(oxphp_decorator_context_ce, "target", sizeof("target")-1, "", ZEND_ACC_PUBLIC);
        zend_declare_property_string(oxphp_decorator_context_ce, "class", sizeof("class")-1, "", ZEND_ACC_PUBLIC);
        zend_declare_property_string(oxphp_decorator_context_ce, "method", sizeof("method")-1, "", ZEND_ACC_PUBLIC);
        zend_declare_property_string(oxphp_decorator_context_ce, "function", sizeof("function")-1, "", ZEND_ACC_PUBLIC);
        zend_declare_property_long(oxphp_decorator_context_ce, "objectId", sizeof("objectId")-1, 0, ZEND_ACC_PUBLIC);
        zend_declare_property_string(oxphp_decorator_context_ce, "requestId", sizeof("requestId")-1, "", ZEND_ACC_PUBLIC);
        zend_declare_property_string(oxphp_decorator_context_ce, "traceId", sizeof("traceId")-1, "", ZEND_ACC_PUBLIC);

        /* Internal properties (hidden from userland reflection, prefixed with _) */
        zend_declare_property_null(oxphp_decorator_context_ce, "_result", sizeof("_result")-1, ZEND_ACC_PROTECTED);
        zend_declare_property_bool(oxphp_decorator_context_ce, "_has_result", sizeof("_has_result")-1, 0, ZEND_ACC_PROTECTED);
    }

    /* OxPHP\Decorator\RejectedException */
    {
        zend_class_entry tmp_ce;
        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Decorator", "RejectedException", NULL);
        oxphp_decorator_rejected_ce = zend_register_internal_class_ex(&tmp_ce, zend_ce_exception);
    }

    /* OxPHP\Decorator\StackOverflowException */
    {
        zend_class_entry tmp_ce;
        INIT_NS_CLASS_ENTRY(tmp_ce, "OxPHP\\Decorator", "StackOverflowException", NULL);
        oxphp_decorator_stack_overflow_ce = zend_register_internal_class_ex(&tmp_ce, zend_ce_exception);
    }

    /* Not through the Observer API: with any observer of calls registered, the
     * VM runs every call and return of the process through slower handlers
     * (zend_vm_gen.php, 8.4.29, 8.5.14, 8.6.1), decorated or not. */
    oxphp_dec_op_array_slot = zend_get_op_array_extension_handle("oxphp decorators");
    oxphp_dec_prev_ast_process = zend_ast_process;
    zend_ast_process = oxphp_dec_ast_process;
    memcpy(&oxphp_dec_guard_handlers, &std_object_handlers, sizeof(zend_object_handlers));
    oxphp_dec_guard_handlers.free_obj = oxphp_dec_guard_free;
    oxphp_dec_guard_handlers.clone_obj = NULL;
    oxphp_dec_fiber_slot = zend_get_resource_handle("oxphp decorators");
    if (oxphp_dec_fiber_slot >= 0) {
        zend_observer_fiber_init_register(oxphp_dec_fiber_init);
    }
    zend_observer_fiber_destroy_register(oxphp_dec_fiber_destroy);

    oxphp_scope_callable_check_register();

    /* Register profiler observer. The init callback always returns
     * handlers for user functions; the begin/end pair early-returns
     * when g_prof.mode != PROFILE_ALL.
     *
     * Gated at compile time on OXPHP_WITH_PROFILER (Cargo feature
     * plugin-profiler) and at startup on the plugin: PHP takes no observer
     * once it has started. */
#ifdef OXPHP_WITH_PROFILER
    if (oxphp_bridge_profiler_enabled()) {
        zend_observer_fcall_register(oxphp_profiler_observer_init);
    }
#endif

    /* With an async pool, its startup registers the entry check's observer,
     * after those of the modules and of the zend_extensions php.ini loads. */
    zend_register_extension(&oxphp_entry_check_extension, NULL);

    /* Register fiber-await callback so Rust can call it via the bridge. */
    oxphp_bridge_set_fiber_await(oxphp_fiber_suspend_for_await);
    oxphp_bridge_set_in_fiber_check(oxphp_in_oxphp_fiber);
    oxphp_bridge_set_task_trace_getter(oxphp_current_task_trace);
    oxphp_bridge_set_request_end_check(oxphp_request_end_pending);
    oxphp_bridge_set_decorator_abandon(oxphp_decorator_frames_abandon);
    oxphp_bridge_set_fiber_yield(oxphp_fiber_suspend_for_yield);
    oxphp_bridge_set_fiber_sleep(oxphp_fiber_sleep_us);
    oxphp_bridge_set_fiber_fd_wait(oxphp_fiber_fd_wait);
    oxphp_bridge_set_current_fiber_id_fn(oxphp_fiber_current_id);
    oxphp_bridge_set_current_task_code_in_request_memory_fn(
        oxphp_fiber_current_task_code_in_request_memory);
    oxphp_bridge_set_async_io_backoff_fn(oxphp_async_io_backoff_bridge);
    oxphp_bridge_set_async_next_deadline_fn(oxphp_async_sched_next_deadline_ns);
    oxphp_bridge_set_cancel_mark_fn(oxphp_mark_cancelled_bailout);

    /* Build the callable that fibers run as. Once per process, before any
     * fiber exists. */
    oxphp_fiber_minit();

    oxphp_stream_size_guard_install();

    /* Register async-task scheduler callbacks: the Rust fiber-mode async
     * driver reaches the scheduler through these. */
    oxphp_bridge_set_async_sched_callbacks(
        oxphp_async_sched_spawn,
        oxphp_async_sched_tick,
        oxphp_async_sched_poll_completed,
        oxphp_async_sched_release,
        oxphp_async_sched_cancel,
        oxphp_async_sched_drain_output);

    /* Sub-design A: chain into Zend's interrupt mechanism so cancellation
     * reasons cause clean bailout at the next opcode boundary. */
    orig_zend_interrupt_function = zend_interrupt_function;
    zend_interrupt_function = oxphp_zend_interrupt_handler;

    /* Install the max_execution_time ini hook. */
    zend_ini_entry *me_entry = zend_hash_str_find_ptr(
        EG(ini_directives),
        "max_execution_time",
        sizeof("max_execution_time") - 1);
    if (me_entry) {
        orig_OnUpdateTimeout = me_entry->on_modify;
        me_entry->on_modify = oxphp_OnUpdateTimeout;
    } else {
        oxphp_log_server("oxphp: max_execution_time directive not found at startup; "
                         "set_time_limit() integration disabled");
        /* Continue startup — PHP's default OnUpdateTimeout still works. */
    }

    /* Last: all extensions (standard included) have registered their
     * functions by now; worker threads have not started yet. */
    oxphp_filter_guard_install();
#if PHP_VERSION_ID >= 80600
    oxphp_filter_checks_install();
#endif
    oxphp_request_parse_body_guard_install();
    oxphp_fclose_hook_install();
    oxphp_array_multisort_guard_install();
    oxphp_scan_guards_install();
    oxphp_session_gate_install();
    oxphp_exception_handler_hooks_install();
    oxphp_error_handler_hooks_install();
    oxphp_hook_swap("pcntl_signal", sizeof("pcntl_signal") - 1,
                    oxphp_pcntl_signal_hook, &oxphp_orig_pcntl_signal);
#ifdef HAVE_PUTENV
    oxphp_putenv_hook_install();
#endif
    oxphp_chdir_hook_install();
    oxphp_hook_swap("unregister_tick_function", sizeof("unregister_tick_function") - 1,
                    oxphp_unregister_tick_function_hook, &oxphp_orig_unregister_tick_function);
    oxphp_umask_minit();
    oxphp_hook_swap("umask", sizeof("umask") - 1, oxphp_umask_replacement, &oxphp_orig_umask);
    oxphp_hook_swap(ZEND_STRL("mb_regex_encoding"), oxphp_mb_regex_encoding_hook,
                    &oxphp_orig_mb_regex_encoding);
    oxphp_setlocale_hook_install();
    oxphp_define_hook_install();
    oxphp_curl_hooks_install();
    oxphp_runtime_hooks_install();
    oxphp_request_body_hook_install();
    oxphp_pool_statics_register(module_number);

    /* APM hook approval — validates targets against loaded extensions and
     * records the handler each one is to call. No handler replacement here;
     * that happens per-thread in RINIT.
     *
     * After every handler swap above, not before: the handler recorded here is
     * the one the APM wrapper calls. The runtime hooks replace several of the
     * same methods (PDO::query, mysqli::prepare, the Redis commands, ...) with
     * handlers that claim the connection for the calling fiber, and a wrapper
     * that recorded the extension's own handler first would call around that
     * claim, letting two fibers use one connection at once. Recorded here, the
     * call runs wrapper, then claim, then the extension, and a span includes
     * any wait for the connection. */
    oxphp_apm_approve_registered_hooks();

    return SUCCESS;
}
/* }}} */

/* {{{ MSHUTDOWN — clear ox_shared class_entry cache */
PHP_MSHUTDOWN_FUNCTION(oxphp_sapi)
{
    oxphp_request_body_hook_restore();
    oxphp_runtime_hooks_restore();
    oxphp_session_gate_restore();
    oxphp_exception_handler_hooks_restore();
    oxphp_error_handler_hooks_restore();
    oxphp_hook_restore("pcntl_signal", sizeof("pcntl_signal") - 1, oxphp_orig_pcntl_signal);
    oxphp_curl_hooks_restore();
    oxphp_define_hook_restore();
    oxphp_setlocale_hook_restore();
    oxphp_chdir_hook_restore();
    oxphp_hook_restore("unregister_tick_function", sizeof("unregister_tick_function") - 1,
                       oxphp_orig_unregister_tick_function);
    oxphp_orig_unregister_tick_function = NULL;
    oxphp_hook_restore("umask", sizeof("umask") - 1, oxphp_orig_umask);
    oxphp_orig_umask = NULL;
    oxphp_hook_restore(ZEND_STRL("mb_regex_encoding"), oxphp_orig_mb_regex_encoding);
    oxphp_orig_mb_regex_encoding = NULL;
#ifdef HAVE_PUTENV
    oxphp_putenv_hook_restore();
#endif
    oxphp_array_multisort_guard_restore();
    oxphp_scan_guards_restore();
    oxphp_fclose_hook_restore();
    oxphp_request_parse_body_guard_restore();
#if PHP_VERSION_ID >= 80600
    oxphp_filter_checks_restore();
#endif
    oxphp_filter_guard_restore();
    oxphp_shareable_unregister_ce();
    return SUCCESS;
}
/* }}} */

/* {{{ RINIT — per-thread APM hook installation */
PHP_RINIT_FUNCTION(oxphp_sapi)
{
    oxphp_apm_install_on_thread();  /* no-op after first call per thread */
    oxphp_locale_thread_activate();

    if (oxphp_net_installed) {
        pthread_once(&oxphp_net_probe_once, oxphp_net_capture_tables);
    }

    /* Defensive: clear the per-thread aggregate-exception buffer in case
     * a prior request faulted between aggregate_push and the trailing
     * aggregate_clear in oxphp_bridge_aggregate_throw{,_timeout} (e.g.
     * a fatal during array_init or zend_throw_exception_object). The
     * normal happy/error paths already clear; this is belt-and-suspenders
     * so a stranded entry can't bleed into a new request. */
    oxphp_bridge_aggregate_clear();

    oxphp_cancel_delivered_outside_fiber = OXPHP_UNWOUND_NONE;
    oxphp_exception_handler_wrapping = false;

    oxphp_pool_statics_activate();

    if (oxphp_bridge_is_worker_mode()) {
        oxphp_ini_watch_changes();
#ifdef HAVE_PUTENV
        oxphp_putenv_hold_bootstraps(true);
#endif
    }

    return SUCCESS;
}
/* }}} */

/* {{{ RSHUTDOWN — cleanup outstanding async promises */
PHP_RSHUTDOWN_FUNCTION(oxphp_sapi)
{
    oxphp_curl_scopes_free();

    /* Tear down this thread's async task scheduler (if any). The async worker
     * runs a single long-lived request, so this fires once at thread exit while
     * the heap is still live — freeing fiber C stacks and task payload that
     * would otherwise leak across worker respawns. No-op on HTTP/CLI threads. */
    oxphp_async_sched_shutdown();

    oxphp_fiber_pcntl_forget_entries();

    /* Cleanup any outstanding promises not awaited by user code. */
    oxphp_bridge_cleanup_outstanding_promises();

    oxphp_curl_members_destroy();
    oxphp_redis_binds_destroy();

    /* Before the executor's shutdown frees the code that the decorators of
     * those calls are found by. */
    oxphp_dec_stacks_end();

    /* Clear decorator instance cache — zvals are dtor'd by the HT's
     * registered destructor, we just need to empty the table. */
    if (decorator_instance_cache_initialized) {
        zend_hash_clean(&decorator_instance_cache_ht);
    }

    /* Release the request's Worker instance while its object store is alive.
     * Last, and the slot is emptied before the release, so that whatever the
     * release runs cannot leave the slot naming an object being freed. */
    if (!Z_ISUNDEF(oxphp_worker_singleton)) {
        zval worker;
        ZVAL_COPY_VALUE(&worker, &oxphp_worker_singleton);
        ZVAL_UNDEF(&oxphp_worker_singleton);
        zval_ptr_dtor(&worker);
    }

    oxphp_fiber_forget_destructed_snapshot();

    oxphp_entry_refusal_drop();

    /* Here, not only in post-deactivate: with PHP (8.4.27, 8.5.12) basic's
     * RSHUTDOWN resets the locale before session's writes the session, and
     * this module, registered by extension= after the built-in session, shuts
     * down before it too. After the Worker release, so that destructors it
     * runs keep the request's locale. */
    oxphp_locale_request_end();

    return SUCCESS;
}
/* }}} */

/* {{{ post-deactivate — runs once PHP has shut the request's executor down: no
 * PHP code runs from here until the next request has started, and the heap
 * reset still ahead frees whatever the request left in it. */
ZEND_MODULE_POST_ZEND_DEACTIVATE_D(oxphp_sapi)
{
    /* Here rather than in RSHUTDOWN: the resource list is closed after that,
     * and a filter's onClose() on a php://input stream left open can call
     * request_parse_body() as it closes. The hashes are still allocated here,
     * and the engine's sapi shutdown, which unlinks the current one, is still
     * to come (php_request_shutdown(), 8.4.28 / 8.5.13 / 8.6.0). */
    oxphp_release_classic_parse_files();

    /* Forget, never release: the resource list the request-body state names
     * is gone. */
    oxphp_request_body_forget();

    /* Forget, never release: a Worker instance still cached here is one
     * RSHUTDOWN did not release — created after it ran, or left by a bailout
     * before it got that far. Releasing it now would free nothing the heap
     * reset does not, and without PHP's fast shutdown path — a debug build, for
     * one — PHP holds a reference of its own to each object it left in the
     * store, so that they show up as leaks — see oxphp_worker_singleton. */
    ZVAL_UNDEF(&oxphp_worker_singleton);

    /* Forget, never destroy: the instances were released in RSHUTDOWN, or are
     * ones a decorated call made after it created (a session save handler), and
     * the table's memory goes with the heap reset. So do the set-aside
     * exceptions the executor's shutdown has freed with every other object. */
    decorator_instance_cache_initialized = 0;
    /* Calls a fatal error abandoned after RSHUTDOWN (a session save handler)
     * are ended too, without Rust decorators of code the executor has freed.
     * Before the orphans are forgotten: this walk adds the exceptions of those
     * calls to them. */
    oxphp_dec_stacks_end();
    oxphp_dec_orphan_count = 0;
    while (oxphp_dec_stacks != NULL) {
        oxphp_dec_stack_free(oxphp_dec_stacks);
    }
    if (oxphp_dec_stacks_by_context != NULL) {
        zend_hash_destroy(oxphp_dec_stacks_by_context);
        FREE_HASHTABLE(oxphp_dec_stacks_by_context);
        oxphp_dec_stacks_by_context = NULL;
    }

    /* Again, for a setlocale() from PHP code that ran after RSHUTDOWN reset the
     * locale — a session save handler — so that it ends with the request. */
    oxphp_locale_request_end();

    /* Where the request ends with PHP's shutdown, the mask it set ends here,
     * past the last of its PHP code, a session save handler included. */
    oxphp_umask_end();

    /* Tables a cURL call made after RSHUTDOWN — from a session save handler, say,
     * whose module shuts down after this one — opened: the arena they are in goes
     * with the heap reset. The same for the Redis bindings. */
    oxphp_curl_members = NULL;
    oxphp_curl_multis = NULL;
    oxphp_redis_binds = NULL;
    oxphp_redis_unconnected = NULL;

    oxphp_ini_unwatch_changes();
    oxphp_open_basedir_disown();

    /* A mark PHP code made after RSHUTDOWN. The heap reset comes after this
     * (php_request_shutdown(), 8.4.27, 8.5.12). */
    oxphp_entry_refusal_drop();

    return SUCCESS;
}
/* }}} */

/* {{{ module dependencies
 *
 * A start order rather than a need: each of these is optional and absent from
 * plenty of builds. Under RUNTIME_HOOKS=streams the database clients' entry points
 * are swapped from this module's startup, and the methods among them only on the
 * classes that exist by then: an extension creates its classes in its own startup,
 * while its plain functions are registered as soon as it is loaded. PHP starts
 * modules in the order they were loaded — compiled-in ones first, then as the ini
 * names them — rearranged only where a module declares a dependency. So a client
 * loaded from an ini file that sorts after ours would start later, and the methods
 * of its class would stay unguarded for the life of the process. Declared
 * optional, PHP starts this module after whichever of them is loaded at startup
 * and asks nothing of the ones that are not. The names are module names, matched
 * regardless of case, of the extensions that register the classes in
 * oxphp_db_guarded_classes. */
static const zend_module_dep oxphp_sapi_deps[] = {
    ZEND_MOD_OPTIONAL("pdo")
    ZEND_MOD_OPTIONAL("mysqli")
    ZEND_MOD_OPTIONAL("redis")
    ZEND_MOD_END
};
/* }}} */

/* {{{ module entry */
zend_module_entry oxphp_sapi_module_entry = {
    STANDARD_MODULE_HEADER_EX, NULL, oxphp_sapi_deps,
    PHP_OXPHP_SAPI_EXTNAME,
    oxphp_sapi_functions,
    PHP_MINIT(oxphp_sapi),
    PHP_MSHUTDOWN(oxphp_sapi),
    PHP_RINIT(oxphp_sapi),   /* RINIT */
    PHP_RSHUTDOWN(oxphp_sapi),   /* RSHUTDOWN */
    PHP_MINFO(oxphp_sapi),
    PHP_OXPHP_SAPI_VERSION,
    NO_MODULE_GLOBALS,
    ZEND_MODULE_POST_ZEND_DEACTIVATE_N(oxphp_sapi), /* post deactivate */
    STANDARD_MODULE_PROPERTIES_EX
};
/* }}} */

#ifdef COMPILE_DL_OXPHP_SAPI
ZEND_GET_MODULE(oxphp_sapi)
#endif

#ifdef OXPHP_HAVE_MYSQLND_HEADERS
/* The mirror oxphp_mysqli_link() reads, held to mysqli's own structs at build
 * time: a field that moves or changes type fails the build rather than reading
 * the wrong word. mysqli installs these headers only when it is built, so the
 * images built from this repository copy them from the PHP source they ship. A
 * build without them is warned and goes on unchecked. Last in the file: they
 * define the libmysql names as macros. */
#  if __has_include("ext/mysqli/php_mysqli_structs.h")
#    include "ext/mysqli/php_mysqli_structs.h"
#    define OXPHP_MIRRORS(ours, theirs, field)                                              \
    _Static_assert(offsetof(ours, field) == offsetof(theirs, field)                        \
                       && __builtin_types_compatible_p(__typeof__(((ours *) 0)->field),    \
                                                       __typeof__(((theirs *) 0)->field)), \
                   #ours "." #field " does not mirror " #theirs "." #field)
OXPHP_MIRRORS(oxphp_mysqli_object, mysqli_object, ptr);
OXPHP_MIRRORS(oxphp_mysqli_object, mysqli_object, zo);
OXPHP_MIRRORS(oxphp_mysqli_resource, MYSQLI_RESOURCE, ptr);
OXPHP_MIRRORS(oxphp_my_mysql, MY_MYSQL, mysql);
OXPHP_MIRRORS(oxphp_my_mysql, MY_MYSQL, hash_key);
#    undef OXPHP_MIRRORS
#  else
#    warning "ext/mysqli/php_mysqli_structs.h not found: the mirror of mysqli's structs is not checked against them"
#  endif
#endif
