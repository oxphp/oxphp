<?php

declare(strict_types=1);

// Inner request for
// fibers/test_session_release_throw_after_a_bailout_skips_another_requests_handler.
//
// A stream with a session, parked while its client leaves. Its session is
// written as the request ends, and the save handler's write is what finds the
// client gone, which ends the write with a bailout that leaves the write's frame
// behind. A later step of the session's release lets go of $_SESSION, which
// holds an object whose destructor throws.

require_once __DIR__ . '/write_cancel_probe.php';

if (!class_exists('OxphpWriteCancelSessionThrower', false)) {
    final class OxphpWriteCancelSessionThrower
    {
        public function __destruct()
        {
            OxphpWriteCancelProbe::$stageAtDestruct = OxphpWriteCancelProbe::$stage;
            throw new \RuntimeException('thrown by a destructor the session release ran');
        }
    }
}

// The close after the failed write is refused with a warning. Left installed:
// the outer request takes it off once it has read the probe.
set_error_handler(static fn (): bool => true);
OxphpWriteCancelProbe::$errorHandlerLeft = true;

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
        // Held by this frame alone, so it is freed only by the recovery that
        // gives back what the frame was left holding.
        $held = new \stdClass();
        OxphpWriteCancelProbe::$weak = \WeakReference::create($held);
        OxphpWriteCancelProbe::$stage = 'session-write';
        echo "data: nobody is left to read this session write\n\n";
        oxphp_stream_flush();
        OxphpWriteCancelProbe::$stage = 'session-written';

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

header('Content-Type: text/event-stream');
ini_set('session.use_cookies', '0');
session_id('oxphpwritecancelsession');
session_start();
$_SESSION['guard'] = new OxphpWriteCancelSessionThrower();

OxphpWriteCancelProbe::$stage = 'parked';
// Hooked: parks this request. The test takes the client away meanwhile.
sleep(2);
OxphpWriteCancelProbe::$stage = 'after-park';
