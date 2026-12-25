<?php

// A worker entry only one worker at a time can boot, as one whose bootstrap
// takes the only connection a service allows: the others find the lock taken
// and end before their serve loop. The worker that booted serves until a
// request to /recycle schedules its exit, and the lock goes with its script.

$lock = fopen('/tmp/oxphp-never-served-contended.lock', 'c');
if (!flock($lock, LOCK_EX | LOCK_NB)) {
    return;
}

oxphp_worker(static function (): void {
    if ($_SERVER['REQUEST_URI'] === '/recycle') {
        OxPHP\Server\Worker::current()->scheduleExit();
    }
    echo "served\n";
});
