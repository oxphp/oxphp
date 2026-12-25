<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A request that runs to its end, ahead of a block that counts from zero: it
// clears whatever run the lines above it left.

$test = new TestCase('breaker_serving', 'breaker');

$test->assertTrue('worker mode is active', oxphp_is_worker());

$test->done();
