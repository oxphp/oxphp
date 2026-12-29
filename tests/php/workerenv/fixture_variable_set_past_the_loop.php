<?php

declare(strict_types=1);

// Has its worker exit, and set a variable once it serves no more.

require_once __DIR__ . '/lib.php';

touch(sys_get_temp_dir() . '/oxphp-worker-env/late');
worker_env_retire_this();

echo 'retired';
