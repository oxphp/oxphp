<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/clock.php';

// OPcache does not cache a script modified less than file_update_protection
// seconds before its clock. The worker's clock stands at the moment it started,
// before the scripts were written, so the worker does not cache them although
// they were written more than file_update_protection seconds before this request.

$test = new TestCase('new_script_uncached', 'opcachetimeworker');

$test->assertTrue('the worker that wrote the scripts serves this request', opcache_clock_same_worker());

$fresh = opcache_clock_file('fresh');
$test->assertSame('the script runs', include $fresh, 'fresh');
$test->assertSame('and runs again', include $fresh, 'fresh');
$test->assertFalse('the worker has not cached it', opcache_is_script_cached($fresh));

// A script written at the same moment, compiled with the protection off.
ini_set('opcache.file_update_protection', '0');
$control = opcache_clock_file('fresh_control');
$test->assertSame('the control runs', include $control, 'control');
$test->assertTrue('without the protection the worker caches it', opcache_is_script_cached($control));

OxPHP\Server\Worker::current()->scheduleExit();

$test->done();
