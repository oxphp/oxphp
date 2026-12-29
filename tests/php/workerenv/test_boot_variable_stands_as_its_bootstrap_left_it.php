<?php

declare(strict_types=1);

// A bootstrap can set a variable twice, or take out one it set: a loader that reads `.env`
// and then `.env.local` does. A worker that got through its own bootstrap in between relies
// on that variable as well, and on what became of it: once the first worker is gone, the
// value in between must not come back.
//
// The worker that set these exited ahead of this one.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/lib.php';

$t = new TestCase('boot_variable_stands_as_its_bootstrap_left_it', 'workerenv');

$seen = @file_get_contents(sys_get_temp_dir() . '/oxphp-worker-env/drafts-seen');
$t->assertSame('premise: the other worker served while both were drafts', $seen, '["draft","draft"]');

$boots = worker_env_boots(3);
$t->assertSame('the one set twice stands as it was set last', $boots[2]['revised'] ?? null, 'final');
$t->assertSame('the one taken out stays out', $boots[2]['dropped'] ?? null, false);
$t->assertSame('a request reads the first', getenv('OX_WORKER_ENV_REVISED'), 'final');
$t->assertSame('and not the second', getenv('OX_WORKER_ENV_DROPPED'), false);
$t->assertSame('a child process gets the first', worker_env_child_sees('OX_WORKER_ENV_REVISED'), 'final');
$t->assertSame('and not the second', worker_env_child_sees('OX_WORKER_ENV_DROPPED'), null);

$t->done();
