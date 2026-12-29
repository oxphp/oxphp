/* ext/oxphp_fiber.h — Fiber-based request multiplexing scheduler. */
#ifndef OXPHP_FIBER_H
#define OXPHP_FIBER_H

#include "php.h"
#include "main/php_output.h" /* php_output_handler: a suspended request parks its own */
#include "ext/standard/url_scanner_ex.h" /* url_adapt_state_ex_t: and what its URL rewriter appends */
#include "zend_fibers.h"
#include "bridge/oxphp_bridge.h" /* oxphp_prof_parked_t: a suspended request parks its profile */

#include <poll.h>

/* Maximum concurrent fibers per worker thread. */
#define OXPHP_MAX_FIBERS 256

/* Maximum descriptors one fiber may wait on in a single suspension. Sized after
 * the ceiling PHP itself imposes on a multiplexed wait — its select-based path
 * refuses descriptors at or past FD_SETSIZE, which is 1024 on Linux — so that a
 * wait PHP would have accepted is never turned away here. A caller waiting on
 * that many does not put them on its stack; the array only has to outlive the
 * suspension, so a heap buffer freed after the wait is equally valid.
 *
 * Deliberately not stored inside the fiber: an inline array of this width would
 * cost 8 KiB per fiber, 2 MiB per worker thread, to spare a pointer whose
 * lifetime is already pinned by the suspension. */
#define OXPHP_MAX_WAIT_FDS 1024

struct _oxphp_fiber_scheduler;
struct oxphp_io_reg;
struct _php_stream;
struct oxphp_session_lifted;

/* Which fiber, and which of its descriptors, a readiness registration belongs
 * to — so an event can be scattered back into that fiber's own descriptor
 * array, where the waiting code reads it. One per descriptor, living beside the
 * descriptors themselves. */
struct oxphp_io_owner {
    struct _oxphp_request_fiber *fiber;
    uint32_t idx;
};

/* ─── Cancellation Delivery ────────────────────────────── */

/* How far a request has been unwound for its cancellation. What runs after an
 * unwind — its shutdown functions — is not ended by a later interrupt, with one
 * exception: a request unwound before the drain deadline for any reason (a
 * client gone at a write, a timeout, a stream ended in the soft phase) can
 * still be ended once more when the deadline passes, or its cleanup would
 * outlive the drain and last until the forced process exit. Interrupts only:
 * a write or a suspend point on such a request still ends it as before. */
typedef enum {
    OXPHP_UNWOUND_NONE = 0,
    OXPHP_UNWOUND_SOFT,     /* before the drain deadline */
    OXPHP_UNWOUND_HARD,     /* at or past it: no later interrupt ends it again */
} oxphp_unwound_t;

/* ─── Suspend Reasons ──────────────────────────────────── */

typedef enum {
    OXPHP_SUSPEND_NONE = 0,
    OXPHP_SUSPEND_AWAIT,        /* waiting for oxphp_async_await result */
    OXPHP_SUSPEND_AWAIT_ALL,    /* waiting for oxphp_async_await_all */
    OXPHP_SUSPEND_AWAIT_ANY,    /* waiting for oxphp_async_await_any */
    OXPHP_SUSPEND_SLEEP,        /* waiting for oxphp_sleep timer */
    OXPHP_SUSPEND_IO_WAIT,      /* waiting for readiness of a file descriptor */
} oxphp_suspend_reason;

/* A suspend point returns this when the fiber has to go back to PHP instead of
 * waiting there: its resume delivered a pending exception, or it may not park —
 * the request has run out of memory (see oxphp_park_refused_for_oom()), or a
 * bailout is held back for the plugin stub to raise
 * (oxphp_bridge_deferred_bailout_pending()). An exception is usually pending,
 * but not always: code on the way out may have dropped it, and a held-back
 * bailout has none. The caller must return to PHP at once and add no exception
 * of its own. */
#define OXPHP_FIBER_UNWIND (-9)

/* ─── Per-Fiber PHP State ──────────────────────────────── */

#define OXPHP_SYMBOL_GLOBAL_COUNT 6

struct oxphp_symbol_global_name {
    const char *name;
    size_t len;
};

/* The input ext/filter keeps: POST, GET and cookies. */
#define OXPHP_FILTER_INPUT_COUNT 3

/* Defined in oxphp_fiber.c; indexes php_state.symbol_globals. */
extern const struct oxphp_symbol_global_name
    oxphp_symbol_global_names[OXPHP_SYMBOL_GLOBAL_COUNT];

/* What a fiber is in the middle of, as far as the waits below the stream layer
 * are concerned: the socket stream an operation is running on, whether anything
 * freed it while the fiber waited, whether the operation is a TLS loop that cannot
 * simply be left, and whether a connect is going on, which frame it was started
 * from, and whether it has been told it was cancelled. Operations nest — a user
 * error handler or a stream notifier runs inside the one that raised it, and can
 * start another on a stream of its own — so an operation takes the whole group,
 * starts from an empty one, and gives back what it found when it ends. Held in one struct, rather than as separate fields,
 * so that taking, restoring and forgetting it are each one assignment: a field
 * added later cannot be left out of any of them.
 *
 * What an operation found is kept in the C frame of the call that began it, and
 * `outer` points there from the group that replaced it. The chain exists for one
 * reader, the close hook: the fiber can be parked in the innermost operation while
 * another fiber closes the stream an enclosing one is still inside, and a name that
 * only the innermost group carries would let that close go unnoticed. The links are
 * valid for as long as the frames they point into, so the chain is walked only
 * while the fiber is inside the operations, and is cut — the whole group zeroed —
 * wherever a bailout is recovered from, which is the one way out that walks past
 * the frames without running them.
 *
 * What the chain gives is limited by how the close hook finds the fiber: through
 * the claim on the stream, which has one holder, and through the list of socket
 * writes waiting for that holder (oxphp_stream_wait_enter). While the fiber holds
 * the claim or waits in that list, a close of any stream in the chain is seen; once
 * another fiber's operation on the same stream has taken the claim over, the close
 * finds that fiber and not this one. */
typedef struct oxphp_io_op {
    struct _php_stream *stream;
    bool stream_closed;
    bool abort_on_cancel;
    bool in_connect;
    bool connect_aborted;
    /* The engine's frame that was current when the connect began: the frame of the
     * function that asked for it. Only a wait made from that frame is the
     * connect's own; one made from a deeper one is code the connect called out
     * to — an error handler, for the warning about an unresolvable name or a bindto
     * — and is nothing this group knows about. Compared, never dereferenced. */
    const zend_execute_data *connect_frame;
    struct oxphp_io_op *outer;
} oxphp_io_op;

/* The cURL call a fiber is inside (RUNTIME_HOOKS category "curl"). `frame` is the
 * engine's frame of that call, the only frame a libcurl wait is parked from: a
 * callback's wait is on a deeper frame, and a handle destroyed outside every such
 * call waits on the thread (one the call itself frees, or a collection it sets off,
 * is parked with it). Compared, never dereferenced.
 * `cancelled` answers every later wait of the call at once, once libcurl has been
 * told a wait failed — on a cancellation or a drain kill, or on a cancellation one
 * of the transfer's callbacks took while it waited; what libcurl does on the way
 * out, closing the connection, is not waited for. `after_cancel` marks a call begun
 * after the fiber took its cancellation, a finally block's: its waits stay on the
 * thread, as without the hook. `in_wait` is up while a wait is parked, so that a
 * drain kill fails the wait instead of bailing through libcurl, which would leave
 * the handle marked as inside the call for good; the outermost call bails once it
 * is out, and a call the kill never failed, one that did not wait, does not.
 * `select` marks curl_multi_select(), whose parked wait a call from another fiber
 * may end early (oxphp_curl_end_selects).
 * A call made from inside another keeps the outer one in its C frame and puts it
 * back on the way out. */
typedef struct oxphp_curl_op {
    const zend_execute_data *frame;
    bool cancelled;
    bool after_cancel;
    bool in_wait;
    bool select;
} oxphp_curl_op;

/* A cURL call waiting for its handles, and its place in the order such calls get
 * them in (oxphp_curl_turn_is_anothers). `keys` is the call's array on its own C
 * stack, read by other fibers only while this one is suspended in the wait: the
 * first `take` are the handles the call claims, the rest up to `total` are only
 * waited for. `ticket` is 0 while the fiber is not waiting. `activity` is the
 * count a curl_multi_select() on one of the handles it claims returned while it
 * waited, if above 0 (oxphp_curl_waiters_saw_activity). */
typedef struct oxphp_curl_wait {
    void *const *keys;
    uint32_t take;
    uint32_t total;
    uint64_t ticket;
    zend_long activity;
    struct _oxphp_request_fiber *next;
} oxphp_curl_wait;

/* The engine's registration of header_register_callback(). PHP 8.6 keeps it as
 * a call cache holding its own references, SG(send_header_fcc); earlier
 * versions keep the callable, SG(callback_func), and refill the call cache
 * beside it on every call, so that cache has no need to travel. */
#if PHP_VERSION_ID >= 80600
typedef zend_fcall_info_cache oxphp_header_callback;
#else
typedef zval oxphp_header_callback;
#endif

/* Entries unlinked from BG(user_tick_functions), still in the list's own
 * allocation: put back by linking them in again, let go of through the list's
 * destructor. */
typedef struct {
    zend_llist_element *head;
    zend_llist_element *tail;
    size_t count;
} oxphp_tick_chain;

/* An encoding a request set in mbstring, taken off the thread: `set` as mbstring
 * marks one set rather than derived from default_charset, `base` the one it goes
 * back to between requests, which the directive of its name moves as well. */
typedef struct {
    bool parked;
    bool set;
    const void *current;                   /* const mbfl_encoding * */
    const void *base;
} oxphp_mb_encoding;

/* The encodings mb_http_input() names: the last input read, then one per kind. */
#define OXPHP_MB_INPUT_COUNT 5

/* What ext/soap keeps on the thread for the length of a call, plus
 * use_soap_error_handler(), which holds outside one too. Pointers are borrowed from
 * the client or server the call is made on. */
typedef struct {
    HashTable *typemap;
    int cur_uniq_ns;
    int soap_version;
    void *sdl;                             /* sdlPtr */
    char *error_code;
    zval error_object;
    bool use_soap_error_handler;
    void *encoding;                        /* xmlCharEncodingHandlerPtr */
    HashTable *class_map;
    int features;
    int cur_uniq_ref;
    unsigned int decode_depth;
} oxphp_soap_call;

/* Written on suspend only (oxphp_fiber_save_php_state) and read only while that
 * fiber is suspended — see oxphp_scheduler_start_fiber for why handing a fiber a
 * NEW request restores none of it. Holds no Zend VM state: zend_fiber_switch_context
 * carries that itself, per switching frame. */
