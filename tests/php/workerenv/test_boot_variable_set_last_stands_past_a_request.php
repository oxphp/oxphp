<?php

declare(strict_types=1);

// Both bootstraps set this variable to their own number, and the first one sets it once
// more after the second has. That is the value in force, and what a request puts over it
// gives way to it again.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/lib.php';

$t = new TestCase('boot_variable_set_last_stands_past_a_request', 'workerenv');

// Served by the other worker, so both are past their bootstraps.
$seen = @file_get_contents('http://127.0.0.1:80/tests/workerenv/fixture_sets_a_variable.php');
$t->assertSame('premise: a request put its own value over it', $seen, 'request');
$t->assertSame('premise: the second bootstrap found it set', worker_env_boots(2)[1]['each'] ?? null, '1');

// The answer can be here before that request has ended.
for ($i = 0; $i < 200 && getenv('OX_WORKER_ENV_EACH') === 'request'; $i++) {
    usleep(10_000);
}
$t->assertSame('the number set last is back', getenv('OX_WORKER_ENV_EACH'), '1');

$t->done();
