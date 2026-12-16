<?php

declare(strict_types=1);

// Inner request for streaming/test_failed_stream_is_cut_short.
//
// Writes "a\n", flushed as a stream with status 201, and "b\n", not flushed,
// then ends as ?mode= says: throw (an uncaught exception), timeout (the time
// limit runs out), memory (the memory limit runs out), exit, handled (an
// exception a set_exception_handler() handler takes), finish (an uncaught
// exception, after which a shutdown function calls oxphp_finish_request()), or
// caught (an exception that leaves an included file and that the script catches
// before it returns).
// ?mode=unsent starts a stream with oxphp_stream_start(), flushes nothing, and
// throws. rendered, stuck and early do the same, and a set_exception_handler()
// handler answers with 500 and an error page it flushes: rendered writes into
// an output buffer, so the handler can still set the status; stuck writes
// without one, so PHP has sent the headers and refuses it; early also flushes
// the stream before writing, so the client has them. unwound writes into an
// output buffer too, and has PHP send the headers only while the exception
// unwinds the script: a generator's finally block flushes the stream.
// ?mode=large writes 400 KiB after "b\n", more than an HTTP/2 stream's window
// and a socket's buffers take at once, and throws.
// ?mode=shutdown and ?mode=destructor set a handler with set_exception_handler()
// and return; then a shutdown function, or the destructor of a global object,
// throws, and the handler takes it and writes its message. The shutdown
// function first writes whether set_exception_handler() and, where PHP has it,
// get_exception_handler() report the handler the script set.
// ?mode=internal sets a closure of an internal method as the handler, and a
// shutdown function throws.
// ?mode=late sets the handler of ?mode=shutdown and returns without a stream: a
// shutdown function opens it, writing "a\n", flushed, and "b\n", and the next
// one throws.
// ?mode=thrown throws before any stream; a shutdown function then opens one,
// writing "a\n", flushed, and "b\n".
// ?mode=names sets more distinct header names than a response may carry, then
// writes its stream and returns. ?mode=endless sets them too, then writes and
// flushes for up to 2 seconds; a shutdown function records how many passes it
// began and connection_status() in the marker file named by ?token=.
// ?mode=finishing sets them too, starts a stream with oxphp_stream_start() and
// writes, then calls oxphp_finish_request(), writes again and records
// connection_status() in that marker file. ?mode=implicit does the same with
// ob_implicit_flush() on and its first write in an output buffer, so the
// stream's first flush comes as oxphp_finish_request() closes that buffer.
// ?mode=bailed sets them too and starts a stream, and a
// header_register_callback() callback ends oxphp_finish_request() with a fatal
// before the stream has been flushed; a shutdown function that called
// ignore_user_abort(true) then writes and flushes for up to 2 seconds, until
// connection_aborted(), and records its passes and connection_status() in that
// marker file.
// ?mode=opened sets a handler that writes the exception's message and flushes,
// and returns without a stream; a shutdown function throws, so the handler
// opens the stream. ?mode=reopened does the same, and a second shutdown
// function throws after it.

$mode = (string) ($_GET['mode'] ?? '');

// With display_errors on, the failure's own message would follow "b\n", and the
// test compares the body exactly.
ini_set('display_errors', '0');

if ($mode === 'late') {
    set_exception_handler(static function (Throwable $e): void {
        echo "taken: {$e->getMessage()}\n";
    });
    register_shutdown_function(static function (): void {
        http_response_code(201);
        echo "a\n";
        oxphp_stream_flush();
        echo "b\n";
    });
    register_shutdown_function(static function (): void {
        throw new RuntimeException('a shutdown function failed');
    });
    return;
}
if ($mode === 'thrown') {
    register_shutdown_function(static function (): void {
        echo "a\n";
        oxphp_stream_flush();
        echo "b\n";
    });
    throw new RuntimeException('the script failed');
}
if ($mode === 'opened' || $mode === 'reopened') {
    set_exception_handler(static function (Throwable $e): void {
        echo "taken: {$e->getMessage()}\n";
        oxphp_stream_flush();
    });
    register_shutdown_function(static function (): void {
        throw new RuntimeException('a shutdown function failed');
    });
    if ($mode === 'reopened') {
        register_shutdown_function(static function (): void {
            throw new RuntimeException('another shutdown function failed');
        });
    }
    return;
}
if (in_array($mode, ['names', 'endless', 'finishing', 'implicit', 'bailed'], true)) {
    for ($i = 0; $i < 30000; $i++) {
        header("X-H$i: v", false);
    }
}
if ($mode === 'endless') {
    require_once __DIR__ . '/stream_probe.php';
    $marker = stream_probe_marker((string) ($_GET['token'] ?? ''));
    $pass = 0;
    register_shutdown_function(static function () use (&$pass, $marker): void {
        stream_probe_write($marker, $pass . ' ' . connection_status());
    });
    $until = microtime(true) + 2;
    while (microtime(true) < $until) {
        $pass++;
        echo "x\n";
        oxphp_stream_flush();
        oxphp_usleep(100_000);
    }
    return;
}
if ($mode === 'bailed') {
    require_once __DIR__ . '/stream_probe.php';
    $marker = stream_probe_marker((string) ($_GET['token'] ?? ''));
    oxphp_stream_start();
    header_register_callback(static function (): void {
        // A compile-time fatal: memory_limit would not do, as the engine turns
        // running out of memory in userland into an exit, not a bailout.
        eval('function strlen() {}');
    });
    register_shutdown_function(static function () use ($marker): void {
        ignore_user_abort(true);
        $pass = 0;
        $until = microtime(true) + 2;
        while (microtime(true) < $until && !connection_aborted()) {
            $pass++;
            echo "x\n";
            oxphp_stream_flush();
            oxphp_usleep(100_000);
        }
        stream_probe_write($marker, $pass . ' ' . connection_status());
    });
    oxphp_finish_request();
    return;
}
if ($mode === 'finishing' || $mode === 'implicit') {
    require_once __DIR__ . '/stream_probe.php';
    oxphp_stream_start();
    if ($mode === 'implicit') {
        ob_implicit_flush(true);
        ob_start();
    }
    echo "a\n";
    oxphp_finish_request();
    echo "b\n";
    stream_probe_write(stream_probe_marker((string) ($_GET['token'] ?? '')), 'went on ' . connection_status());
    return;
}

