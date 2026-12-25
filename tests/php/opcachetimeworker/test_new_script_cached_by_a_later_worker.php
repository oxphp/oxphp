<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/clock.php';

// The worker that wrote fresh.php has exited. This one booted after the script
// was written and file_update_protection had passed, so to its clock the script
// is old enough to cache.

$test = new TestCase('new_script_cached_by_a_later_worker', 'opcachetimeworker');

$test->assertSame(
    'a worker booted after the script was written is serving',
    OxPHP\Server\Worker::current()->requestCount(),
    1,
);

$fresh = opcache_clock_file('fresh');
$test->assertSame('the script runs', include $fresh, 'fresh');
$test->assertTrue('this worker caches it', opcache_is_script_cached($fresh));

$test->done();