typedef struct {
    /* Superglobals: saved PG(http_globals) values. TRACK_VARS_ENV is indexed but
     * never written — that slot is the worker's rather than the request's, and a
     * suspended request must leave it where every other request can read it. */
    zval http_globals[6]; /* TRACK_VARS_POST .. TRACK_VARS_FILES */

    /* What userland actually reads: the EG(symbol_table) entries for _POST,
     * _GET, _COOKIE, _SERVER, _FILES and _REQUEST, in the order of
     * oxphp_symbol_global_names. Not derivable from http_globals above — the
     * first `$_GET['x'] = …` separates the array by COW (the slot and the table
     * share it, so its refcount is at least two) and only the table gets the
     * written copy. Each entry is owned while set, IS_UNDEF when the fiber holds
     * none. */
    zval symbol_globals[6];

    /* What ext/filter keeps of its input for filter_input(), filter_input_array() and
     * filter_has_var(), in the order of oxphp_filter_input(). IS_UNDEF for none. */
    zval filter_input[OXPHP_FILTER_INPUT_COUNT];

    /* Whether $_REQUEST is still to be built for it, at the first sight of the name. */
    bool request_autoglobal_armed;

    /* SAPI state */
    zend_llist sapi_headers;
    /* The content type the engine recorded for this response, which output
     * handlers (mbstring, iconv) read to decide whether to convert what a
     * request writes. Thread-global like the rest of SG(sapi_headers), so a
     * suspended request would otherwise resume reading whichever request
     * touched it last. Owned while set. */
    char *sapi_mimetype;
    int http_response_code;
    bool headers_sent;
    /* Whether the engine still owes this response its default Content-Type: set
     * as a request starts, cleared by a type of its own or by the headers going
     * out. Left on the thread, a parked request would resume to whichever
     * request ran last — losing its type, or getting a second one. */
    unsigned char send_default_content_type;

    /* What php://input reads: the buffered body stream the engine opened for
     * this request, the number of body bytes the SAPI has handed over so far,
     * and the flag saying there are no more. All three are thread-wide, and
     * every new request resets them — so a request that suspends would
     * otherwise resume reading the body of whichever request the worker served
     * in the window, and read it verbatim: with post_read set, php://input never
     * asks the SAPI for this request's bytes at all, it rewinds the stream it
     * finds standing here and reads that one.
     *
     * The stream travels by move like the rest of this struct, and the request
     * owns it: the resource list that closes it in every other SAPI belongs to
     * the WORKER here, not to the request, so a request that did not close its
     * own body would leave a whole copy of it standing for the life of the
     * worker. The close happens where the request ends
     * (oxphp_release_request_post_state); a body standing on the thread when
     * no request is running is closed before the next one is installed
     * (oxphp_release_foreign_input).
     *
     * The two body fields travel as a pair and say different things. The pointer
     * is what the engine reads, and nothing here reads through it. The resource
     * is what says whether that address is still the body's: userland can reach
     * the body through get_resources('stream') and close it, and the request
     * must not then close it a second time. Held with a reference of its own
     * while set, so the zend_resource cannot be freed while a parked request
     * still names it; the reference is given back where the body is released.
     * See the ownership block above oxphp_owned_body_res in ext/oxphp_fiber.c. */
    struct _php_stream *request_body;
    zend_resource *request_body_res;
    int64_t read_post_bytes;
    unsigned char post_read;

    /* The temp files rfc1867 wrote for this request's $_FILES, by which
     * is_uploaded_file() and move_uploaded_file() recognise a path as an upload
     * of the request asking. Thread-wide like the fields above, so a request
     * that suspends would otherwise come back holding whichever request's
     * uploads the worker took in the window — and have its own unlinked by that
     * request's end. Owned while parked; NULL when the request uploaded
     * nothing, which is the engine's own empty state. */
    HashTable *rfc1867_uploaded_files;

    /* PG(connection_status) is thread-global; without per-fiber save/restore
     * one fiber's PHP_CONNECTION_ABORTED (drain bail, client abort) would leak
     * into every other multiplexed fiber on the same worker thread. */
    int connection_status;

    /* The bridge's per-request ctx flags live in its __thread ctx and are
     * wiped by every new request's prep (oxphp_bridge_reset_request_ctx), so
     * under multiplexing a suspended fiber's response state is gone by the
     * time it resumes. Each changes only while its own request runs (all go
     * false→true, and finishing back only when a fatal ends
     * oxphp_finish_request() early), so capturing at suspend and re-installing
     * at resume is a faithful restore. Both C and Rust read them along the
     * request's path, so all of them have to travel with the fiber. */
    bool bridge_stream_mode;    /* ctx.stream_mode: the response streams, sent or not */
    bool bridge_headers_sent;   /* ctx.headers_sent: stream headers on the wire */
    bool bridge_finished;       /* ctx.finished: oxphp_finish_request() was called */
    bool bridge_finishing;      /* ctx.finishing: oxphp_finish_request() has begun */

    /* When a worker took this request, from the same __thread ctx as the flags
     * above and needing the same treatment for a stronger reason: a neighbour's
     * prep overwrites it, and a neighbour's teardown ZEROES it, so a fiber that
     * parks across a request the worker serves whole comes back to 0.0 rather
     * than to a wrong-but-plausible time.
     *
     * Three things read this slot per request, and the difference between them
     * is WHEN. $_SERVER['REQUEST_TIME'] and REQUEST_TIME_FLOAT are stamped from
     * it once, at the very start of the request — by PHP, through the
     * get_request_time hook below, when it builds $_SERVER, and again in
     * oxphp_reset_request_context_globals() for the worker path, where that hook
     * answers from boot — and then live in the superglobals, which travel with
     * the fiber on their own. That single early read is the only reason they
     * stayed correct while the other two lied; it is not an independent source,
     * so anything that moves that stamp later in request setup (past a point
     * where the request can already park) breaks them too. The other two ask
     * the slot whenever userland calls them, at any point in the request:
     * Request::startTime() and oxphp_server_info()['request_time']. Both take
     * the slot itself rather than the per-request data parked on the Rust side,
     * which is why the slot has to travel with the fiber to reach them both.
     *
     * (The SAPI's get_request_time hook reads the slot, but the engine
     * memoizes what it answers in SG(global_request_time) and clears that only
     * in sapi_activate(), which a worker runs once, at boot — so that one is
     * answered from the boot reading either way.) */
    double bridge_request_time; /* ctx.request_time: Unix seconds, 0.0 outside a request */

    /* Parked unhandled-exception capture (opaque oxphp_unhandled_slot*, owned).
     * The capture is taken in the coroutine's catch arm (oxphp_capture_unhandled,
     * from the live EG(exception)) after the handler returns, before shutdown
     * functions run; if a shutdown function suspends, the bridge's thread-active
     * capture slot is moved here (take) so the next request's reset can't wipe
     * it, and moved back (restore) when this fiber resumes. NULL whenever the
     * fiber holds no parked capture (the common case). */
    void *unhandled_exc;

    /* The output buffers this request has open. The stack they sit on is
     * thread-wide, so a request that suspends with one open would otherwise
     * catch the echo of whichever request the worker serves meanwhile — one
     * client's content written into another's buffer, and ended into the wrong
     * response. Parked whole: the next request finds the empty stack a request
     * starts with, and this one gets its layers, their content and any handler a
     * script installed back on resume. Owned while parked. A task's are parked
     * the same way. */
    zend_stack ob_handlers;
    php_output_handler *ob_active;
    php_output_handler *ob_running;
    /* With them, the rest of the output state that is the request's: its bits of
     * OG(flags) (OXPHP_OUTPUT_REQUEST_FLAGS — ob_implicit_flush(), and whether
     * its output has been written and sent), and where its output started,
     * which headers_sent($file, $line) reports. The engine records the latter
     * once per request and never replaces it. The file name is owned while
     * parked. */
    int output_flags;
    zend_string *output_start_filename;
    int output_start_lineno;

    /* What PHP's URL rewriter appends to this request's links and forms — the
     * variables output_add_rewrite_var() added, and the session's id when it is
     * carried in URLs — with the state of the rewriter's output handler, which
     * is one of the buffers above. The engine keeps one of each kind per thread,
     * and whoever adds to it next rewrites it, so a request that suspends would
     * otherwise have its links go out with what the request served in the
     * window added. Only the part the engine resets per request is used; owned
     * while parked, zeroed when there is none. See oxphp_url_rewriter_park(). */
    url_adapt_state_ex_t url_rewriter_session;
    url_adapt_state_ex_t url_rewriter_output;
    /* And the SID constant's value, which names the session's id when it is
     * carried in URLs. Owned while parked; IS_UNDEF when there is none. */
    zval sid;

    /* What error_get_last() answers, which is thread-wide like the rest of this
     * struct. A request that suspends would otherwise come back reading the last
     * error of whichever request the worker served in the window — and reporting
     * it as its own, since reading this in a shutdown function to decide whether
     * the request died is exactly what frameworks and test harnesses do with it.
     * The two strings are owned while parked. */
    int last_error_type;
    int last_error_lineno;
    zend_string *last_error_message;
    zend_string *last_error_file;
#if PHP_VERSION_ID >= 80500
    /* And the backtrace of its last fatal error, which error_get_last() reports
     * beside it under 'trace' and which holds the arguments of every frame
     * unless zend.exception_ignore_args is on. Owned while parked; IS_UNDEF
     * when there is none — what the zeroed allocation of a fiber reads as, and
     * what a restore or a teardown leaves behind for a fiber that is reused. */
    zval last_fatal_error_backtrace;
#endif

    /* The mode `new PDO()`, `new SplFileObject()` and the like open in, which
     * skips the user error handler and turns a warning into an exception: a
     * request that parks inside such an open would otherwise leave it on the
     * worker for every request run in the window. Holds no reference. */
    zend_error_handling error_handling;

    /* This request's share of the profiler observer: the mode it is recording
     * under, its span counter, its truncation flag and the mirror of the frames
     * it has open. One slot per worker thread like everything else here, and
     * rewritten by every request that starts profiling — so a request that
     * suspends would otherwise resume with whichever mode its neighbour's
     * teardown left (recording nothing for the rest of itself), hand that
     * neighbour its own collected spans, and read the neighbour's truncation
     * flag into the run it writes to disk.
     *
     * Plain bytes, no ownership: the events themselves are drained into this
     * request's span stack on the Rust side before the park, and that stack
     * travels with the Rust TLS. See oxphp_bridge_profiler_park. */
    oxphp_prof_parked_t prof;

    /* The shutdown functions this request has registered. The registry they sit
     * in is thread-wide, and the end of a request runs everything standing in it
     * and then frees the lot — so a request that suspends holding a registration
     * would have it run by whichever request the worker serves in the window,
     * into that request's response, and freed before its own end could run it.
     * Owned while parked; NULL when the request registered none, which is what
     * the engine's own empty state is. */
    HashTable *shutdown_functions;

    /* The declare(ticks) functions it registered. The list they sit in is
     * thread-wide, so left there they would be called on the ticks of the
     * request the worker serves in the window. Owned while parked. */
    oxphp_tick_chain tick_functions;

    /* The header callback it registered, which the engine keeps on the thread
     * until its headers go out: left standing, it would run in the headers of
     * the request the worker serves in the window. Owned while parked; empty
     * when there is none. */
    oxphp_header_callback header_callback;

    /* What http_get_last_response_headers() answers and the string strtok()
     * carries on with. The engine keeps both per thread for a whole request,
     * so they travel the same way. The array (strings only) and the string are
     * owned while parked; IS_UNDEF and NULL when there are none. strtok_last
     * points into strtok_string. */
    zval last_http_headers;
    zend_string *strtok_string;
    char *strtok_last;
    size_t strtok_len;
    /* What zlib decided for this request: the coding its client accepts, the
     * chunk size of its compression, and the stream ob_gzhandler() called as a
     * function compresses into. zlib keeps them per thread for a whole request.
     * The stream is owned while parked; NULL when there is none. */
    int zlib_coding;
    zend_long zlib_output_compression;
    void *zlib_ob_gzhandler;
    /* The class names whose autoloaders it is running, in the order the engine
     * added them, each with a reference of its own. The engine keeps them in a
     * table on the thread and answers "not found" for a class named there
     * without calling the autoloaders, so left standing they would fail the
     * neighbour's lookups of those classes in the window. Owned while parked,
     * in a block outside the request heap; NULL when it was loading none. */
    zend_string **autoloading;
    uint32_t autoloading_count;

    /* The ini directives this request changed, name to value, taken off the
     * thread while it is parked. The engine keeps every directive's live value
     * on the thread, and ignore_user_abort, error_reporting, precision and the
     * rest are read by whichever request is running — so a change left standing
     * here would be the neighbour's setting in the window and whatever the
     * neighbour set would be this request's on resume. See
     * oxphp_fiber_park_ini. Owned while parked; NULL when the request changed
     * nothing that travels with it, which is the common case. */
    HashTable *ini_parked;

    /* The path PHP resolved the open_basedir the request set to, which is what it
     * checks files against; the value itself can be the one the request started
     * with. Owned while parked, on the request heap. */
    char *open_basedir;

    /* The directives that go back as the request that changed them ends (see
     * oxphp_ini_follows_its_request()) that this request has changed, and that
     * have not stood at their baseline value since, keyed by the entry's
     * address: null from when a change of the request's reaches the
     * directive's handler, true once the handler accepts one with a value
     * other than the baseline (see oxphp_ini_watched_handler()). While it is in
     * flight, the end of another request leaves them standing. Owned until the
     * request ends; NULL while it has changed none, which is the common case. */
    HashTable *ini_changed;

    /* The directory this request or task moved to with chdir(), taken off the
     * thread while it is parked: PHP keeps the working directory per thread.
     * See oxphp_fiber_park_cwd. Owned (emalloc) while parked; NULL when it
     * stands where it started, which is the common case. */
    char *cwd_parked;

    /* The file mode mask this request or task set with umask(), taken off the
     * process while it is parked: the kernel keeps one mask for every thread.
     * See oxphp_fiber_park_umask. `umask_parked` is false when it set none. */
    bool umask_parked;
    int umask_parked_mask;

    /* The locale this request or task set with setlocale(), the mbstring
     * settings it made with mb_internal_encoding(), mb_http_output(),
     * mb_substitute_character(), mb_detect_order() and mb_regex_encoding(),
     * where mb_output_handler() is in its output, what mbstring reports of the text
     * it was given, the time zone it set with date_default_timezone_set() and the
     * errors of the last date it parsed, taken off the thread while it is parked:
     * PHP keeps each per thread. See oxphp_fiber_park_regional. Empty where it set
     * none, which is the common case; owned while parked. The SOAP call it waits in
     * travels with them: `soap_refs`, the only part owned, holds what the call has
     * encoded or decoded so far. */
    struct oxphp_locale_parked *locale_parked;
    oxphp_mb_encoding internal_encoding_parked;
    oxphp_mb_encoding http_output_parked;
    bool outconv_enabled_parked;
    unsigned int outconv_state_parked;
    const void *http_input_parked[OXPHP_MB_INPUT_COUNT]; /* const mbfl_encoding * */
    size_t illegalchars_parked;
    zend_string *mb_regex_parked;
    bool substitute_parked;
    int substitute_mode_parked;
    uint32_t substitute_char_parked;
    const void **detect_order_parked;      /* const mbfl_encoding **, emalloc */
    size_t detect_order_size_parked;
    char *timezone_parked;
    struct _timelib_error_container *date_errors_parked;
    oxphp_soap_call soap_parked;
    HashTable *soap_refs;

    /* CG(unclean_shutdown) as a fatal that PHP caught itself left it: see
     * oxphp_swallowed_fatal_park(). */
    bool unclean_shutdown;

    /* This request's session, taken off the thread while it is parked: the id,
     * which the next session_start() on the thread would take before it looks
     * at any cookie, the array behind $_SESSION and the $_SESSION entry itself
     * (owned references, IS_UNDEF when absent), the serialized copy lazy_write
     * compares against, and the script and line the session was started from.
     * `lifted` holds the rest while the session is open — the save handler's
     * open state and the handler it is open with — and is NULL while it is
     * closed. See oxphp_session_park(). */
    struct {
        zend_string *id;
        zval vars;
        zval symbol;
        zend_string *serialized;
        zend_string *started_filename;
        uint32_t started_lineno;
        struct oxphp_session_lifted *lifted;
    } session;

#if PHP_VERSION_ID >= 80600
    /* Its stream error state, off the thread while it is parked. See
     * oxphp_stream_errors_park(). Owned while parked; all zero otherwise, which
     * is also the engine's empty state. */
    php_stream_error_state stream_errors;
#endif
} oxphp_fiber_php_state;

