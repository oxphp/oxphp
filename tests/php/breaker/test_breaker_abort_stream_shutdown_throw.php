<?php

declare(strict_types=1);

// A stream whose client left, whose shutdown function then throws, and whose
// session is written after that by a save handler that writes output.
//
// The headers go out before the client leaves, so nothing notices it leaving
// until the next write. The shutdown function's throw is an uncaught exception:
// the engine reports it as a fatal error and unwinds nothing, an application
// outcome the breaker does not count. The save handler's write, which comes
// after it, finds the client gone, which ends a stream. That is the client
// leaving, not the handler failing, and the report of the exception before it
// must not make it read as one.
//
// Three of these leave the worker serving.

$marker = '/tmp/oxphp-breaker-stream-shutdown-throw';
// is_file first, and no @, for the reason the other abort fixtures give: an
// error handler installed by an earlier probe is still registered here.
if (is_file($marker)) {
    unlink($marker);
}

// That handler would throw on the warning the session's close is refused with
// after the failed write: the baseline ahead of the three covers it with an
// empty one, and the check after them takes that back off.

session_set_save_handler(new class implements SessionHandlerInterface {
    public function open(string $path, string $name): bool
    {
        return true;
    }

    public function close(): bool
    {
        return true;
    }

    public function read(string $id): string
    {
        return '';
    }

    public function write(string $id, string $data): bool
    {
        file_put_contents('/tmp/oxphp-breaker-stream-shutdown-throw', 'written');
        echo "data: nobody is left to read this\n\n";
        oxphp_stream_flush();

        return true;
    }

    public function destroy(string $id): bool
    {
        return true;
    }

    public function gc(int $max_lifetime): int
    {
        return 0;
    }

    // PHP 8.6 warns once for each of these a handler class lacks.
    public function create_sid(): string
    {
        return bin2hex(random_bytes(16));
    }

    public function validateId(string $id): bool
    {
        return true;
    }
}, false);

register_shutdown_function(static function (): void {
    throw new \RuntimeException('thrown by a shutdown function after the client left');
});

header('Content-Type: text/event-stream');
ini_set('session.use_cookies', '0');
session_id('oxphpbreakerstreamshutdownthrow');
session_start();
$_SESSION['n'] = 1;

echo ": open\n\n";
oxphp_stream_flush();

// Longer than the suite line's --max-time, so the client is gone by the end.
usleep(2_000_000);
