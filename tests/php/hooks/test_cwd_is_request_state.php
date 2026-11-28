<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// The working directory a request moves to with chdir() is that request's, as it
// is under PHP-FPM, where every request starts in its script's directory.
//
// PHP keeps the working directory per thread and puts it back when the request
// shuts down. A worker runs request shutdown once in its life, so without a
// reset of its own one request's chdir() is where every later request on that
// worker resolves its relative paths from — and, with requests multiplexed on
// one worker, where the requests it runs while that one is paused do too.
//
// All on one worker and one async worker (PHP_WORKERS=1, ASYNC_WORKERS=1 here).
// The base is the directory of the worker entry script: the directory PHP runs a
// script from, which the bootstrap leaves as it is.
//
//   seed / expect — a request moves to /tmp; the next ones start at the base.
//   park / after_park — a request moves away and parks; the request the worker
//            serves meanwhile starts at the base, moves elsewhere and parks too;
//            each finds its own directory on waking; the next request starts at
//            the base.
//   vanish — a request whose directory is removed while it is parked wakes
//            in the server's directory, not in the one the request that removed
//            it moved to.
//   include_seed / include_expect — the same through include under OPcache,
//            which keeps the directory relative includes are cached under apart
//            from PHP's: the next request must get the base's file, not the one
//            the previous request's directory holds.
//   task / task_park — the same for oxphp_async() tasks on one async worker:
//            a task starts in the server's directory, whatever the task before
//            it moved to, and two tasks paused on that worker keep their own.

$t = new TestCase('cwd_is_request_state', 'hooks');

$mode = $_GET['mode'] ?? '';
$t->meta('mode', $mode);

$entry = (string) getenv('ENTRY_FILE');
$t->assertMatch('ENTRY_FILE names the worker entry script', $entry, '#^/.+\.php$#');
$base = dirname($entry);
$sub = __DIR__ . '/cwd_sub';

/** Sends a request for the inner fixture and returns the open socket. */
$sendInner = static function (string $query) use ($t) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue('inner self-request socket connected', $sock !== false);
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/hooks/fixture_inner_cwd.php?{$query} HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    return $sock;
};

/** Reads the inner fixture's report off its socket. */
$readInner = static function ($sock) use ($t): array {
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    $t->assertContains('inner request answered', $resp, 'INNER-OK ');
    $json = substr($resp, (int) strpos($resp, 'INNER-OK ') + strlen('INNER-OK '));
    $report = json_decode(trim($json), true);
    $t->assertType('inner request report decodes', $report, 'array');
    return is_array($report) ? $report : [];
};

if ($mode === 'seed') {
    $t->assertTrue('chdir(/tmp) succeeds', chdir('/tmp'));
    $t->assertSame('the request is in /tmp', getcwd(), '/tmp');
    $t->done();
}

if ($mode === 'park') {
    $t->assertTrue('chdir(/tmp) succeeds', chdir('/tmp'));

    // The inner request is served while this one is parked: it starts, moves to
    // /usr and parks for longer than this request's first sleep, so this
    // request wakes while the inner one is still away in /usr.
    $sock = $sendInner('to=/usr&sleep=1.5');
    oxphp_sleep(0.5);
    $t->assertSame('the parked request wakes in its own directory, while another is parked in /usr', getcwd(), '/tmp');

    // Long enough for the inner request to wake and end.
    oxphp_sleep(1.5);
    $inner = $readInner($sock);

    $t->assertSame('the inner request started at the base, while this one was parked in /tmp', $inner['start'] ?? null, $base);
    $t->assertSame('the inner request moved to /usr', $inner['moved'] ?? null, '/usr');
    $t->assertSame('the inner request woke in its own directory, after this one ran in /tmp', $inner['woke'] ?? null, '/usr');
    $t->assertSame('this request is still in its own directory after the inner one ended', getcwd(), '/tmp');
    $t->done();
}

