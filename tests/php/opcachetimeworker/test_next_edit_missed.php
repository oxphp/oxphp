<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/clock.php';

// The worker checked the script once, and caching the edit it found put the next
// check past its clock: the next edit is missed as the first was, until
// revalidate_freq is 0.

$test = new TestCase('next_edit_missed', 'opcachetimeworker');

$test->assertTrue('the worker that saw the first edit serves this request', opcache_clock_same_worker());

$file = opcache_clock_file('edited');
$test->assertSame('the next edit is missed', include $file, 'v2');

ini_set('opcache.revalidate_freq', '0');
$test->assertSame('with revalidate_freq at 0 the edit runs', include $file, 'v3');

$test->done();
