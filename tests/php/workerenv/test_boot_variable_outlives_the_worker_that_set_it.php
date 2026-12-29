<?php

declare(strict_types=1);

// A bootstrap that leaves a variable as it finds it relies on the worker that set it. The
// environment is the process's, so that worker's exit must not take the variable from the
// workers that booted while it stood: they would read nothing from getenv(), and so would
// the child processes they start.
//
// The line before this one had the worker that set the variables exit. What the bootstrap
// of its replacement found tells what the environment held in between.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/lib.php';

$t = new TestCase('boot_variable_outlives_the_worker_that_set_it', 'workerenv');

$boots = worker_env_boots(3);
$t->assertSame('premise: one bootstrap set the variable', $boots[0]['set'] ?? null, false);
$t->assertSame('premise: the other found it and left it', $boots[1]['set'] ?? null, 'boot');
$t->assertSame('premise: one found the container\'s and took it out', $boots[0]['unset'] ?? null, 'container');
$t->assertSame('premise: the other did not find it', $boots[1]['unset'] ?? null, false);

$t->assertSame('the variable stands once the worker that set it is gone', $boots[2]['set'] ?? null, 'boot');
$t->assertSame('and the one it took out stays out', $boots[2]['unset'] ?? null, false);
$t->assertSame('a request reads it', getenv('OX_WORKER_ENV_SET'), 'boot');
$t->assertSame('and so does a child process', worker_env_child_sees('OX_WORKER_ENV_SET'), 'boot');

$t->done();