/* A request or task as PDO handle teardown tells them apart: the fiber it runs on
 * and that fiber's id for it, since a fiber goes on to the next request or task
 * once one ends. A NULL fiber is code outside any. `set` is false when there is
 * nothing to tell. `rollback_skipped` and `in_txn` carry the handle's transaction
 * flag from a skipped rollback to the step PDO runs straight after it. */
typedef struct {
    const struct _oxphp_request_fiber *fiber;
    uint64_t fiber_id;
    bool set;
    bool rollback_skipped;
    bool in_txn;
} oxphp_pdo_teardown;

/* One call of the application's error handler, as the engine is about to make it.
 * The engine takes the handler off the thread for the length of the call and
 * keeps it where nothing else can reach it; this is the copy a park inside the
 * call lends the worker, and the one it gets back after a fatal inside the call.
 * `context` is the stack the error was raised on, `call` where the handler's
 * frame goes on that stack, `page` the stack page that address is on — a frame
 * that does not fit there goes first on the page linked after it — `caller` the
 * frame the error was raised in, and `message` the error's, which tells the call
 * from another of the same handler. A call nested deeper than the array has room
 * for goes unrecorded. No park lends after that, until the request or task ends:
 * the unrecorded call can stand where a recorded one did and be taken for it. */
#define OXPHP_ERROR_HANDLER_CALLS 8

/* Database calls one fiber can be inside at once and have recorded: see `db_calls`. */
#define OXPHP_DB_CALLS 4
typedef struct {
    zval handler;                   /* owned */
    const zend_fiber_context *context;
    const zend_execute_data *call;
    const struct _zend_vm_stack *page;
    const zend_execute_data *caller;
    zend_string *message;           /* owned: held, so that no other string gets its address */
    int depth;                      /* zend_stack_count(&EG(user_error_handlers)) */
    bool returned;                  /* found to have, while a handler stood */
    bool doubted;                   /* its frame was not told from another's, while one stood */
    bool cut_short;                 /* by a bailout, and the engine's reference given back */
} oxphp_error_handler_call;

/* The calls begun, outermost first: the ones still running, and returned ones not
 * let go of yet. */
typedef struct {
    oxphp_error_handler_call items[OXPHP_ERROR_HANDLER_CALLS];
    uint8_t count;
    bool missed;                    /* one went unrecorded */
} oxphp_error_handler_calls;

/* Resource handles of streams. A handle is never reused within a request
 * (EG(regular_list) hands them out in increasing order), so it identifies its
 * stream for as long as the resource exists. Grown with malloc and kept when
 * emptied. */
typedef struct {
    zend_long *items;
    uint32_t count;
    uint32_t cap;
} oxphp_stream_handles;

/* ─── Request Fiber ────────────────────────────────────── */

