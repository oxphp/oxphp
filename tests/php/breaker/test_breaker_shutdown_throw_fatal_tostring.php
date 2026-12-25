<?php

declare(strict_types=1);

// An uncaught exception from a shutdown function, whose __toString() fatals as
// the worker reports it.
//
// The worker reports such an exception itself once the shutdown functions have
// run, and the report formats it with __toString(): user code, and a fatal there
// is the request coming apart, not the neutral throw it was reporting. Three in
// a row retire the worker; the probe after them reads that.
//
// The fatal is a redeclaration reached through require — see
// breaker_redeclare.php for why.

// Declared once per worker: a class outlives the request that declared it.
if (!class_exists('BreakerFatalToStringException', false)) {
final class BreakerFatalToStringException extends RuntimeException
{
    public function __toString(): string
    {
        require __DIR__ . '/breaker_redeclare.php';
        require __DIR__ . '/breaker_redeclare.php';

        return 'unreachable';
    }
}
}

register_shutdown_function(static function (): void {
    throw new BreakerFatalToStringException('breaker: thrown from a shutdown function');
});

echo "the handler itself ends without incident\n";
