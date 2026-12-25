<?php

declare(strict_types=1);

// Inner self-request for
// workeroutside/test_parked_slots_feed_no_request_superglobal_built_between_slices.
//
// Dispatches a task and leaves it running with an object it has captured by
// reference. The worker cancels the task as this request ends and releases its
// closure once it has stopped, between two slices of the outer request. The
// object's destructor then compiles a script of its own that reads $_REQUEST —
// the first script on the worker to name it, so naming it builds it, from the
// arrays the engine keeps for $_GET, $_POST and $_COOKIE. What it finds goes
// into <temp dir>/<file>, for ?file=<file>.
//
// Nothing this request compiles names $_REQUEST: the outer one's test looks for
// its own query there.

$file = sys_get_temp_dir() . '/' . basename((string) ($_GET['file'] ?? ''));

$running = sys_get_temp_dir() . '/oxphp-slots-running-' . bin2hex(random_bytes(6));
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
if (is_file($running)) {
    unlink($running);
}
$box = new class ($file) {
    public function __construct(private string $file)
    {
    }

    public function __destruct()
    {
        // Taken off again once read, so that no later request finds it built and
        // has $_REQUEST rebuilt from then on.
        $script = $this->file . '.php';
        file_put_contents($script, '<?php $k = isset($_REQUEST) ? array_keys($_REQUEST) : null;'
            . ' unset($_REQUEST); return $k;');
        $keys = include $script;
        unlink($script);
        file_put_contents($this->file, json_encode(['keys' => $keys]));
    }
};
unset($box);

echo 'dispatched';