$rendering = in_array($mode, ['rendered', 'stuck', 'early'], true);
$unsent = $mode === 'unsent' || $mode === 'unwound' || $rendering;
if ($mode === 'rendered' || $mode === 'early' || $mode === 'unwound') {
    ob_start();
}
while ($mode === 'stuck' && ob_get_level() > 0) {
    ob_end_flush();
}
if ($unsent) {
    oxphp_stream_start();
} else {
    http_response_code(201);
}
if ($mode === 'early') {
    oxphp_stream_flush();
}
echo "a\n";
if (!$unsent) {
    oxphp_stream_flush();
}
echo "b\n";

if ($mode === 'timeout') {
    set_time_limit(1);
    while (true) {
    }
}
if ($mode === 'memory') {
    ini_set('memory_limit', '32M');
    $held = str_repeat('x', 64 * 1024 * 1024);
    // Reached only if the limit did not stop the script; exit ends the stream
    // as complete, so the test fails rather than passing on the throw below.
    exit;
}
if ($mode === 'exit') {
    exit;
}
if ($mode === 'names') {
    return;
}
if ($mode === 'caught') {
    try {
        include __DIR__ . '/fixture_failed_stream_include.php';
    } catch (RuntimeException) {
    }
    return;
}
if ($mode === 'finish') {
    register_shutdown_function('oxphp_finish_request');
}
if ($mode === 'shutdown' || $mode === 'destructor') {
    $handler = static function (Throwable $e): void {
        echo "taken: {$e->getMessage()}\n";
    };
    set_exception_handler($handler);
}
if ($mode === 'shutdown') {
    register_shutdown_function(static function () use ($handler): void {
        // Checking the callable below autoloads its class, and the autoloader
        // sets and restores a handler of its own first.
        spl_autoload_register(static function (string $class): void {
            set_exception_handler('is_int');
            restore_exception_handler();
            if ($class === 'LateHandler') {
                final class LateHandler
                {
                    public static function handle(Throwable $e): void
                    {
                    }
                }
            }
        });
        $got = function_exists('get_exception_handler') ? get_exception_handler() : $handler;
        $set = set_exception_handler('LateHandler::handle');
        restore_exception_handler();
        echo $set === $handler && $got === $handler ? "the handler\n" : "another handler\n";
        throw new RuntimeException('a shutdown function failed');
    });
    return;
}
if ($mode === 'internal') {
    set_exception_handler((new ArrayObject())->append(...));
    register_shutdown_function(static function (): void {
        throw new RuntimeException('a shutdown function failed');
    });
    return;
}
if ($mode === 'destructor') {
    $GLOBALS['failing'] = new class {
        public function __destruct()
        {
            throw new RuntimeException('a destructor failed');
        }
    };
    return;
}
if ($mode === 'handled') {
    set_exception_handler(static function (Throwable $e): void {
    });
}
if ($mode === 'large') {
    echo str_repeat('z', 400 * 1024);
}
if ($rendering || $mode === 'unwound') {
    set_exception_handler(static function (Throwable $e): void {
        http_response_code(500);
        echo "error page\n";
        oxphp_stream_flush();
    });
}
if ($mode === 'unwound') {
    $flushing = static function (): Generator {
        try {
            yield 1;
        } finally {
            oxphp_stream_flush();
        }
    };
    foreach ($flushing() as $_) {
        throw new RuntimeException('the stream failed');
    }
}
throw new RuntimeException('the stream failed');
