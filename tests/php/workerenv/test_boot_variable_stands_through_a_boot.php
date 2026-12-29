<?php

declare(strict_types=1);

// The line before this one had every worker that had booted exit while a new one was past
// its look at the environment and not yet serving. That worker relies on the variable as
// well: the next one to boot, while it still has not finished, finds it.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/lib.php';

$t = new TestCase('boot_variable_stands_through_a_boot', 'workerenv');

$boots = worker_env_boots(5);
$t->assertSame('premise: the slow bootstrap found the variable', $boots[3]['set'] ?? null, 'boot');
$t->assertSame('it stands after the workers before that one have gone', $boots[4]['set'] ?? null, 'boot');
$t->assertSame('the one taken out stays out', $boots[4]['unset'] ?? null, false);
$t->assertSame('a request reads it', getenv('OX_WORKER_ENV_SET'), 'boot');

$t->done();
