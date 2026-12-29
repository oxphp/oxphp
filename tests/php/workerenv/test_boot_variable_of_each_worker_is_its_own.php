<?php

declare(strict_types=1);

// Every bootstrap sets this variable to its own number, over that of the worker that booted
// before it. The line before this one had the worker that booted last exit, and what stands
// then is the number of the one that runs on.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/lib.php';

$t = new TestCase('boot_variable_of_each_worker_is_its_own', 'workerenv');

$boots = worker_env_boots(10);
$runsOn = $boots[8]['each'] ?? null;
$t->assertMatch('premise: the worker that exited had found the number of the other', (string) $runsOn, '/^[78]$/');
$t->assertSame('the next one finds that number again', $boots[9]['each'] ?? null, $runsOn);

$t->done();