typedef struct _oxphp_request_fiber {
    /* The userland Fiber object this fiber runs as — one per HTTP request in
     * worker mode, one per oxphp_async() task. Owned: one reference from
     * creation until oxphp_fiber_release(), at scheduler teardown or when a dead
     * fiber is taken off the free list. Running on a real Fiber object is
     * what makes \Fiber::getCurrent() inside a request or a task return an
     * object unique to it — and that in turn is what stops libraries keyed on
     * the current fiber (event loops, context storages, fiber-locals) from
     * filing every concurrent request or task under one key. */
    zend_fiber *zf;

    /* Unique ID for this fiber (used as key for Rust TLS slot management) */
    uint64_t fiber_id;

    /* Saved PHP state (superglobals, SAPI headers) */
    oxphp_fiber_php_state php_state;

    /* Suspend reason and associated data */
    oxphp_suspend_reason suspend_reason;
    union {
        int64_t promise_id;           /* AWAIT: single promise */
        struct {                      /* AWAIT_ALL: multiple promises */
            int64_t *ids;
            uint32_t count;
            uint32_t completed;
        } await_all;
        struct {                      /* AWAIT_ANY: multiple promises */
            int64_t *ids;
            uint32_t count;
        } await_any;
        uint64_t timer_id;            /* SLEEP: timer ID */
        struct {                      /* IO_WAIT: descriptor readiness */
            /* Borrowed, NOT owned: points into the C stack frame of the fiber
             * parked here. That frame stays alive for exactly as long as the
             * fiber is suspended — a fiber only leaves this suspension by
             * returning from zend_fiber_switch_context() inside the very frame
             * that filled this in — so the pointer is valid for the whole wait
             * and there is nothing to free. Do not make it outlive the wait. */
            struct pollfd *fds;
            /* Borrowed on the same terms, from the same frame: one entry per
             * descriptor, holding the identity the readiness registration
             * carries back (which fiber, which of its descriptors). */
            struct oxphp_io_owner *owners;
            uint32_t nfds;
            bool expired;             /* deadline elapsed before any fd was ready */
            uint64_t deadline_ns;     /* CLOCK_MONOTONIC deadline, 0 = wait forever */
        } io;
    } suspend_data;

    /* The operation this fiber is inside, as far as the waits below the stream
     * layer are concerned: the socket stream it is running on, whether anything
     * freed that stream while the fiber waited, whether it is a TLS loop, whether a
     * connect is going on. See oxphp_io_op.
     *
     * A read that parks holds the php_stream and its php_netstream_data_t in a C
     * frame across the suspension, and the worker goes on running other fibers on
     * the same thread — one of which can close that very stream when the
     * connection is shared, which is the ordinary shape in worker mode. PHP then
     * frees both structs, and everything the resumed frame would do next, its
     * return to php_stream_read() included, reads memory that is gone. The stream
     * is named here so that the close hook can find the fiber and tell it.
     *
     * Kept on the fiber rather than in the parked frame on purpose: an unwind out
     * of the wait (a drain kill bails uncatchably) walks past that frame without
     * running anything in it, so a registration living there could not be taken
     * back. The fiber outlives every such exit and is cleared at the end of its
     * request, and wherever a bailout is recovered from. `stream` is borrowed: it
     * is dereferenced only while `stream_closed` is clear, and the close hook
     * sets that on every group of the chain that names the stream it is closing,
     * so a stale value can name freed memory without anything reading it.
     *
     * `abort_on_cancel` is raised by an operation whose own loop keeps waiting until
     * a clock of its own runs out — the OpenSSL record and handshake loops — and
     * tells the park that a cancelled wait there cannot simply return, because the
     * loop would wait again: the connection is shut down to end it. `in_connect` is
     * raised for the length of the engine's TCP connect, which tries one address
     * after another and waits for each. A wait of it that was ended by cancelling
     * the fiber sets `connect_aborted`, and every wait after that one in the same
     * connect is answered at once as cancelled too: otherwise the next address
     * would be waited for natively, for what is left of the connect timeout, on the
     * thread this cancellation was meant to free. That holds while the fiber is
     * running. A fiber that is torn down with the scheduler is resumed from outside
     * any fiber, where the bridge does not hand a poll() to the park callback at
     * all, so there the callback raises a flag in the bridge for the rest of the
     * connect instead: see oxphp_bridge_net_set_abort. */
    oxphp_io_op io_op;
    oxphp_curl_op curl_op;
    oxphp_curl_wait curl_wait;
    /* This fiber's place in the thread's list of waiting socket writes
     * (oxphp_stream_wait_enter). */
    struct _oxphp_request_fiber *stream_wait_next;
    bool stream_waiting;

    /* libc-level waits (RUNTIME_HOOKS category "net"). `net_park_off` keeps the
     * fiber from parking in them, and from parking in the reads the category adds
     * on local sockets: it is raised for good once the fiber has taken a
     * cancellation at any suspend point, or been unwound out of such a wait — what
     * runs next is cleanup, and a second suspension would only hand the
     * cancellation to a retry loop that has already been told. `net_park_hold` is
     * the same refusal for the length of an operation that is meant to hold the
     * thread, such as accepting a connection: a count that the operation raises and
     * lowers by itself, kept apart from `net_park_off` so that lowering it cannot
     * undo a cancellation taken in between. Both are cleared where the request or
     * task ends, and `net_park_hold`, with `io_op`, wherever a bailout is recovered
     * from. */
    bool net_park_off;
    uint32_t net_park_hold;

    /* While PDO's destructor runs on this fiber, the request or task that last
     * used the object it is destroying, for the driver methods that destructor
     * calls — they are handed only the connection handle every object on a
     * pooled connection shares. Per fiber because the first of them can suspend
     * it before the second runs. See oxphp_pdo_free_obj in oxphp_sapi.c. */
    oxphp_pdo_teardown pdo_teardown;

    /* The connection object of the guarded database client call this fiber is
     * inside, NULL outside one. Code running outside any fiber cannot wait for a
     * connection; this is what tells it a holder in the middle of a command from
     * one that only still holds the claim. Only compared, never dereferenced. One
     * of the operation names oxphp_fiber_forget_io_names() clears. */
    zend_object *db_call_conn;

    /* Every connection object this fiber is inside a guarded database call on, as
     * many times as it is inside one, not only the innermost: what a close or a
     * reconnect by another fiber would free under it (oxphp_db_release_allowed()
     * in oxphp_sapi.c). Left by value, not by position, since the userland Fibers
     * of a request can leave their calls in another order than they entered them.
     * A call past the array is counted in `db_calls_unrecorded`, and the fiber
     * then counts as inside a call on every connection. Only compared, never
     * dereferenced; cleared with the operation names. */
    zend_object *db_calls[OXPHP_DB_CALLS];
    uint8_t db_call_count;
    uint32_t db_calls_unrecorded;

    /* The zend_fcall_info/cache for the handler closure (shared, not owned) */
    zend_fcall_info *fci;
    zend_fcall_info_cache *fcc;

    /* This fiber's C-stack bounds, as zend_fiber_execute set them for the stack
     * zend_fiber_start allocated, recorded at coroutine entry and written
     * exactly once, there.
     * NULL until then, which is how the switch wrappers tell a fresh fiber from
     * one that has run — see oxphp_fiber_install_stack_limits, which every path
     * into a fiber calls. Only under ZEND_CHECK_STACK_LIMIT does the engine
     * initialize, set or read the bounds; without it the copy is whatever the
     * thread's globals happened to hold, and putting it back is harmless
     * because nothing reads it. */
    void *saved_stack_base;
    void *saved_stack_limit;

    /* Handler result tracking. The two are kept apart because the
     * consecutive-error breaker counts one of them and not the other:
     *
     * handler_failed — the request came apart: a zend_bailout (uncaught fatal,
     *   OOM) or a fiber that could not be started at all. What they share is
     *   that the request did not finish its own work and the server was not the
     *   one cutting it short; a bailout also leaves engine state the next
     *   request on this worker inherits. That is what the breaker exists to
     *   retire a worker over.
     * handler_threw — an uncaught exception unwound cleanly to the top. The
     *   request gets its 500 and the worker is intact, so it says nothing about
     *   the worker's health. Also the arm an exception raised while building the
     *   request's input arrives on, which any client can provoke with a body
     *   over max_input_vars against an application whose error handler throws,
     *   and the one a request ends on that kept retrying Fiber::suspend() on
     *   the server's fiber: the server unwinds it with a graceful exit, as PHP
     *   does a Fiber it destroys. */
    bool handler_failed;
    bool handler_threw;
    /* The class of the exception oxphp_report_late_exception() is reporting, or
     * NULL. The latest throw on the thread can be another one: a neighbour's, while
     * this one waited in a `finally` on its way out, or one caught there. */
    const zend_class_entry *late_exception_class;
    /* Which of the handler_failed sites raised the flag, as a literal that
     * outlives the fiber. The breaker retires a worker over three of these in a
     * row and a bailout says nothing on its way past, so without this the only
     * evidence a trip leaves is the recycle counter going up. Read only where
     * the count is incremented; NULL whenever handler_failed is false. */
    const char *failure_source;
    /* A fatal error was reported for this request — one of the types that end in
     * a bailout (OXPHP_BAILOUT_ERROR_TYPES), wherever it was raised, and not the
     * report of an uncaught exception, which carries E_DONT_BAIL. Set from the
     * error callback the fiber module installs, which the engine runs before it
     * displays the message and before it bails out. That ordering is the point
     * of the flag: the display is itself a write, and the write path can end a
     * request of its own accord, so without something raised ahead of it a fatal
     * arrives at the cancellation mark looking exactly like an ordinary echo.
     * Read there, and where the claim that mark raises is turned into
     * `cancelled`. Guarded on oxphp_current_fiber, because the callback is
     * global and fatals are raised outside request fibers too. Taken back when
     * a callback further down turns the fatal into an exception instead. */
    bool fatal_reported;
    /* A callback further down the error chain turned a fatal into an exception
     * and bailed out to a catch of its own, which handed the exception to the
     * application and left CG(unclean_shutdown) up. Read, and cleared, where a
     * window past the handler reads that flag: on its own it is no request
     * coming apart. */
    bool fault_converted;
    /* The timeout bit in connection_status went up for a max_execution_time
     * the application caught as an exception and went on from. PHP leaves the
     * bit up for the rest of the request, for connection_status() to read,
     * and until another deadline runs out it says nothing about how the
     * request ends. */
    bool timeout_caught;
    /* The bailout about to happen is a cancellation. Raised by the SAPI's mark
     * immediately before the bridge's write path bails out, and turned into
     * `cancelled` by the request loop once the request's own work is over —
     * which is the whole reason it is a flag of its own rather than `cancelled`
     * written on the spot. The write path fires wherever the request happens to
     * be writing, and that includes the flush the loop does after the handler
     * and the shutdown functions are through. A request that got that far
     * finished; that nobody was left to read its response says something about
     * the client, not about the worker, and it has to keep clearing the
     * consecutive-error run like any other request that finished. So the loop
     * reads this flag before that last flush and clears it after, and only a
     * cancellation raised while the request still had work to do becomes
     * `cancelled`. Meaningless outside the request that raised it. */
    bool cancel_bailout_pending;
    /* The server ended this request rather than the handler finishing it: a
     * client that hung up, max_execution_time, a shutdown, a userland cancel.
     * Set by the interrupt handler, which unwinds such a request through
     * zend_error_noreturn() — so it arrives here as a bailout with
     * handler_failed up, and it is not a handler defect, so the breaker must not
     * read it as one.
     *
     * Four writers, because neither a deadline, an output write nor the drain
     * sweep arrives the way the interrupt does: the interrupt handler for a
     * cancellation delivered to a running request it is willing to unwind, the
     * drain sweep's bail for a suspended one it resumed to end, the coroutine's own
     * zend_catch for max_execution_time — which the engine handles ahead of
     * zend_interrupt_function and which is recognised there by the
     * connection_status bit php_on_timeout() raises from the signal handler,
     * before the engine reports the deadline — and the SAPI's cancellation mark,
     * for the request the bridge's write and flush wrappers end on the cancel
     * cell.
     *
     * The fourth is not a fallback for the first. A request cancelled while its
     * fiber was suspended reaches it when it resumes and writes, because its
     * interrupt was raised against a worker that was not running it or never
     * raised at all — the request was still queued. What ends a suspended
     * request that never writes again is the drain sweep, which sets
     * drain_kill.
     *
     * A client that hangs up on a non-streaming worker-mode request reaches
     * neither writer now: both arms return without unwinding so the script can
     * run its own cleanup. Neither does one on a request that called
     * ignore_user_abort(true), in any mode, until a drain turns hard. See
     * oxphp_mark_cancelled_bailout.
     * A supervisor giving up on a stuck request is deliberately not marked — see
     * the interrupt handler for why that one still counts. The write path has
     * one rule of its own on top of that, which the interrupt handler does not
     * share: it leaves a request alone once a fatal has been reported for it.
     * See oxphp_mark_cancelled_bailout for why that rule is needed there and
     * nowhere else. */
    bool cancelled;
    /* Whether this request has already been unwound for its cancellation — by
     * the interrupt handler, the drain sweep's bail or a write — and whether
     * the drain deadline had passed by then (oxphp_unwound_t). The reason cell
     * stays set for the rest of the request, so without this every later
     * interrupt — the supervisor raises one a second on a request past its
     * stuck threshold — would read it as a new cancellation and end the
     * shutdown functions the first unwind let run. Unlike `cancelled`, raised
     * for every reason a request is unwound on, _STUCK included. Not raised
     * for max_execution_time: the engine delivers it without the handler, so
     * oxphp_cancel_already_delivered() reads that one from the reason cell. */
    uint8_t cancel_delivered;
    bool completed;         /* set by coroutine before final switch — low-level API never sets DEAD */
    /* Nonzero while this request waits in session_start() for another
     * request's session to close: its place in the line, smaller goes first.
     * See oxphp_session_slot_wait_needed(). */
    uint64_t session_wait_seq;
    int consecutive_errors;

    /* ── Async-task mode (oxphp_async fiber, not an HTTP request) ──
     * When task_mode is true the fiber runs a single per-task closure and
     * captures its result instead of producing an HTTP response. The closure
     * and call-info are owned by the fiber and torn down at finalize; args /
     * op_array / static_vars are borrowed (the Rust driver frees them once the
     * completed result has been drained). */
    bool task_mode;
    bool cancel_requested;          /* set cross-path; checked at suspend points + interrupt handler */
    bool timed_out;                 /* set by the scheduler when the awaited promise's per-call
                                     * timeout elapses while suspended; checked at the await suspend
                                     * point, which unwinds the await as a timeout instead of a result */
    uint64_t await_deadline_ns;     /* CLOCK_MONOTONIC deadline for the current AWAIT suspend.
                                     * 0 = no deadline (the await has no timeout and waits forever;
                                     * see oxphp_fiber_suspend_for_await for which ones set none). */
    _Atomic(uint8_t) *cancel_cell;  /* borrowed: &CancelShared.cancelled (Rust AtomicBool).
                                     * The awaiter sets it cross-thread and kicks vm_interrupt; the
                                     * interrupt handler reads it to unwind a CPU-bound task fiber.
                                     * NULL for HTTP request fibers. */
    const void *task_trace;         /* borrowed: the Rust TaskTrace of the request that dispatched
                                     * this task, kept alive by the pool until the fiber is
                                     * released; read only while the fiber runs. NULL for HTTP
                                     * request fibers and for a task dispatched outside a request. */
    _Atomic(uint8_t) *request_cancel_ptr; /* borrowed: this HTTP request's CancelReason cell
                                     * (Rust CancellationState). Captured in
                                     * oxphp_scheduler_create_fiber (both request paths run the
                                     * Rust prep, which installs the cell, immediately before) and
                                     * re-installed into the bridge ctx on every resume, so the
                                     * interrupt handler and suspend points read THIS fiber's reason
                                     * rather than whichever request last set the per-thread ptr —
                                     * the fix for cancellation under fiber multiplexing. NULL for
                                     * task-mode fibers. */
    bool drain_kill;                /* set by the scheduler's drain sweep when it force-resumes
                                     * this suspended fiber; the suspend point unwinds uncatchably
                                     * on it, and the unwind clears it, so the shutdown functions
                                     * that run next park like any other code until a sweep marks
                                     * the fiber again. Deliberately independent of
                                     * request_cancel_ptr: the cell may already hold
                                     * ClientAbort/Timeout, and the resume must still bail instead
                                     * of falling through to a blocking await on an unsettled
                                     * promise. */
    /* The drain sweep's soft phase kills only fibers with an OPEN stream —
     * php_state.bridge_stream_mode && !php_state.bridge_finishing, captured at
     * the last suspend — that have not been unwound for a cancellation yet
     * (cancel_delivered). An ordinary request suspended in a short await/sleep,
     * a streaming request suspended inside or past oxphp_finish_request(), and
     * the shutdown functions of a stream already ended all get the whole drain
     * window; the deadline (hard) phase kills every suspended fiber regardless. */
    zval task_closure;              /* owned: dtor at finalize */
    HashTable *task_static_vars;    /* owned: the `static` table task_closure uses and does
                                     * not free (oxphp_reconstruct_async_closure), destroyed
                                     * after it and task_retval; NULL if none */
    zend_fcall_info task_fci;
    zend_fcall_info_cache task_fcc;
    zval *task_args;                /* borrowed (Rust-owned) */
    uint32_t task_argc;
    zval task_retval;               /* ZVAL_UNDEF until completed */
    char *task_exc_class;           /* malloc'd, or a static fallback when that copy
                                     * failed, so freed only by oxphp_task_exc_free();
                                     * NULL if none */
    char *task_exc_message;         /* malloc'd, NULL if none */
    bool task_code_in_request_memory; /* whoever dispatched this task found its code in
                                     * request memory, not in OPcache shared memory
                                     * (oxphp_op_array_in_request_memory). The tasks this one
                                     * dispatches inherit it: a closure it creates is part of
                                     * its code, which from this thread the check cannot
                                     * always place */

    /* The scheduler that created this fiber — the HTTP one for a request fiber,
     * the task one for an async fiber. Distinct from `scheduler` above, which is
     * the context to switch back into. Needed because a fiber registers its own
     * descriptors from inside its own frame, where the only thing in reach is
     * the fiber; resolving it from thread-local state instead would depend on
     * which tick happens to be running. */
    struct _oxphp_fiber_scheduler *owner_sched;

    /* This request's max_execution_time. The engine's timer is one per thread,
     * so each request keeps its own deadline here and the timer is armed with
     * what is left of it only while the request runs, from the moment the
     * scheduler switches into it until it parks or completes. Request fibers
     * only; see oxphp_exec_timer_enter(). */
    zend_long timeout_seconds;      /* the limit, as max_execution_time names it */
    uint64_t exec_deadline_ns;      /* on the timer's clock; 0 = none, or already delivered */
    bool exec_timeout_due;          /* ran out and the engine has not answered it yet:
                                     * delivered the moment the request runs again */

    /* The bodies and upload hashes this request's request_parse_body() calls
     * parse in place of, for the end of the request to release; it can name
     * the body and hash still current. Request fibers only; empty between
     * requests. See struct oxphp_superseded_parse. */
    struct oxphp_superseded_parse *superseded_parses;

    /* The php://input streams this fiber's requests opened, for the end of the
     * request to close. Worker mode only; emptied at the end of each request,
     * the buffer kept for the next one and freed with the fiber. */
    oxphp_stream_handles input_handles;

    /* The calls of the application's error handler made in this request or task,
     * and which of them lent the worker its handler at the last park (0 for none,
     * else index + 1). See oxphp_error_handler_lend(). */
    oxphp_error_handler_calls error_handler_calls;
    uint8_t error_handler_lent;
    int error_handler_deaf_at;  /* see it in ext/oxphp_fiber.c; from PHP 8.5 */

    /* Linked list pointers for the scheduler's fiber list */
    struct _oxphp_request_fiber *next;
    struct _oxphp_request_fiber *prev;
} oxphp_request_fiber;

