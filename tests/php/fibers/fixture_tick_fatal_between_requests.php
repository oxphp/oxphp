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
//
//   ?in=serialize  has close() serialize an object whose
//                  Serializable::serialize() fatals instead.
//   ?then=number   has the destructor serialize an array that holds one object
//                  twice instead, and leave the result in <temp dir>/<file>, for
//                  ?file=<file>.

require_once __DIR__ . '/tick_probe.php';

// Not __serialize(): PHP numbers a serialize() made while that runs on its own.
// Named, since PHP serializes no object of an anonymous class, and declared
// conditionally for the reason fixture_closure_fatal.php gives. PHP deprecates an
// implementation without __serialize() as the class is declared.
if (!class_exists('OxphpSerializeFatal', false)) {
    set_error_handler(static fn (): bool => true, E_DEPRECATED);
    final class OxphpSerializeFatal implements Serializable
    {
        public function serialize(): string
        {
            oxphp_destruct_probe_fatal();

            return '';
        }

        public function unserialize(string $data): void
        {
        }
    }
    restore_error_handler();
}

// Anonymous: a named class declared here would be declared again by the next
// request on this worker to include this file.
$handler = new class ((string) ($_GET['in'] ?? 'tick')) implements SessionHandlerInterface {
    public function __construct(private readonly string $in)
    {
    }

    public function open(string $path, string $name): bool
    {
        return true;
    }

    public function close(): bool
    {
        if ($this->in === 'serialize') {
            serialize(new OxphpSerializeFatal());
        }
        OxphpTickProbe::$armed = true;
        register_tick_function([OxphpTickProbe::class, 'tick']);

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
$file = isset($_GET['then']) ? sys_get_temp_dir() . '/' . basename((string) $_GET['file']) : null;
$box = new class ($handler, $file) {
    public function __construct(private SessionHandlerInterface $handler, private ?string $file)
    {
    }

    public function __destruct()
    {
        if ($this->file !== null) {
            $twice = new stdClass();
            file_put_contents($this->file, serialize([$twice, $twice]));

            return;
        }
        session_set_save_handler($this->handler, false);
        session_start();
        session_destroy();
        OxphpDestructProbe::mark('destroy_returned');
    }
};
unset($box);

echo 'dispatched';
