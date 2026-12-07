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

$mode = (string) ($_GET['mode'] ?? '');

// With display_errors on, the failure's own message would follow "b\n", and the
// test compares the body exactly.
ini_set('display_errors', '0');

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
if ($mode === 'handled') {
    set_exception_handler(static function (Throwable $e): void {
    });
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
