<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_mysqli_close_refused_while_a_call_waits_on_another_stream', 'hooksdb');

// A fiber inside a call on a mysqli connection that waits on another stream —
// here in a write to a raw socket, from the error handler the call raised — is
// not one the close of the connection's own stream would end. So a close of the
// connection is refused while it waits there, as for any other wait inside the
// call (test_shared_mysqli_release_while_another_fiber_uses_it), rather than taken
// for the wait of a write on the connection itself.
//
// The close is made from a userland fiber, where the wait for the holder gives up
// at once: the write gives up waiting at the same bound a close made here would
// wait out, and would be over by then.
set_time_limit(30);

$host = getenv('DB_MYSQL_HOST') ?: 'hooksdb-mysql';
$user = getenv('DB_USER') ?: 'appuser';
$pass = getenv('DB_PASS') ?: 'apppass';
$name = getenv('DB_NAME') ?: 'appdb';
$key = bin2hex(random_bytes(6));

$fetch = static function (string $path): string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return "connect failed: {$errstr} ({$errno})";
    }
    stream_set_timeout($sock, 15);
    fwrite($sock, "GET /tests/hooksdb/{$path} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    $body = (string) stream_get_contents($sock);
    fclose($sock);

    return $body;
};
$waitFor = static function (string $flag) use (&$sharedState): bool {
    $deadline = microtime(true) + 3.0;
    while (!isset($sharedState[$flag]) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }

    return isset($sharedState[$flag]);
};

unset($sharedState['mysqli_use'], $sharedState['mysqli_use_parked'], $sharedState['mysqli_use_written']);
$reader = oxphp_async($fetch, "fixture_raw_socket_write_hold.php?hold=4&key={$key}");
$t->assertTrue('a request is parked reading the raw socket', $waitFor("rawwrite_parked_{$key}"));
$holder = oxphp_async($fetch, "fixture_shared_mysqli_use.php?via=ctor&park=write&key={$key}");
$t->assertTrue('the holder is in the error handler of its query', $waitFor('mysqli_use_parked'));
// The flag is set just before the write; this gives the write time to start
// waiting, well inside the bound it gives up at.
oxphp_usleep(200_000);

$waiting = isset($sharedState['mysqli_use']) && !isset($sharedState['mysqli_use_written'])
    && !isset($sharedState["rawwrite_done_{$key}"]);
$t->assertTrue('and its write is waiting for the reader', $waiting);
if ($waiting) {
    $m = $sharedState['mysqli_use'];
    $threw = '';
    $fiber = new Fiber(static function () use ($m, &$threw): void {
        try {
            $m->close();
        } catch (\Throwable $e) {
            $threw = get_class($e) . ': ' . str_replace("\n", ' ', $e->getMessage());
        }
    });
    $fiber->start();
    $t->assertContains('close() was refused', $threw, 'mysqli_sql_exception: oxphp: ');
    $t->assertContains('for a call in the middle of it', $threw, 'in the middle of a call');

    $t->assertContains(
        'the holder finished with both of its calls answered on the connection left to it',
        oxphp_async_await($holder),
        'mysqli-use-done: first=false second=2'
    );
    try {
        $closed = $m->close();
    } catch (\Throwable $e) {
        $closed = get_class($e) . ': ' . $e->getMessage();
    }
    $t->assertSame('and the connection closes once nobody else is using it', $closed, true);
    unset($m);
} else {
    oxphp_async_await($holder);
}
oxphp_async_await($reader);
unset(
    $sharedState['mysqli_use'],
    $sharedState['mysqli_use_parked'],
    $sharedState['mysqli_use_written'],
    $sharedState["rawwrite_sock_{$key}"],
    $sharedState["rawwrite_parked_{$key}"],
    $sharedState["rawwrite_done_{$key}"]
);

$t->done();
