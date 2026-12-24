<?php
// Worker-mode fixture for tests/stall_after_recycle.sh: a worker that recycles
// every fifth request, with each phase in which it takes no requests sized by
// the environment.
//   STALL_BOOT_S      bootstrap before every serve loop (default 0)
//   STALL_TEARDOWN_S  code run after the serve loop ends (default 0)
//   STALL_HANG_S      bootstrap of every replacement, the first worker's not
//                     included (default 0)
$hang = (int) (getenv('STALL_HANG_S') ?: 0);
if ($hang > 0 && file_exists('/tmp/stall-booted')) {
    set_time_limit(0);
    sleep($hang);
}
touch('/tmp/stall-booted');
sleep((int) (getenv('STALL_BOOT_S') ?: 0));
oxphp_worker(function () {
    $worker = \OxPHP\Server\Worker::current();
    if ($worker->requestCount() % 5 === 0) {
        $worker->scheduleExit();
    }
    header('Content-Type: text/plain');
    echo "ok\n";
});
sleep((int) (getenv('STALL_TEARDOWN_S') ?: 0));
