<?php

declare(strict_types=1);

// Overwrites the variable for the length of this request, has the other worker replaced
// meanwhile, and then has its own exit.

require_once __DIR__ . '/lib.php';

$before = count(worker_env_boots(0));
putenv('OX_WORKER_ENV_SET=request');
worker_env_retire_other();
echo worker_env_boots($before + 1)[$before]['set'] ?? 'no boot';

worker_env_retire_this();
