<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/breaker_probe.php';

// Three streams that lost their client, threw from a shutdown function and then
// wrote from a save handler leave the worker serving. See
// test_breaker_abort_stream_shutdown_throw.

$test = new TestCase('breaker_abort_stream_shutdown_throw_neutral', 'breaker');

// The empty error handler the baseline put on for the three.
restore_error_handler();

$test->assertTrue(
    'the session was written after the throw',
    is_file('/tmp/oxphp-breaker-stream-shutdown-throw')
);

$baseline = @file_get_contents('/tmp/oxphp-breaker-stream-shutdown-throw-baseline');
$test->assertSame(
    'still the worker that answered the probe before the three',
    (string) OxPHP\Server\Worker::current()->startTime(),
    $baseline === false ? null : $baseline
);

$test->done();
