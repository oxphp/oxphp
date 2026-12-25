<?php

declare(strict_types=1);

// Inner self-request for
// fibers/test_parked_request_takes_its_superglobals_off_the_thread.
//
// Dispatches a task and leaves it running with an object it has captured by
// reference. The worker cancels the task as this request ends and releases its
// closure once it has stopped: between two slices of the outer request, which is
// parked then. The object's destructor writes down what superglobals it finds
// into <temp dir>/<file>, for ?file=<file>.

$file = sys_get_temp_dir() . '/' . basename((string) ($_GET['file'] ?? ''));

// A file tells that the task runs: it does on another thread, which has static
// properties of its own.
$running = sys_get_temp_dir() . '/oxphp-parked-globals-' . bin2hex(random_bytes(6));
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
$box = new class ($file) {
    public function __construct(private string $file)
    {
    }

    public function __destruct()
    {
        file_put_contents($this->file, json_encode([
            'get' => array_keys($_GET ?? []),
            'cookie' => array_keys($_COOKIE ?? []),
            'query' => $_SERVER['QUERY_STRING'] ?? null,
        ]));
    }
};
unset($box);

echo 'dispatched';