/* ─── Fiber Scheduler ──────────────────────────────────── */

typedef struct _oxphp_fiber_scheduler {
    /* The scheduler's own context (main thread context) */
    zend_fiber_context main_context;

    /* Doubly-linked list of active fibers */
    oxphp_request_fiber *fibers_head;
    oxphp_request_fiber *fibers_tail;
    uint32_t fiber_count;

    /* Pool of pre-allocated fiber structs to avoid malloc per request */
    oxphp_request_fiber *free_list;

    /* Currently running fiber (NULL when in scheduler) */
    oxphp_request_fiber *current;

    /* The request whose session is open, while it is parked with it open;
     * NULL otherwise. One at a time per worker: while this is set the worker
     * admits no new request, and session_start() in any other request waits —
     * or, where it cannot park (a userland fiber, switching blocked), warns and
     * returns false. Set and cleared after each slice by
     * oxphp_session_after_slice(); also cleared as the scheduler is torn down
     * (oxphp_scheduler_destroy()) and when a fatal error between two slices
     * ends the serve loop (oxphp_scheduler_return_session_holder()). */
    oxphp_request_fiber *session_holder;
    /* How many requests wait in session_start(), and the next place in that
     * line to hand out. */
    uint32_t session_waiters;
    uint64_t session_wait_next;

    /* The first request this loop started, while no other may be admitted beside
     * it: until it ends, or OXPHP_FIRST_REQUEST_ALONE_NS after the tick first
     * finds it waiting. NULL after that, and throughout where no runtime hook is
     * installed.
     *
     * That request is the one that builds what the application keeps for the
     * worker's life, a lazily built container for one. A hooked socket wait inside
     * the build would otherwise hand the worker to the next request, and that
     * request would find the build half done. Only under runtime hooks: without
     * them a request suspends only at a point the application called on
     * purpose. */
    oxphp_request_fiber *first_alone;
    /* When first_alone stops holding the others back; 0 until it first waits. */
    uint64_t first_alone_until_ns;

    /* Set by the serve loop while the worker retires with requests in flight:
     * the tick takes no request, and ends an open stream at once, as a drain
     * does. */
    bool retiring;
    /* Whether this loop has started a request yet. */
    bool first_started;

    /* Shared handler closure (passed to all fibers) */
    zend_fcall_info *shared_fci;
    zend_fcall_info_cache *shared_fcc;

    /* Error tracking across fibers: how many requests in a row came apart on
     * this worker. Kept here rather than in the serve loop because both dispatch
     * paths finalize through oxphp_scheduler_finalize_fiber(), which is what
     * writes it, and only one of them runs per-iteration bookkeeping — the loop
     * reads this directly so its breaker sees the requests that never suspend. */
    int consecutive_errors;
    uint64_t total_requests_done;

    /* The max_execution_time every request starts with: what the worker's boot
     * left it at. Taken by oxphp_scheduler_own_execution_timer(). */
    zend_long timeout_baseline;

    /* The fiber.stack_size every fiber this scheduler starts gets: the
     * directive's value when the scheduler was set up — for a worker, what its
     * boot left it at; for the task scheduler, at the thread's first task. The
     * directive itself stays on the thread while a request or task that set it
     * is parked, and the pool keeps a fiber for the scheduler's life, so a
     * fiber started from the live value would keep that size for good. */
    size_t fiber_stack_size;

#ifdef HAVE_PUTENV
    /* The putenv() entries the thread had when the scheduler took over — what
     * the worker's boot set, or an async thread before its first task — kept
     * out of BG(putenv_ht) while the scheduler serves, and the fiber that set
     * each name put into that table since. Taken by oxphp_scheduler_own_putenv(). */
    HashTable putenv_boot;
    HashTable putenv_owner;
#endif

    /* The shutdown functions the worker script registered before its loop,
     * kept off the thread while the loop serves, so that they run as the script
     * ends rather than as its first request does. NULL if it registered none.
     * Taken by oxphp_scheduler_own_registrations(). */
    HashTable *boot_shutdown_functions;

    /* Readiness backend for descriptor waits: one epoll instance per scheduler,
     * which is one per thread since both schedulers are thread-local, plus a
     * one-shot timer registered inside it so an idle wait can be bounded
     * without asking the kernel for a millisecond-granularity timeout. Created
     * on the first park and closed by oxphp_scheduler_destroy(); -1 until then,
     * so a worker whose requests never wait on a descriptor pays nothing. */
    int epfd;
    int timer_fd;

    /* Which registration each watched descriptor currently belongs to, so a
     * removal can be checked against the registration that made it — a
     * descriptor number can be closed and handed to a new connection while its
     * first waiter is still parked. Open-addressed on the descriptor, capacity
     * reg_mask + 1 (a power of two), NULL until the first park. Freed by
     * oxphp_scheduler_destroy(). Layout is private to oxphp_fiber.c. */
    struct oxphp_io_reg *reg_slots;
    uint32_t reg_mask;
    uint32_t reg_count;

    /* Whether this scheduler is counted in oxphp_schedulers_on_thread. */
    bool on_thread;
} oxphp_fiber_scheduler;

/* ─── TLS: current fiber pointer ───────────────────────── */

/* Set when a fiber is executing, NULL in scheduler context.
 * Used by oxphp_async_await/oxphp_sleep to detect fiber mode. */
extern __thread oxphp_request_fiber *oxphp_current_fiber;

/* Raised while the server runs user code on a request fiber at a point where
 * handing the thread to another request would hand it this one's thread state
 * as well. Every suspend point of ours takes its blocking path while it is up, as
 * it does under zend_fiber_switch_blocked(). Not the engine's switch block: that
 * one also makes Fiber::start() and the rest throw, and that user code is free
 * to run a client of its own on userland fibers. */
extern __thread uint32_t oxphp_park_blocked;

/* Blocks the engine's fiber switch where the PHP that runs next is in a Fiber the
 * application started, for a window that Fiber, suspended, would leave open. True
 * where zend_fiber_switch_unblock() is to follow. */
bool oxphp_fiber_switch_block_inside(void);

/* PHP that runs next runs in a Fiber the application started, or in the engine's
 * destructor Fiber: not on a request's or task's own context, nor outside any. */
bool oxphp_in_application_fiber(void);

/* Call `orig`, which scans a text and can run user code in the middle of it, with the
 * scanner's state put back to what the call found however it ends, a bailout included, and
 * off the thread while the Fiber it runs in is switched out. For the scanner of PHP code
 * and that of INI files. */
void oxphp_language_scan_held(zif_handler orig, INTERNAL_FUNCTION_PARAMETERS);
void oxphp_ini_scan_held(zif_handler orig, INTERNAL_FUNCTION_PARAMETERS);

/* How many fiber schedulers this thread runs: from oxphp_scheduler_init() until
 * oxphp_scheduler_release_thread(). With one up and no request or task fiber
 * current, the code running is on the scheduler's own frame, between slices —
 * a destructor of what a finished request left, a collection — where nothing
 * can park, and a request or task parked on the thread cannot run until that
 * code returns. */
extern __thread uint32_t oxphp_schedulers_on_thread;

/* fiber_id of the currently executing request fiber, 0 outside fiber context.
 * Registered into the bridge at MINIT (oxphp_bridge_set_current_fiber_id_fn)
 * so Rust can tag async promise ownership at creation. */
uint64_t oxphp_fiber_current_id(void);

/* Non-zero while a task fiber whose task_code_in_request_memory is set runs on
 * this thread, 0 elsewhere. Registered into the bridge at MINIT
 * (oxphp_bridge_set_current_task_code_in_request_memory_fn) so Rust can pass
 * the flag on to the tasks that task dispatches. */
int oxphp_fiber_current_task_code_in_request_memory(void);

/* ─── Userland fiber object plumbing ───────────────────── */

/* Build the fabricated internal function that every request/task fiber runs as
 * its callable. Called once from the extension MINIT. */
void oxphp_fiber_minit(void);

/* Record where the running request is, for the cleanup after a bailout that no
 * error preceded. Called immediately before the write path's cancellation
 * bailout. */
void oxphp_fiber_record_cancel_bailout_frame(void);

/* VM stack pages of their own for the PHP that C code calls in the middle of
 * work it has to finish: a callback libcurl runs in a transfer. A bailout out
 * of that PHP can then be caught there and raised again once the C has
 * returned, with the frames it abandoned left as a bailout leaves them: on the
 * caller's page, zend_call_function() would hand their memory to the next
 * call as it returns. */
typedef struct {
    zend_vm_stack outer;
    zend_vm_stack page;
    zend_execute_data *bottom; /* a frame of no name at the page's base */
    /* The bailout site recorded before the callback, put back after it. */
    zend_fiber_context *site_context;
    zend_execute_data *site_frame;
} oxphp_callback_stack;

/* Moves the VM stack onto a page of its own, with `below` under its bottom. */
void oxphp_callback_stack_enter(oxphp_callback_stack *s, zend_execute_data *below);
/* Back onto the caller's page, with `self` current, after a return. */
void oxphp_callback_stack_leave(const oxphp_callback_stack *s, zend_execute_data *self);
/* After a bailout out of the PHP: leaves its frames to what the bailout raised
 * again from `raiser` reaches — the recovery in a worker, the end of the request
 * outside one — and goes back as the leave does. False where that cannot take
 * them, with the frames left on the page and `below` linked again under them:
 * the bailout then has to go on as it is. */
bool oxphp_callback_stack_abandon(const oxphp_callback_stack *s, zend_execute_data *self,
                                  zend_execute_data *raiser);

/* Drop a destructed-flag snapshot that no recovery took back: the request it
 * was taken in is shutting down. Called from the extension's RSHUTDOWN. */
