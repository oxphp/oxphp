<?php

declare(strict_types=1);
declare(ticks=1);

// Inner self-request for
// fibers/test_tick_fatal_php_caught_between_requests_leaves_fibers_to_start.
//
// Dispatches a task and leaves it running with an object it has captured by
// reference. The worker cancels the task as this request ends and releases its
// closure once it has stopped, after the response has gone out. The object's
// destructor then destroys a session whose close() runs a declare(ticks) function
// that fatals, and PHP catches that fatal itself.

require_once __DIR__ . '/tick_probe.php';

// Anonymous: a named class declared here would be declared again by the next
// request on this worker to include this file.
$handler = new class () implements SessionHandlerInterface {
    public function open(string $path, string $name): bool
    {
        return true;
    }

    public function close(): bool
    {
        register_tick_function([OxphpTickProbe::class, 'tick']);
        OxphpTickProbe::$armed = true;

        return true;
    }

    public function read(string $id): string
    {
        return '';
    }

    public function write(string $id, string $data): bool
    {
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
};

// A file tells that the task runs: it does on another thread, which has static
// properties of its own.
$running = sys_get_temp_dir() . '/oxphp-tick-fatal-' . bin2hex(random_bytes(6));
$box = null;
oxphp_async(static function () use (&$box, $running): int {
    file_put_contents($running, '1');
    usleep(300_000);

    return 1;
});
for ($i = 0; $i < 100 && !is_file($running); $i++) {
    usleep(10_000);
    clearstatcache();
}
@unlink($running);
// Assigned after the dispatch, which checks only what the closure captured then;
// the closure is now the only holder.
$box = new class ($handler) {
    public function __construct(private SessionHandlerInterface $handler)
    {
    }

    public function __destruct()
    {
        session_set_save_handler($this->handler, false);
        session_start();
        session_destroy();
        OxphpDestructProbe::mark('destroy_returned');
    }
};
unset($box);

echo 'dispatched';
