<?php

declare(strict_types=1);

// The worker's handler includes this file, so the variables here are the handler's too.

require_once __DIR__ . '/thread_cell_probe.php';

if (isset($_GET['collect'])) {
    gc_collect_cycles();
    echo 'collected';

    return;
}

$me = \Fiber::getCurrent();
$touched = [$me];
unset($touched);
echo thread_cell_read(thread_cell_send('/tests/fibers/fixture_request_waits_in_an_include.php?collect=1'))['body'];
echo isset($me) ? ', answered' : ', lost its variables';
