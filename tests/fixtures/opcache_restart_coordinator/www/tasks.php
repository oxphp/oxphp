<?php

declare(strict_types=1);

// One request of scenario G's load: tasks whose closure opcache.preload loaded,
// so that a pool thread always has some in flight. They park for different
// times, so that no moment finds them all ended.
$task = opcache_restart_coord_task();
$ids = [];
for ($i = 0; $i < 12; $i++) {
    $ids[] = oxphp_async($task, mt_rand(150, 450) / 1000);
}
oxphp_async_await_all($ids, 10.0);
error_log('MARK-LOAD');
echo "ok\n";
