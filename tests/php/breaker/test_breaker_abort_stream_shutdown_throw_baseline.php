<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// Records which worker serves the block after it; see
// test_breaker_abort_stream_shutdown_throw_neutral. Completing clears the run
// of failures, so that block starts from zero.

$test = new TestCase('breaker_abort_stream_shutdown_throw_baseline', 'breaker');

// For the three, which run on this worker after it; see
// test_breaker_abort_stream_shutdown_throw. Once here rather than in each of
// them, so the neutral check takes off exactly what was put on.
set_error_handler(null);

file_put_contents(
    '/tmp/oxphp-breaker-stream-shutdown-throw-baseline',
    (string) OxPHP\Server\Worker::current()->startTime()
);
$test->assertTrue('recorded', true);

$test->done();
