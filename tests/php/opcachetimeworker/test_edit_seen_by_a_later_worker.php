<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/clock.php';

// This worker booted after the edit and after revalidate_freq had passed, so its
// clock is past the check the script was due: it checks the script and runs the
// edit. Caching the edit puts the next check past this worker's clock in turn.
// Edits the script again and outlives revalidate_freq before answering, for
// test_next_edit_missed.

$test = new TestCase('edit_seen_by_a_later_worker', 'opcachetimeworker');

$test->assertSame(
    'a worker booted after the edit is serving',
    OxPHP\Server\Worker::current()->requestCount(),
    1,
);
$test->assertSame('the edit runs', include opcache_clock_file('edited'), 'v2');

opcache_clock_write('edited', 'v3', time() - 15);
usleep(2_200_000);
opcache_clock_mark();

$test->done();