void oxphp_fiber_forget_destructed_snapshot(void);

/* Whether the thread is running the user code of a recovery after a bailout —
 * a destructor of what the abandoned frames held — with no fatal raised there
 * yet, and not past the grace that recovery's dropped writes get. The write path
 * lets such a write through when its client has left, where it would end a
 * stream. */
bool oxphp_fiber_recovery_absorbs_writes(void);

/* What the thread has recovered from since this was last called, which lowers the
 * answer. No release after a bailout reaches what C code held in its own locals, so a
 * worker may be holding some after any; after one that left an internal function, as
 * much as that function was working on. */
typedef enum {
    OXPHP_RECOVERY_NONE = 0,
    OXPHP_RECOVERY_PLAIN,
    OXPHP_RECOVERY_THROUGH_INTERNAL,
} oxphp_recovery_kind;

oxphp_recovery_kind oxphp_fiber_take_recovery(void);

/* Put memory_limit back in force on this thread after an error was reported
 * past it, which can leave the allocator enforcing no limit at all. True when
 * the limit is in force; false when more than it is still in use after the
 * allocator's caches were handed back — memory something still holds. See
 * the definition in oxphp_fiber.c. */
bool oxphp_fiber_heap_back_under_limit(void);

/* Whether oxphp_fiber_heap_back_under_limit() has failed since the error that
 * took the limit out: what holds the memory outlives the request, and the thread
 * is to be retired. Not while the server drains, when a worker that retires is
 * booted again in the middle of the drain (see the serve loop's quiet check). */
bool oxphp_fiber_heap_limit_lost(void);

/* Whether the request or task running now is not to park: its own error took
 * the heap past memory_limit, and its end has not tried to put the limit back
 * yet. Puts it back first where it can. See the definition in oxphp_fiber.c. */
bool oxphp_fiber_heap_refuses_park(void);

/* How much heap the fibers this thread has created hold for as long as the
 * scheduler lives: a stack, a structure and an object each. Only goes up. What
 * the worker's heap grew by in a stretch, less what this grew by in it, is what
 * the worker's own work added — the pool of fibers is the server's growth, and no
 * request's. */
uint64_t oxphp_fiber_pool_heap_bytes(void);

/* Fill `fci`/`fcc` with a zero-argument call to that function. The fcc carries
 * the handler directly, so no name lookup happens and the function stays out of
 * the global function table — userland can neither see nor call it. */
void oxphp_fiber_loop_fci(zend_fcall_info *fci, zend_fcall_info_cache *fcc);

/* One-shot handoff: set immediately before zend_fiber_start(), consumed by the
 * loop handler on its first line. Safe because zend_fiber_start() enters the
 * fiber synchronously on the same thread with nothing running in between. */
extern __thread oxphp_request_fiber *oxphp_fiber_starting;

/* Names the fiber the scheduler is currently switching into, for the whole time
 * it is in there, and NULL otherwise. A fiber that wakes from a park to find the
 * token naming someone else was resumed by userland — a request's own \Fiber
 * object escapes through \Fiber::getCurrent() into any library that keys on the
 * running fiber, and one of them resumed it. That wake installs none of the
 * request's state and nothing in the scheduler is waiting on it, so the fiber
 * refuses it instead of running on. */
extern __thread oxphp_request_fiber *oxphp_fiber_resume_token;

/* ─── Context switch primitives ────────────────────────── */

/* Switch from the scheduler into `fiber`, delivering `value` (NULL = null).
 * Returns once the fiber suspends or parks at the bottom of its loop. Callers
 * are responsible for the C-stack-bound save/restore around it. */
void oxphp_fiber_enter(oxphp_request_fiber *fiber, zval *value);

/* Suspend the running fiber back to its scheduler. Called from the fiber's own
 * context only. Returns 0 when the fiber was resumed normally. */
int oxphp_fiber_park(oxphp_request_fiber *fiber);

/* ─── Scheduler API ────────────────────────────────────── */

void oxphp_scheduler_init(oxphp_fiber_scheduler *sched);
/* End the requests still parked on a worker that is retiring, each on its own
 * state and into its own response, before the teardown below — which cannot.
 * Request schedulers only: it finalizes what it unwinds, and finalizing sends a
 * response. */
void oxphp_scheduler_retire_fibers(oxphp_fiber_scheduler *sched);
void oxphp_scheduler_destroy(oxphp_fiber_scheduler *sched);
/* For a serve loop a fatal error between two slices has ended, in place of the
 * teardown above: the session the request parked with open goes back on the
 * thread, for the worker script's own shutdown to write and close. */
void oxphp_scheduler_return_session_holder(oxphp_fiber_scheduler *sched);
/* Take the scheduler off oxphp_schedulers_on_thread; a second call does nothing.
 * Part of the teardown above, and called on its own where a fatal error skips
 * it. */
void oxphp_scheduler_release_thread(oxphp_fiber_scheduler *sched);

/* Never NULL: an allocation that fails bails out instead of returning. */
oxphp_request_fiber *oxphp_scheduler_create_fiber(
    oxphp_fiber_scheduler *sched,
    zend_fcall_info *fci,
    zend_fcall_info_cache *fcc
);

/* Run a NEW request on `fiber`, fresh or recycled. Restores nothing from
 * php_state — that snapshot describes a suspended request only. */
void oxphp_scheduler_start_fiber(oxphp_fiber_scheduler *sched, oxphp_request_fiber *fiber);
/* Resume a fiber SUSPENDED mid-request, re-installing the state it saved. */
void oxphp_scheduler_resume_fiber(oxphp_fiber_scheduler *sched, oxphp_request_fiber *fiber, zval *value);
void oxphp_scheduler_finalize_fiber(oxphp_fiber_scheduler *sched, oxphp_request_fiber *fiber);

/* Take the thread's max_execution_time timer for the requests the scheduler
 * runs, each on a deadline of its own: what the boot left max_execution_time at
 * becomes the limit every request starts with, and the timer the boot was
 * running under is stopped. Called once, before the first request. */
void oxphp_scheduler_own_execution_timer(oxphp_fiber_scheduler *sched);

/* From here on, watch every ini change at the directive's handler: note which
 * request changes each directive that goes back as the request that changed it
 * ends (see php_state.ini_changed), and keep a change counted as one when the
 * entry is put back while the change waits in its handler. Called on the thread
 * that serves, ahead of the boot script: a Fiber of its can leave a change
 * waiting there for a request to resume. */
void oxphp_ini_watch_changes(void);
/* Tell a change waiting in the entry's handler that the value it read there has
 * been released, and the entry given the one it has now. */
void oxphp_ini_note_value(const zend_ini_entry *entry);
/* Free what that watch keeps. After the engine's request shutdown has put the
 * thread's ini back, which goes through the watch too. */
void oxphp_ini_unwatch_changes(void);
/* Give it back as the serve loop ends, armed for what follows as for a script. */
void oxphp_scheduler_release_execution_timer(const oxphp_fiber_scheduler *sched);
/* Take over putenv()'s entries for the requests or tasks the scheduler runs:
 * what the boot set becomes what every request's putenv() is put back to, and
 * what a request or task sets is put back as it ends. Called once, before the
 * first request or task. */
void oxphp_scheduler_own_putenv(oxphp_fiber_scheduler *sched);
/* Give it back as the serve loop or the task scheduler ends, with what requests
 * or tasks still had set in it put back first. */
void oxphp_scheduler_release_putenv(oxphp_fiber_scheduler *sched);
/* What the worker script registered before its loop stays the script's: its
 * shutdown functions are taken off the thread, to run as the script ends rather
 * than as the first request does, and its declare(ticks) functions are the
 * ones every request is called on the ticks of; any other belongs to the
 * request that registered it, or to none. Called once, before the first
 * request. */
void oxphp_scheduler_own_registrations(oxphp_fiber_scheduler *sched);
/* Give the shutdown functions back as the serve loop ends, ahead of any left on
 * the thread, for the script's own end to run. */
void oxphp_scheduler_release_registrations(oxphp_fiber_scheduler *sched);
/* unregister_tick_function() is about to look for the entry to take off, which
 * is to be one of the request's before one of the worker script's. */
void oxphp_fiber_note_tick_function_unregistering(void);
/* unregister_tick_function() has just returned, whether or not it took an
 * entry off the list. */
void oxphp_fiber_note_tick_function_unregistered(void);
/* putenv() has just answered `set` for `setting`: record the request or task the
 * name now belongs to, whose end puts it back. */
void oxphp_fiber_note_putenv(const char *setting, size_t setting_len, bool set);
/* pcntl_signal() is about to allocate the entries it queues signals in, having
 * none to spare. */
bool oxphp_fiber_pcntl_is_out_of_entries(void);
/* It has: note them, for a recovery from a fatal in a signal handler. */
void oxphp_fiber_pcntl_note_entries(void);
/* They go with the request's memory. */
void oxphp_fiber_pcntl_forget_entries(void);
/* set_error_handler() or restore_error_handler() is about to act. */
void oxphp_fiber_error_handler_changing(void);
/* It has. */
void oxphp_fiber_error_handler_changed(void);
/* Take the directory the thread stands in as the one every request or task the
 * thread runs from now on starts in; called once, before the first. */
void oxphp_cwd_own(void);
/* And let go of it as the thread stops running them. */
void oxphp_cwd_release(void);
/* Put the thread back there and let go of it, as the serve loop ends: what runs
 * after it, the worker script past oxphp_worker() and its shutdown functions,
 * stands where the boot did, not in the last request's directory. */
void oxphp_cwd_leave(void);
/* chdir() has just moved the thread. */
void oxphp_fiber_note_chdir(void);
/* Take the process's file mode mask as the server's; at startup, before any
 * worker thread runs. */
void oxphp_umask_minit(void);
/* The thread runs requests or tasks one after another from now on, each
 * starting with the server's mask, which a mask the boot set becomes; called
 * once, before the first. */
void oxphp_umask_own(void);
/* Give the process the server's mask back if what ran on this thread set one:
 * as a request or task ends or parks, before the thread waits with none
 * running, and as it stops running them. */
void oxphp_umask_end(void);

/* ─── Locale, mbstring settings, time zone and SOAP call per request ─── */

/* The locale, the mbstring settings, the default time zone and what ext/soap keeps
 * for a call each request or task on this thread starts under are the ones it has
 * here: taken once the worker's boot is past, or before a pool thread's first task
 * starts, given back as the thread stops running them. */
void oxphp_regional_floor_take(void);
void oxphp_regional_floor_leave(void);
/* Have the fatal about to be raised end the request inside a SOAP call too: SoapClient
 * throws it as a SoapFault otherwise, which the application can catch and go on.
 * The call puts back what this takes away.
 * SYNC: php-src 8.4.29 / 8.5.14 / 8.6.1 ext/soap/soap.c soap_real_error_handler(),
 *       SOAP_CLIENT_BEGIN_CODE(), SOAP_CLIENT_END_CODE() */
void oxphp_soap_throws_no_fault(void);
/* mb_regex_encoding() has just been given an encoding. */
void oxphp_fiber_note_mb_regex_encoding(void);

/* Free what the requests still parked on `sched` took off the thread, for a
 * serve loop left by a long jump: it abandons them with the worker's heap, which
 * does not hold the locale objects. */
void oxphp_scheduler_release_regional(oxphp_fiber_scheduler *sched);

/* The locale's part of the above, kept with setlocale()'s state. Defined in
 * oxphp_sapi.c. */
typedef struct oxphp_locale_parked oxphp_locale_parked;
void oxphp_locale_floor_take(void);
void oxphp_locale_floor_leave(void);
/* Put the thread back under its floor if what ran set a locale of its own. */
void oxphp_locale_enter_new(void);
/* Take the locale a request set off the thread and put the thread under its
 * floor; NULL, with nothing done, where it set none. */
oxphp_locale_parked *oxphp_locale_park(void);
/* Put the thread under the locale park took, or under its floor for NULL; owns
 * what it is given. */
