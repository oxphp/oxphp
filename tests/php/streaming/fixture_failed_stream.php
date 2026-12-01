<?php

declare(strict_types=1);

// Inner request for streaming/test_failed_stream_is_cut_short.
//
// Writes "a\n", flushed as a stream with status 201, and "b\n", not flushed,
// then ends as ?mode= says: throw (an uncaught exception), timeout (the time
// limit runs out), memory (the memory limit runs out), exit, handled (an
// exception a set_exception_handler() handler takes), or finish (an uncaught
// exception, after which a shutdown function calls oxphp_finish_request()).
// ?mode=unsent starts a stream with oxphp_stream_start(), flushes nothing, and
// throws.

$mode = (string) ($_GET['mode'] ?? '');

// With display_errors on, the failure's own message would follow "b\n", and the
// test compares the body exactly.
ini_set('display_errors', '0');

if ($mode === 'unsent') {
    oxphp_stream_start();
} else {
    http_response_code(201);
}
echo "a\n";
if ($mode !== 'unsent') {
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
if ($mode === 'finish') {
    register_shutdown_function('oxphp_finish_request');
}
if ($mode === 'handled') {
    set_exception_handler(static function (Throwable $e): void {
    });
}
throw new RuntimeException('the stream failed');
