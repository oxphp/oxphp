<?php

declare(strict_types=1);

// PHP opens a request's output the way php.ini says, at the start of every
// request: a buffer with the output_handler named there, or else a default
// buffer of output_buffering bytes, or else, under implicit_flush, unbuffered
// output that is flushed on every write. A worker starts PHP's request once, at
// boot, and must do the same for each request it serves.
//
// The expectation is read from the ini this profile runs under, so the same
// test holds the profiles that set each directive and one that sets none.
// This request reports what it started with itself; inner requests, sent while
// it waits, report the same from a request started next to one in flight.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/../fibers/thread_cell_probe.php';

$handler = (string) ini_get('output_handler');
$buffering = (bool) ini_get('output_buffering');
$implicit = (bool) ini_get('implicit_flush');

$expected = match (true) {
    $handler !== '' => ['level' => 1, 'name' => $handler],
    $buffering => ['level' => 1, 'name' => 'default output handler'],
    default => ['level' => 0, 'name' => null],
};
$expectFlushed = $handler === '' && !$buffering && $implicit;

$ownLevel = ob_get_level();
$own = ['level' => $ownLevel, 'name' => $ownLevel > 0 ? (ob_get_status()['name'] ?? null) : null];

$fixture = '/tests/worker/fixture_output_startup.php';

$state = thread_cell_read(thread_cell_send("$fixture?probe=state"));
$stateBody = $state['body'];
$inner = str_starts_with($stateBody, 'x') ? (json_decode(substr($stateBody, 1), true) ?? []) : [];

// Read the stream as it arrives: when 'A' came and when the response ended.
$sock = thread_cell_send("$fixture?probe=flush");
stream_set_blocking($sock, false);
$raw = '';
$aAt = null;
$deadline = microtime(true) + 8.0;
while (!feof($sock) && microtime(true) < $deadline) {
    $chunk = (string) fread($sock, 65536);
    if ($chunk === '') {
        oxphp_usleep(5_000);
        continue;
    }
    $raw .= $chunk;
    $split = strpos($raw, "\r\n\r\n");
    if ($aAt === null && $split !== false && str_contains(substr($raw, $split + 4), 'A')) {
        $aAt = microtime(true);
    }
}
$endAt = microtime(true);
fclose($sock);
$split = strpos($raw, "\r\n\r\n");
$flushBody = $split === false ? '' : substr($raw, $split + 4);
$aLead = $aAt === null ? null : round($endAt - $aAt, 3);

$t = new TestCase('output_startup_follows_the_ini', 'worker');
$t->meta('ini', ['output_handler' => $handler, 'output_buffering' => ini_get('output_buffering'), 'implicit_flush' => ini_get('implicit_flush')]);
$t->meta('own', $own);
$t->meta('inner', $inner);
$t->meta('state_headers', $state['headers']);
$t->meta('a_lead_seconds', $aLead);

$t->assertSame('this request started with the output php.ini names', $own, $expected);
$t->assertSame(
    'so did a request started next to it',
    array_key_exists('level', $inner) ? ['level' => $inner['level'], 'name' => $inner['name'] ?? null] : $inner,
    $expected
);
$t->assertSame(
    'which could set a header after its first byte only when buffered',
    stripos($state['headers'], "\r\nX-Output-Startup: after-echo") !== false,
    $expected['level'] > 0
);
$t->assertSame('the streamed request answered in full', $flushBody, 'AB');
$t->assertSame(
    "and 'A' left as it was written only under implicit flush",
    $aLead !== null && $aLead > 0.25,
    $expectFlushed
);

$t->done();