void oxphp_locale_unpark(oxphp_locale_parked *parked);
void oxphp_locale_parked_free(oxphp_locale_parked *parked);
/* umask(), each request's own; installed over the builtin's handler. */
ZEND_NAMED_FUNCTION(oxphp_umask_replacement);
/* max_execution_time has been changed on a serving worker — set_time_limit(),
 * ini_set(), ini_restore(). Inside a request, it is that request's limit and
 * deadline that change; outside every request the timer is stopped again. */
void oxphp_fiber_time_limit_changed(void);
/* max_execution_time has been put back at the deactivate stage on a serving
 * worker, which stops the timer: the request putting it back, if any, has its
 * own deadline armed again for the rest of its end. */
void oxphp_fiber_time_limit_put_back(void);

/* Start watching a fiber's descriptors, so the scheduler can resolve their
 * readiness while the fiber is suspended. Returns false when the set cannot be
 * watched at all, which the caller must read as "this fiber may not park" — the
 * wait then falls to the caller's own blocking path. Takes the set as arguments
 * rather than reading it off the fiber, so a refusal leaves no half-written
 * suspension to undo. */
bool oxphp_io_park(oxphp_request_fiber *fiber, struct pollfd *fds,
                   struct oxphp_io_owner *owners, uint32_t nfds);

/* Stop watching them. Reads the set off the fiber, so it must run before the
 * suspension data is cleared. */
void oxphp_io_unpark(oxphp_request_fiber *fiber);

/* Report every descriptor an IO_WAIT-suspended fiber holds as unusable, so the
 * next tick resumes it instead of leaving it to its deadline. For the one event
 * readiness cannot deliver: closing a descriptor removes it from the readiness
 * instance without a word, so a fiber parked on a stream someone else closed
 * would otherwise wait out a timeout its connection will never answer — a day,
 * with mysqlnd's default. A no-op on a fiber suspended for any other reason. */
void oxphp_fiber_wake_io(oxphp_request_fiber *fiber);

/* End an IO_WAIT-suspended fiber's wait on the next tick as its deadline would, so
 * the wait reports a timeout. A no-op on a fiber suspended for any other reason. */
void oxphp_fiber_expire_io(oxphp_request_fiber *fiber);

/* ─── Which fiber a connection belongs to ─────────────────
 * Keeps one fiber's exchange on a connection out of another's while the first is
 * parked mid-exchange — see the block comment on the implementation for why a
 * shared connection needs this and what it costs. The key is whatever names the
 * connection at the level being guarded: a `php_stream *` for the socket ops, and
 * for the database entry points — which have to be guarded a level up, because
 * mysqlnd refuses a command while a query's result is still to be read before any
 * I/O — the driver's own connection handle where it can be reached, the client
 * object otherwise. Used by
 * the runtime hooks only; inert when nothing ever claims anything, which is every
 * mode with the hooks off. */

/* The fiber currently holding `key`, or NULL when no one does. */
oxphp_request_fiber *oxphp_claim_owner(void *key);

/* Record `owner` as holding `key`. The caller must have established that it is
 * unclaimed or already its own — this does not arbitrate. Returns false only when
 * the table could not grow, which leaves the connection unprotected and is the
 * caller's to report. */
bool oxphp_claim_acquire(void *key, oxphp_request_fiber *owner);

/* Forget `key` entirely, whoever held it. Called when a stream is closed, so that
 * an address handed out again starts unclaimed. */
void oxphp_claim_forget(void *key);

/* Record which fiber other than the holder has a transaction of its own open on
 * the connection `key` names: one its call began after its wait for the holder
 * gave up (see oxphp_db_take()). While recorded, that transaction holds the key
 * against every other fiber, the holder included (oxphp_claim_blocker()). NULL
 * clears it, as a call on the connection does once it finds the transaction ended.
 * Releasing the recorded fiber's claims clears it too, and so does the key's entry
 * going; the holder's release does not, and leaves the entry unheld for whoever
 * takes the key next. A no-op on a key with no entry. */
void oxphp_claim_set_own_txn(void *key, oxphp_request_fiber *fiber);

/* The fiber recorded for `key`, or NULL. */
oxphp_request_fiber *oxphp_claim_own_txn(void *key);

/* Record that `fiber` has a call running on the connection `key` names without the
 * claim, one let through after its wait gave up (see oxphp_db_take()). Until
 * oxphp_claim_unmark_unclaimed() oxphp_claim_blocker() names it to every other
 * fiber, the holder included — which of them wait for it is the caller's to
 * decide — and the key's entry stays when the holder's claims are released.
 * Returns whether it recorded `fiber`. A call of another fiber's recorded already
 * is left in place and the key's oxphp_claim_txn_seq() changed instead, so that
 * the call already out, which read it before, does not take what is open when it
 * returns for its own. A no-op on a key with no entry. */
bool oxphp_claim_mark_unclaimed(void *key, oxphp_request_fiber *fiber);

/* Clear what oxphp_claim_mark_unclaimed() recorded for `fiber`, once its call has
 * returned. Releasing the fiber's claims clears it too, for a call that never
 * returns. */
void oxphp_claim_unmark_unclaimed(void *key, oxphp_request_fiber *fiber);

/* The fiber `self` has to wait for before using `key`: the one holding it, or else
 * the one with a transaction of its own recorded on it, or else the one with a call
 * running on it without the claim; NULL when that is nobody or `self`. */
oxphp_request_fiber *oxphp_claim_blocker(void *key, const oxphp_request_fiber *self);

/* Record that the server status mysqlnd keeps for the connection `key` names was
 * last cleared by a change of user rather than set by a reply, and how far the
 * connection's stream had got then, as a nonzero count; 0 forgets it (see
 * oxphp_db_note_status_reset()). Kept with the key's entry and gone with it. A
 * no-op on a key with no entry. */
void oxphp_claim_set_status_reset(void *key, uint64_t at);
uint64_t oxphp_claim_status_reset(void *key);

/* A value that changes each time the record for `key` is written, even with what
 * it already held, each time oxphp_claim_touch() is called on it and each time
 * oxphp_claim_mark_unclaimed() finds another fiber's call there, and that no other
 * entry for the key ever had; 0 with no entry. Compared across a call to tell
 * whether anything else used the connection while the call ran. */
uint64_t oxphp_claim_txn_seq(void *key);

/* Change oxphp_claim_txn_seq() for `key`: called after every guarded call on the
 * connection, whoever made it. A no-op on a key with no entry. */
void oxphp_claim_touch(void *key);

/* Whether any key with its low bit set is held by a fiber other than `self`.
 * Pointers the allocator hands out are never odd, so the tag marks keys that are
 * not addresses — the persistent PDO constructors' per-source keys — and this is
 * how a constructor with no source of its own asks whether any source is taken.
 * A walk of the whole table, for a caller that is about to wait anyway. */
bool oxphp_claim_tagged_held_by_other(oxphp_request_fiber *self);

/* A cURL call that waits for its handles, from its first round of waiting to the
 * end of the last: `enter` again after re-reading the keys keeps its place. */
void oxphp_curl_wait_enter(oxphp_request_fiber *self, void *const *keys, uint32_t take,
                           uint32_t total);
void oxphp_curl_wait_leave(oxphp_request_fiber *self);

/* Whether a call that would claim the first `take` of `keys` must let a waiting
 * call go first: one that came before it (any waiting call, if `self` is not
 * waiting), claims one of the same handles, and could have all of its handles now. */
bool oxphp_curl_turn_is_anothers(const oxphp_request_fiber *self, void *const *keys,
                                 uint32_t take);

/* A curl_multi_select() on `multi` returned `count`, above 0: every waiting call
 * that claims `multi` keeps it in its `activity`. */
void oxphp_curl_waiters_saw_activity(const void *multi, zend_long count);

/* A socket write waiting for the fiber parked on its stream to finish its
 * exchange. The waiter names the stream in its own `io_op` for the length of the
 * wait, and `enter` lists it where a close of that stream can find it; `leave`
 * takes it out. Leaving is idempotent. */
void oxphp_stream_wait_enter(oxphp_request_fiber *self);
void oxphp_stream_wait_leave(oxphp_request_fiber *self);

/* Mark `stream` closed in the operation chain of every waiting write that names
 * it. Called by the close hook before the stream is freed. */
void oxphp_stream_waiters_mark_closed(const struct _php_stream *stream);

/* Empty that list without touching its entries, for a serve loop left by a long
 * jump: the fibers on it are abandoned there, and their structs do not outlive
 * the worker's heap, while every later close on the thread walks the list. */
void oxphp_stream_waiters_abandon(void);

/* Run one tick of the event loop: check try_recv, timers, await results. */
int oxphp_scheduler_tick(oxphp_fiber_scheduler *sched);

/* Idle backoff that waits on the descriptors parked fibers are blocked on,
 * rather than sleeping blind for the same interval. Returns false when there
 * was nothing to wait on, or when the wait itself failed — either way the
 * caller must fall back to its own sleep, or the loop would spin. */
bool oxphp_scheduler_io_backoff(oxphp_fiber_scheduler *sched, int64_t ns);

/* Same, for this thread's async-task scheduler. Returns false when nothing is
 * parked on a descriptor (or no task scheduler exists yet). */
bool oxphp_async_sched_io_backoff(int64_t ns);

/* Nanoseconds until the earliest deadline this thread's task scheduler is
 * holding — a per-call await timeout or a hooked socket's read/write deadline.
 * Returns 0 when no parked fiber has one, and 1 when one has already elapsed
 * (the next tick will act on it). The driver bounds its idle wait by this, so
 * a deadline set on this thread is honoured to its own precision rather than
 * to the driver's backoff. Sleep timers are not here: those live in the Rust
 * timer registry, which the driver reads directly. */
uint64_t oxphp_async_sched_next_deadline_ns(void);

/* Save/restore PHP state around context switches. */
void oxphp_fiber_save_php_state(oxphp_request_fiber *fiber);
void oxphp_fiber_restore_php_state(oxphp_request_fiber *fiber);

/* Build a worker-mode request's input. Called in this order, and from inside the
 * request's own fiber (oxphp_fiber_loop_handler) rather than from the prep that
 * runs on the worker's stack, because the middle step runs PHP: the body parse
 * raises its limit diagnostics through the application's set_error_handler.
 *
 *   1. oxphp_reset_request_post_state()      — give back the SAPI post state of
 *      whoever ran last, so that nothing of theirs is still registered when the
 *      auto-global callbacks below ask the SAPI for a parsed body.
 *   2. oxphp_reset_request_context_globals() — $_GET, $_COOKIE and above all
 *      $_SERVER, complete with REQUEST_TIME. $_POST and $_FILES come out of this
 *      empty; step 3 fires them again once there is a body to build them from.
 *      The input storage ext/filter keeps for INPUT_GET and INPUT_COOKIE is filled
 *      here too, and for INPUT_POST by step 3, through the input filter.
 *   3. oxphp_reset_request_body_globals()    — read the body, then $_POST,
 *      $_FILES and $_REQUEST. Everything it raises reads step 2's $_SERVER.
 *
 * The counterpart is the end of the request, which destroys all of it
 * (oxphp_scheduler_finalize_fiber): between two requests a worker holds no
 * request's superglobals at all, so there is nothing for the next one — or for
 * anything running in the gap — to read as its own. */
void oxphp_reset_request_post_state(void);
void oxphp_reset_request_context_globals(void);
void oxphp_reset_request_body_globals(void);

/* Release what the body parse left: the uploaded-file temp files and the
 * buffered body stream. The counterpart of the call above, at the end of the
 * request rather than the start, because that is the only point at which the
 * fields in SG() are known to describe the request being ended. */
void oxphp_release_request_post_state(void);

/* Wrap and unwrap the two places a request body comes into being outside the
 * rebuild above — sapi_module.read_post and the php:// wrapper's opener — so
 * that every body is owned by the request that will have to release it.
 * Installed once at MINIT on the startup thread, before any worker exists, and
 * put back at MSHUTDOWN, like the runtime hooks. */
void oxphp_request_body_hook_install(void);
void oxphp_request_body_hook_restore(void);

