<?php

declare(strict_types=1);

// Has the other worker replaced by one whose bootstrap takes two seconds more once it has
// looked at the environment, and then has its own worker exit, meanwhile: the last of
// those that had booted.

require_once __DIR__ . '/lib.php';

$before = count(worker_env_boots(0));
touch(sys_get_temp_dir() . '/oxphp-worker-env/slow');
worker_env_retire_other();
echo count(worker_env_boots($before + 1)) - $before, ' booting';

worker_env_retire_this();
