<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$case = $_GET['case'] ?? '';
$t = new TestCase("shared_mysqli_release_while_another_fiber_uses_it:{$case}", 'hooksdb');

// mysqli::close() and a connect on a live object both let go of the connection
// the object has, and free what a call of another fiber still inside one on it
// would go back to. Past the bound for the holder they go ahead only where that
// cannot happen. Otherwise they are refused and leave the connection as it was:
//
// - a persistent ("p:") connection is kept for the next request rather than
//   closed, so while another fiber holds it, at any point of its use;
// - any other one while another fiber is inside a call on it and waiting on
//   something other than the connection, such as the error handler of that call.
//
// handler-own-txn closes from inside a transaction of this request's own, which it
// began once the bound for the holder had passed: its calls then go ahead without
// waiting, and the close is refused all the same. handler-tls closes while the
// holder is in the error handler OpenSSL raised into from the middle of the TLS
// handshake of its real_connect(), with the handshake still under way on the
// connection's stream.
//
// A fiber parked reading the connection is the one case closing does end, with a
// 500 (test_shared_mysqli_close_under_parked_reader). It is checked here through
// mysqli_init(), whose connection mysqlnd builds as persistent whatever the host
// says, so that only a "p:" host counts as one.
//
// One case per run: each waits out the bound and then for the holder, and two
// would pass the runner's limit on a request.
[$via, $park, $call, $refused] = match ($case) {
    'p-query' => ['ctor-p', 'query', 'close', 'persistent'],
    'p-idle' => ['ctor-p', 'idle', 'close', 'persistent'],
    'init-p-query' => ['init-p', 'query', 'close', 'persistent'],
    'init-query' => ['init', 'query', 'close', null],
    'handler' => ['ctor', 'handler', 'close', 'in the middle of a call'],
    'handler-connect' => ['ctor', 'handler', 'real_connect', 'in the middle of a call'],
    'handler-own-txn' => ['ctor', 'handler', 'close', 'in the middle of a call'],
    'handler-tls' => ['init', 'tls', 'close', 'in the middle of a call'],
    default => [null, null, null, null],
};
$ownTxn = $case === 'handler-own-txn';
if ($via === null) {
    $t->assertTrue("unknown case '{$case}'", false);
    $t->done();
}

// The bound is two seconds in this image (default_socket_timeout) and the holder
// stays four; the request limit is pinned apart from both.
set_time_limit(30);

$host = getenv('DB_MYSQL_HOST') ?: 'hooksdb-mysql';
$user = getenv('DB_USER') ?: 'appuser';
$pass = getenv('DB_PASS') ?: 'apppass';
$name = getenv('DB_NAME') ?: 'appdb';

unset($sharedState['mysqli_use'], $sharedState['mysqli_use_parked']);
$task = oxphp_async(function () use ($via, $park): string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return "connect failed: {$errstr} ({$errno})";
    }
    stream_set_timeout($sock, 15);
    fwrite($sock, "GET /tests/hooksdb/fixture_shared_mysqli_use.php?via={$via}&park={$park} HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    $body = (string) stream_get_contents($sock);
    fclose($sock);

    return $body;
});

$deadline = microtime(true) + 3.0;
while (!($sharedState['mysqli_use_parked'] ?? false) && microtime(true) < $deadline) {
    oxphp_usleep(20_000);
}
$parked = isset($sharedState['mysqli_use']) && ($sharedState['mysqli_use_parked'] ?? false);
$t->assertTrue("the holder is where ?park={$park} puts it", $parked);
if (!$parked) {
    oxphp_async_await($task);
    $t->done();
}
$m = $sharedState['mysqli_use'];

$started = microtime(true);
$threw = '';
try {
    if ($ownTxn) {
        $m->begin_transaction();
    }
    $call === 'close' ? $m->close() : $m->real_connect($host, $user, $pass, $name);
} catch (\Throwable $e) {
    $threw = get_class($e) . ': ' . str_replace("\n", ' ', $e->getMessage());
}
$took = microtime(true) - $started;
if ($ownTxn) {
    // Ended before the holder's next call, which would otherwise wait for it.
    try {
        $m->rollback();
    } catch (\Throwable) {
        // Closed after all: the assertions below say so.
    }
}
$body = oxphp_async_await($task);

$t->assertGreaterThan("{$call}() waited out the bound for the holder", $took, 1.5);
$t->assertLessThan('and no longer', $took, 3.5);

if ($refused !== null) {
    $t->assertContains("{$call}() was refused", $threw, 'mysqli_sql_exception: oxphp: ');
    $t->assertContains('for the reason this case is about', $threw, $refused);
    $t->assertMatch('the holder finished its request', $body, '#^HTTP/1\.[01] 200#');
    $t->assertContains(
        'with both of its calls answered on the connection left to it',
        $body,
        'mysqli-use-done: first=' . match ($park) {
            'query' => 'true',
            'idle' => 'idle',
            'handler' => 'false',
            'tls' => 'rejected',
        } . ' second=2'
    );
    // Nobody holds it now, so the same call goes ahead.
    try {
        $closed = $m->close();
    } catch (\Throwable $e) {
        $closed = get_class($e) . ': ' . $e->getMessage();
    }
    $t->assertSame('and closes once nobody else is using it', $closed, true);
} else {
    $t->assertSame("{$call}() went ahead", $threw, '');
    $t->assertMatch('and ended the holder parked reading the connection', $body, '#^HTTP/1\.[01] 500#');
}
unset($sharedState['mysqli_use'], $sharedState['mysqli_use_parked'], $m);

$t->done();