/* Called by the request_parse_body() wrapper before the original runs, in the
 * calling request's fiber with switching blocked, once a claim on a closed body
 * has been let go of (oxphp_forget_closed_body()). php-src puts the new parse's
 * body and content-type copy where the previous parse's stand without freeing
 * them, and up to 8.4.28 / 8.5.13 / 8.6.0 its uploaded-file hash as well; this
 * keeps the previous body and hash for the end of the request to release. The
 * copy is the wrapper's to free. */
void oxphp_supersede_request_body_parse(void);

/* Let go of a claim on a body that has been closed, and take that body out of
 * SG(request_info).request_body, which can still name it. Called as a parked
 * request resumes, and, in every mode, before request_parse_body() and the
 * php:// opener read what SG() names. */
void oxphp_forget_closed_body(void);

/* Called by the same wrapper once the original has returned, likewise. Keeps
 * the uploaded-file hash the call leaves standing: when the call was made from
 * an enclosing one's error handler, that one's parse comes next, and up to
 * 8.4.28 / 8.5.13 / 8.6.0 rfc1867 puts its own hash in place before it reads a
 * byte (main/rfc1867.c), so no hook of ours sees the one it replaces. Later
 * releases add to the hash instead. */
void oxphp_keep_request_body_parse_files(void);

/* Forget, without releasing, the request-body state the extension keeps per
 * thread, once the engine's request shutdown has destroyed the resource list
 * and the heap it names. */
void oxphp_request_body_forget(void);

/* Whether rfc1867 is inside a multipart parse on this thread, and, after a
 * bailout out of one, destroy the table of upload names it leaves. */
bool oxphp_multipart_parse_running(void);
void oxphp_multipart_parse_abandon(void);

/* A request-body parse running on this thread — the worker's input build or a
 * request_parse_body() call — from its post reader to the end of its post
 * handler. php-src reads the body there across the application's error handler:
 * the reader rewinds SG(request_info).request_body after a warning without
 * checking it (main/SAPI.c sapi_read_standard_form_data), and
 * php_std_post_handler goes on reading the stream it took from SG() before one.
 * `body` is that stream, set once the reader has run; a nested call puts another
 * body in SG() while the enclosing handler still reads its own. Parses nest
 * only with fiber switching blocked, so they end in the order they began. */
typedef struct oxphp_body_parse {
    php_stream *body;
    struct oxphp_body_parse *outer;
} oxphp_body_parse;

void oxphp_body_parse_enter(oxphp_body_parse *parse);
void oxphp_body_parse_leave(oxphp_body_parse *parse);
/* Forget every frame, after a bailout caught where no parse encloses the catch. */
void oxphp_body_parse_abandon(void);
/* Whether a running parse reads `stream`, which must then not be closed. */
bool oxphp_body_parse_holds(const php_stream *stream);

/* fclose() or pclose() is about to close `stream` — the stream it was given,
 * or the one enclosing it. When that is a request body, SG() stops naming it
 * and the php://input streams reading through it are retired, so that neither
 * is left with a pointer to a freed stream. */
void oxphp_body_closing(php_stream *stream);

/* Reset SG(request_parse_body_context) the way sapi_activate() does. */
void oxphp_reset_request_parse_body_context(void);

/* For request_parse_body() outside a request fiber: keep the upload hash that
 * stands before a call for the end of its request to unlink. In the classic
 * mode that is the module's post-deactivate, which unlinks every kept one but
 * the hash standing then; in worker mode, the finalize of the request ending. */
void oxphp_keep_classic_parse_files(void);
void oxphp_release_classic_parse_files(void);

/* Targeted per-fiber request init (safe to call while other fibers are suspended).
 * Unlike oxphp_soft_reset(), this does not tear down the output layer: it resets
 * only the per-request cells standing on the thread. */
void oxphp_fiber_init_request_state(void);
/* Clear what a request left of its error state on the thread: the last error,
 * the connection status, the error mode and, from 8.6, the stream errors. */
void oxphp_error_state_clear(void);

/* Let go of what stands on the thread ahead of a request, before the response of a
 * new one is set up or a parked one's is put back. Runs PHP; a fatal in there is
 * recovered from. */
void oxphp_fiber_release_between_requests(const oxphp_fiber_scheduler *sched);
/* The same for one release of the caller's, which takes each thing off the thread
 * before letting go of it: after a fatal it is run again for the rest. */
void oxphp_fiber_release_unowned(void (*release)(void));
/* Put back every ini directive still changed, with nothing in flight on the
 * worker. Reports nothing to the application's error handler; a bailout on the
 * way retires the worker, and the answer is then true. */
bool oxphp_fiber_put_back_ini_when_idle(void);
/* Hand each entry of the set of changed ini directives to `take`, and empty the
 * set, with nothing a handler reports reaching the application's error handler.
 * The set is off the thread while it is walked: a directive a handler changes on
 * the way goes into a new one, as a change made after the walk, once it has been
 * taken; one still waiting takes the change with it. */
void oxphp_ini_take_set_quietly(void (*take)(zend_ini_entry *entry));
/* Keep the path PHP resolved the boot script's open_basedir to as the one every
 * request starts under. Before the baseline is taken, which lets go of the value. */
void oxphp_open_basedir_own(void);
/* Give the thread's open_basedir back to its ini entry. Past the last user code. */
void oxphp_open_basedir_disown(void);
/* Keep the module SessionHandler's methods call as the boot left it, for putting
 * session.save_handler back. Called once the baseline has been taken. */
void oxphp_session_own_default_mod(void);

/* Give back the request cells a worker would otherwise carry from one request
 * into the next: thread state PHP resets as a request starts up or empties as
 * one ends, where a worker starts up once and ends once. On the fast path,
 * php_output_activate() has already cleared the output ones. Called as a
 * request starts, on either path into one. Runs no PHP. */
void oxphp_reset_request_cells(void);

/* Give back what the URL rewriter holds for a request, as the engine's request
 * shutdown does. Only once no output handler is left that reads it — see
 * oxphp_url_rewriter_free(). */
void oxphp_url_rewriter_reset(void);

/* Give the session state on this thread back, near enough to the way the end of
 * a request would: write the session out and close the save handler, then
 * release the id, the array and the symbol table's entry for $_SESSION. Every
 * other SAPI does this per request, out of the session module's own request
 * shutdown; a worker reaches that one only when it is torn down.
 *
 * Near enough, and not the whole of it: the module's request shutdown also
 * drops the nine callables session_set_save_handler() stores, and this does not.
 * A handler registered from the worker's bootstrap has to outlive the request
 * that registered it or no later request has one at all, and nothing here can
 * tell that apart from a handler a request registered for itself. So a request
 * that registers its own leaves it — and whatever it closes over — standing on
 * the worker until another registration replaces it.
 *
 * Unconditional, so the caller owns the question of whether it is safe — the
 * end of a request always is, because what stands is its own. Runs PHP, and
 * leaves the caller to recover from a fatal in it: one that cleared the current
 * frame, and one PHP caught itself, which left only CG(unclean_shutdown). */
void oxphp_session_release_request_state(void);
/* The same where no request owns what stands and none files a fatal in it: a
 * no-op with no session state on the thread, and recovers from the fatal. */
void oxphp_session_release_orphan(void);

/* The line session_start() waits in, for the hook in ext/oxphp_sapi.c; the
 * rule is described with the rest of the session state in ext/oxphp_fiber.c.
 *
 * wait_needed: whether `self` may not start a session yet — another request
 * holds the worker's session, or one that began waiting before `self` still
 * waits. held_by_other: the first of those alone. wait_begin and wait_end take
 * and give back `self`'s place; wait_end is safe to call on a request that
 * holds none.
 *
 * waits_for: whether `waiter` is in that line while `holder` holds the
 * session it waits for — the one case where a request waiting on a connection
 * `waiter` holds would wait on itself. */
bool oxphp_session_slot_wait_needed(const oxphp_request_fiber *self);
bool oxphp_session_slot_held_by_other(const oxphp_request_fiber *self);
void oxphp_session_slot_wait_begin(oxphp_request_fiber *self);
void oxphp_session_slot_wait_end(oxphp_request_fiber *self);
bool oxphp_session_slot_waits_for(const oxphp_request_fiber *waiter,
                                  const oxphp_request_fiber *holder);

/* ─── Async-task scheduler (Rust-driven via bridge callbacks) ───
 * Registered into the bridge at MINIT via
 * oxphp_bridge_set_async_sched_callbacks. See ext/bridge/oxphp_bridge.h
 * for the contract. Stub bodies land first; the real per-thread task
 * scheduler fills them in. */
int64_t oxphp_async_sched_spawn(void *op_array, void *static_vars,
                                int bind_this, uint32_t argc, void *args,
                                void *cancel_cell, int code_in_request_memory,
                                const void *task_trace);
int     oxphp_async_sched_tick(void);
int64_t oxphp_async_sched_poll_completed(void **out_retval,
                                         const char **out_exc_class,
                                         const char **out_exc_message);
void    oxphp_async_sched_release(int64_t fiber_id);
int     oxphp_async_sched_cancel(int64_t fiber_id);

/* ─── Pending-exception discard ──────────────────────────
 * Drop whatever is standing in EG(exception), slot before object, draining
 * until the slot is empty. Bounded: after OXPHP_EXCEPTION_DRAIN_LIMIT turns the
 * last object is dropped with its destructor refused, because a pair of
 * destructors that throw each other would otherwise spin for ever on flat
 * memory. See the definition in oxphp_fiber.c for the whole argument. */
#define OXPHP_EXCEPTION_DRAIN_LIMIT 16u
void    oxphp_discard_pending_exception(void);

/* ─── Decorated calls a bailout went past ────────────────
 * Ends, as failed and without running after(), the decorated calls open on the
 * running fiber context, or those on the frames from `frame` down to `bottom`.
 * Defined in oxphp_sapi.c. */
void    oxphp_decorator_frames_abandon(void);
void    oxphp_decorator_frames_abandon_to(const zend_execute_data *frame, const zend_execute_data *bottom);
/* Releases the exceptions that a fatal error in a decorator's after() left set
 * aside; destructors can run. Defined in oxphp_sapi.c. */
void    oxphp_decorator_release_orphans(void);

/* ─── Running out of memory, at a suspend point ──────────
 * Report an allocation past memory_limit that the engine let through and has
 * not reported yet, into the request or task running now; true if there was
 * one, and true while one it has reported stands — a request or task may not
 * park then. See the definition in oxphp_fiber.c. */
bool    oxphp_park_refused_for_oom(void);

#if PHP_VERSION_ID >= 80500
/* Let go of the backtrace PHP 8.5 keeps of the last fatal error on this thread,
 * which the engine frees, short of the next error, as a request is shut down —
 * and a worker does not shut one down between requests. Taken out of the slot
 * before it is destroyed. See the definition in oxphp_fiber.c. */
void    oxphp_fatal_backtrace_release(void);
#endif

/* Run the cycle collector from the serve loop, with the recovery a fatal in a
 * destructor it runs needs. False: a fatal got in the way, retire the worker. */
bool    oxphp_serve_loop_collect_cycles(void);

/* Raise the plugins' thread_idle event from the serve loop, with the same
 * recovery for a fatal in the PHP it calls. False: retire the worker. */
bool    oxphp_serve_loop_thread_idle(void);

/* While the thread's exception handler is hidden after a bailout, point at the
 * slot and stack set_exception_handler() and the functions beside it act on, and
 * answer true; false while it is not hidden. See the definition in
 * oxphp_fiber.c. */
bool    oxphp_exception_handler_state(zval **slot, zend_stack **stack);

/* A line in the server log, through the SAPI's logger: allocates nothing from
 * the request heap and is never redirected to the file error_log may name. See
 * the definition in oxphp_fiber.c. */
void    oxphp_log_server(const char *line);

/* Destroy this thread's task scheduler (frees fiber C stacks + task payload).
 * Called from the extension RSHUTDOWN; a no-op if no task ever spawned. */
void    oxphp_async_sched_shutdown(void);

#endif /* OXPHP_FIBER_H */
