<?php

declare(strict_types=1);

// Inner request that ends with its session open and an object in it whose
// destructor, run as the worker lets go of $_SESSION, opens another session and
// ends it with session_destroy(). The close() of that one runs a declare(ticks)
// function that fatals, and PHP catches that fatal itself. Marks
// "destroy_returned" past it. The request then lets go of the closure of a task
// that has not started, and an object that closure captured starts a Fiber: marks
// "late_fiber_ran".

require_once __DIR__ . '/tick_probe.php';
require_once __DIR__ . '/tick_probe_run.inc.php';

// Named, since PHP serializes no object of an anonymous class, and declared
// conditionally for the reason fixture_closure_fatal.php gives.
if (!class_exists('OxphpSessionObjectTickFatal', false)) {
    final class OxphpSessionObjectTickFatal
    {
        public function __construct(private SessionHandlerInterface $handler)
        {
        }

        public function __serialize(): array
        {
            return [];
        }

        public function __destruct()
        {
            $this->handler->fatal = true;
            session_start();
            session_destroy();
            OxphpDestructProbe::mark('destroy_returned');
        }
    }
}

// Anonymous: a named class declared here would be declared again by the next
// request on this worker to include this file.
$handler = new class () implements SessionHandlerInterface {
    public bool $fatal = false;

    public function open(string $path, string $name): bool
    {
        return true;
    }

    public function close(): bool
    {
        if ($this->fatal) {
            register_tick_function([OxphpTickProbe::class, 'tick']);
            OxphpTickProbe::$armed = true;
            oxphp_tick_probe_run();
        }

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

// The response is under way when the destructor runs, so no cookie can be sent.
ini_set('session.use_cookies', '0');
ini_set('session.cache_limiter', '');
session_set_save_handler($handler, false);
session_start();
$_SESSION['last'] = new OxphpSessionObjectTickFatal($handler);

// The profile has one thread for tasks, and the first keeps it: a sleep would
// park the task and let the second start.
$late = null;
oxphp_async(static function (): void {
    for ($until = microtime(true) + 0.5; microtime(true) < $until;) {
    }
});
oxphp_async(static function () use (&$late): void {
});
// Assigned after the dispatch, which checks only what the closure captured then.
$late = new class () {
    public function __destruct()
    {
        (new Fiber(static fn () => OxphpDestructProbe::mark('late_fiber_ran')))->start();
    }
};
unset($late);

echo 'left open';
