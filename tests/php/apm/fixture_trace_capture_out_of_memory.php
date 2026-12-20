<?php

declare(strict_types=1);

// Inner request for apm/test_trace_capture_out_of_memory_ends_the_request.
//
// Runs out of memory while the server writes down the stack trace of an exception:
// ?by=span for the span of a traced function the exception leaves, ?by=call for
// oxphp_apm_error(). The trace of an exception thrown tens of thousands of calls
// deep takes more memory than the limit leaves.

header('Content-Type: text/plain');

if (!function_exists('oxphp_trace_capture_deep')) {
    function oxphp_trace_capture_deep(int $depth): \Throwable
    {
        return $depth === 0 ? new \RuntimeException('deep') : oxphp_trace_capture_deep($depth - 1);
    }

    #[\OxPHP\Apm\Trace('trace-capture-out-of-memory')]
    function oxphp_trace_capture_throws(\Throwable $e): never
    {
        throw $e;
    }
}

register_shutdown_function(static function (): void {
    echo "SHUTDOWN\n";
});

$e = oxphp_trace_capture_deep(60_000);
ini_set('memory_limit', (string) (memory_get_usage(true) + (2 << 20)));
echo "ARMED\n";

try {
    if (($_GET['by'] ?? '') === 'call') {
        oxphp_apm_error($e);
    } else {
        oxphp_trace_capture_throws($e);
    }
} catch (\RuntimeException) {
    echo "CAUGHT\n";
}
echo "RAN ON\n";
