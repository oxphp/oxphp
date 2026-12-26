<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/clock.php';

// Writes two scripts after the worker started and outlives file_update_protection
// before answering, so that to a clock read at the next request both are old
// enough to cache. test_new_script_uncached reads them there.

$test = new TestCase('new_script_written', 'opcachetimeworker');

$test->assertTrue('OPcache caches scripts here', opcache_is_script_cached(__FILE__));

opcache_clock_write('fresh', 'fresh');
opcache_clock_write('fresh_control', 'control');
usleep(1_500_000);
opcache_clock_mark();

$test->done();
