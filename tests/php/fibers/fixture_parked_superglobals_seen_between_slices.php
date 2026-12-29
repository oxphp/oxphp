<?php

declare(strict_types=1);

// Inner self-request for
// fibers/test_parked_request_takes_its_superglobals_off_the_thread, and a request of its
// own ahead of fibers/test_parked_request_takes_its_filter_input_along,
// fibers/test_request_autoglobal_built_between_slices and
// fibers/test_session_a_dropped_exception_opens_is_closed.
//
// Dispatches a task and leaves it running with an object it has captured by
// reference. The worker cancels the task as this request ends and releases its
// closure once it has stopped: between two slices of the outer request, which is
// parked then. The object's destructor writes down what superglobals it finds
// into <temp dir>/<file>, for ?file=<file>, what filter_input() answers there, and how many
// characters mbstring counts as illegal; with ?include=<file> it includes that file of this
// directory first, and with ?throw=<class> it throws a new object of that class last. With
// ?hold=<ms> the task goes on for that long after it is cancelled: nothing cuts
// time_nanosleep() short.

$file = sys_get_temp_dir() . '/' . basename((string) ($_GET['file'] ?? ''));

// A file tells that the task runs: it does on another thread, which has static
// properties of its own.
$hold = (int) ($_GET['hold'] ?? 0);
$running = sys_get_temp_dir() . '/oxphp-parked-globals-' . bin2hex(random_bytes(6));
$box = null;
oxphp_async(static function () use (&$box, $running, $hold): int {
    file_put_contents($running, '1');
    time_nanosleep(intdiv($hold, 1000), $hold % 1000 * 1_000_000);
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
$include = isset($_GET['include']) ? __DIR__ . '/' . basename((string) $_GET['include']) : null;
$box = new class ($file, $include, (string) ($_GET['throw'] ?? '')) {
    public function __construct(private string $file, private ?string $include, private string $throw)
    {
    }

    public function __destruct()
    {
        if ($this->include !== null) {
            require_once $this->include;
        }
        file_put_contents($this->file, json_encode([
            'get' => array_keys($_GET ?? []),
            'cookie' => array_keys($_COOKIE ?? []),
            'query' => $_SERVER['QUERY_STRING'] ?? null,
            'input' => [
                'get' => filter_input_array(INPUT_GET),
                'cookie' => filter_input_array(INPUT_COOKIE),
                'has' => filter_has_var(INPUT_GET, 'ox_parked'),
            ],
            'illegal' => mb_get_info('illegal_chars'),
        ]));
        if ($this->throw !== '') {
            throw new $this->throw();
        }
    }
};
unset($box);

echo 'dispatched';
