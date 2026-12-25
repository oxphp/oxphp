<?php

declare(strict_types=1);

// A request that leaves an output buffer open, whose callback fatals when the
// worker ends that buffer after the request has returned.
//
// The worker ends the buffers a request left open, the way PHP's own request
// shutdown does, and that runs the callback: user code, and a fatal there is the
// request coming apart as one in the handler is. Three in a row retire the
// worker; the probe after them reads that.
//
// The fatal is a redeclaration reached through require — see
// breaker_redeclare.php for why.

ob_start(static function (string $buffer, int $phase): string {
    if ($phase & PHP_OUTPUT_HANDLER_FINAL) {
        require __DIR__ . '/breaker_redeclare.php';
        require __DIR__ . '/breaker_redeclare.php';
    }

    return $buffer;
});

echo "the handler itself ends without incident\n";
