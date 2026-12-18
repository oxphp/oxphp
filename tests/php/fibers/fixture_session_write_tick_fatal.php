<?php

declare(strict_types=1);
declare(ticks=1);

// Inner request for
// fibers/test_session_release_after_a_tick_fatal_may_start_a_fiber.
//
// A save handler whose write() runs a declare(ticks) function that fatals. The
// engine blocks fiber switching around such a function and lifts the block as it
// returns. The worker goes on releasing the session after it: the handler is
// still marked as running, so the close that follows is refused with a warning,
// and the warning is handed to the error handler installed below, which starts a
// Fiber.

require_once __DIR__ . '/recovery_probe.php';
require_once __DIR__ . '/tick_probe.php';

// Left installed: the outer request takes it off.
set_error_handler(static function (int $errno, string $message): bool {
    if (str_contains($message, 'recursive manner')) {
        OxphpRecoveryProbe::$warned = true;
        try {
            (new \Fiber(static fn () => OxphpDestructProbe::mark('fiber_ran')))->start();
        } catch (\FiberError $e) {
            OxphpRecoveryProbe::$stage = $e->getMessage();
        }
    }

    return true;
});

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
        register_tick_function([OxphpTickProbe::class, 'tick']);
        OxphpTickProbe::$armed = true;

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

ini_set('session.use_cookies', '0');
session_id('oxphpsessionwritetickfatal');
session_start();
$_SESSION['who'] = 'tick-fatal';

echo 'left open';
