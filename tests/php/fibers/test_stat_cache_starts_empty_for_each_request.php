<?php

declare(strict_types=1);

// PHP's stat cache holds the last path stat() and lstat() looked up, with what
// they returned. The engine empties it as a request ends, so filesize(),
// filemtime() and is_file() in the next request look at the file again. A
// worker that left it standing would answer the next request with what the file
// was when an earlier request looked.
//
// ?action=trigger leaves lstat()'s entry holding a size the file no longer has,
// and ?action=check, the request after it, starts with nothing in flight on the
// worker and reads the size before anything it does could empty the cache.
// Without an action, a leaver does the same and keeps the worker busy, and a
// request queued behind it starts as the leaver ends.

$probe = sys_get_temp_dir() . '/oxphp-stat-cache-probe';
$action = (string) ($_GET['action'] ?? '');

if ($action === 'check') {
    // First, ahead of the require below: opening a file empties the cache.
    $size = lstat($probe)['size'] ?? null;

    require_once __DIR__ . '/../test_helper.php';
    $t = new TestCase('stat_cache_starts_empty_for_each_request_check', 'fibers');
    $t->assertSame('lstat() sees the size the file has now', $size, 500);
    if (file_exists($probe)) {
        unlink($probe);
    }
    $t->done();
}

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

if ($action === 'trigger') {
    $h = fopen($probe, 'c+');
    ftruncate($h, 100);
    $cached = lstat($probe)['size'];
    ftruncate($h, 500);
    fclose($h);

    $t = new TestCase('stat_cache_starts_empty_for_each_request_trigger', 'fibers');
    $t->assertSame('lstat() cached the first size', $cached, 100);
    $t->assertSame('and this request keeps reading it after the file grew', lstat($probe)['size'], 100);
    $t->done();
}

$fixture = '/tests/fibers/fixture_stat_cache.php';
$body = static fn (array $response): array => json_decode($response['body'], true) ?? [];

$sharedState['cell_busy_done'] = false;
$sharedState['cell_reader_resumed'] = false;
$queuedPromise = thread_cell_send_later("$fixture?read=1", 0.15);
$leaver = $body(thread_cell_read(thread_cell_send("$fixture?leave=1&busy=500")));
$sharedState['cell_reader_resumed'] = true;
$queued = $body(oxphp_async_await($queuedPromise, 10.0));
if (file_exists($probe)) {
    unlink($probe);
}

$t = new TestCase('stat_cache_starts_empty_for_each_request', 'fibers');
$t->meta('leaver', $leaver);
$t->meta('queued', $queued);

$t->assertSame('the leaver left lstat() holding the old size', $leaver, ['cached' => 100, 'stale' => 100]);
$t->assertSame(
    'the request queued behind it started as it ended',
    $queued['premise'] ?? null,
    ['busy_done' => true, 'reader_resumed' => false]
);
$t->assertSame('and sees the size the file has now', $queued['size'] ?? null, 500);

$t->done();
