<?php

declare(strict_types=1);

// The line before this one overwrote the variable while a worker booted, and that boot
// found the request's value. It was the request's all the same and ended with it: what
// stands is what the first bootstrap set.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/lib.php';

$t = new TestCase('request_variable_ends_past_a_boot', 'workerenv');

$boots = worker_env_boots(7);
$t->assertSame('premise: a bootstrap found the request\'s value', $boots[5]['set'] ?? null, 'request');
$t->assertSame('the next one found the first bootstrap\'s', $boots[6]['set'] ?? null, 'boot');
$t->assertSame('and so does a request', getenv('OX_WORKER_ENV_SET'), 'boot');

$t->done();
