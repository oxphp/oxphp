<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/clock.php';

// Caching a script put its next check revalidate_freq seconds past the clock of
// the worker that cached it. That clock has not moved since the worker started,
// so the check is still to come, and the worker runs the version it cached.

$test = new TestCase('edit_missed', 'opcachetimeworker');

$test->assertTrue('the worker that made the edit serves this request', opcache_clock_same_worker());
$test->assertSame('the worker runs the version it cached', include opcache_clock_file('edited'), 'v1');

OxPHP\Server\Worker::current()->scheduleExit();

$test->done();