if ($mode === 'vanish') {
    // The directory this request parks in is removed by the request the worker
    // serves meanwhile, which then moves to /usr and ends. There is nothing left
    // to take this request back to on waking, and it must not be left in /usr.
    $server = (string) readlink('/proc/self/cwd');
    $gone = sys_get_temp_dir() . '/oxphp-cwd-gone-' . bin2hex(random_bytes(6));
    $t->assertTrue('the directory to park in is created', mkdir($gone));
    $t->assertTrue('chdir into it succeeds', chdir($gone));

    $sock = $sendInner('to=/usr&sleep=0&rmdir=' . rawurlencode($gone));
    oxphp_sleep(1.0);
    $inner = $readInner($sock);

    $t->assertTrue('the inner request removed this request\'s directory', $inner['removed'] ?? false);
    $t->assertSame('the inner request moved to /usr', $inner['moved'] ?? null, '/usr');
    $t->assertSame('a request whose directory is gone wakes in the server\'s directory', getcwd(), $server);
    $t->done();
}

if ($mode === 'include_seed' || $mode === 'include_expect') {
    // Without OPcache the include below proves nothing about the directory
    // OPcache caches relative includes under.
    $status = function_exists('opcache_get_status') ? opcache_get_status(false) : false;
    $t->assertTrue('OPcache is enabled for this request', is_array($status) && ($status['opcache_enabled'] ?? false) === true);
}

if ($mode === 'include_seed') {
    $t->assertTrue('chdir into the directory with the other helper succeeds', chdir($sub));
    $t->assertSame('a relative include finds the helper of the directory it is in', include 'cwd_helper.php', 'sub');
    $t->done();
}

if ($mode === 'include_expect') {
    $t->assertSame('the request starts at the base', getcwd(), $base);
    $t->assertSame('a relative include finds the base\'s helper, not the one the last request\'s directory holds', include 'cwd_helper.php', 'base');
    $t->done();
}

if ($mode === 'task') {
    // The async worker's base is the server's directory: a task is not started in
    // the directory of the request that started it.
    $server = (string) readlink('/proc/self/cwd');
    $first = oxphp_async_await(oxphp_async(static fn (): string|false => getcwd()), 10.0);
    $moved = oxphp_async_await(oxphp_async(static function (): string|false {
        chdir('/usr');
        return getcwd();
    }), 10.0);
    $after = oxphp_async_await(oxphp_async(static fn (): string|false => getcwd()), 10.0);

    $t->assertSame('a task starts in the server\'s directory', $first, $server);
    $t->assertSame('a task moves to /usr', $moved, '/usr');
    $t->assertSame('the next task on that async worker starts in the server\'s directory', $after, $server);
    $t->assertSame('the request that ran them stays in its own', getcwd(), $base);
    $t->done();
}

if ($mode === 'task_park') {
    $server = (string) readlink('/proc/self/cwd');
    // The first task moves to /usr and parks; the second starts while it is
    // parked, moves to /tmp and parks for less, so it wakes and ends while the
    // first is still away; the first then wakes.
    $away = oxphp_async(static function (): string|false {
        chdir('/usr');
        oxphp_sleep(0.6);
        return getcwd();
    });
    $alongside = oxphp_async(static function (): array {
        $start = getcwd();
        chdir('/tmp');
        oxphp_sleep(0.1);
        return ['start' => $start, 'woke' => getcwd()];
    });
    $results = oxphp_async_await_all([$away, $alongside], 10.0);
    $awayCwd = $results[$away] ?? null;
    $alongsideCwd = $results[$alongside] ?? null;
    $after = oxphp_async_await(oxphp_async(static fn (): string|false => getcwd()), 10.0);

    $t->assertSame('a task started while another is parked in /usr starts in the server\'s directory', $alongsideCwd['start'] ?? null, $server);
    $t->assertSame('it wakes in its own directory', $alongsideCwd['woke'] ?? null, '/tmp');
    $t->assertSame('the parked task wakes in its own directory, after the other ran in /tmp', $awayCwd, '/usr');
    $t->assertSame('the next task starts in the server\'s directory', $after, $server);
    $t->done();
}

// ?mode=expect, ?mode=after_park — a request after one that moved away.
$t->assertSame('the request starts at the base', getcwd(), $base);
$t->assertTrue('a relative path resolves from the base', file_exists(basename($entry)));
$t->done();
