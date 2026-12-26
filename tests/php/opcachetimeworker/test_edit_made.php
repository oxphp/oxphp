<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/clock.php';

// Caches a script, edits it, and outlives revalidate_freq before answering, so
// that a clock read at the next request is past the check the script is due.
// test_edit_missed includes it there. Both versions are dated well in the past,
// so file_update_protection lets any worker cache either.

$test = new TestCase('edit_made', 'opcachetimeworker');

$file = opcache_clock_write('edited', 'v1', time() - 60);
$test->assertSame('the first version runs', include $file, 'v1');
$test->assertTrue('the worker cached it', opcache_is_script_cached($file));

opcache_clock_write('edited', 'v2', time() - 30);
usleep(2_200_000);
opcache_clock_mark();

$test->done();
