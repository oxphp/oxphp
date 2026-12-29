<?php

declare(strict_types=1);

// What a worker sets with putenv() past its loop is no part of its bootstrap, and ends as
// the worker does, for one that booted while it stood as well.
//
// The lines before this one had a worker set the variable on its way out, and the other
// replaced meanwhile.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/lib.php';

$t = new TestCase('variable_set_past_the_loop_ends_with_its_worker', 'workerenv');

$boots = worker_env_boots(9);
$t->assertSame('premise: a worker booted while the variable stood', $boots[7]['late'] ?? null, 'late');
$t->assertSame('the next one does not find it', $boots[8]['late'] ?? null, false);
$t->assertSame('nor does a request', getenv('OX_WORKER_ENV_LATE'), false);

$t->done();
