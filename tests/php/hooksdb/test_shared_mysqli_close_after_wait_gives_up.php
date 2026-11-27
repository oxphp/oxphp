<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_mysqli_close_after_wait_gives_up', 'hooksdb');

// After a call that went ahead once its wait for the holder gave up, OxPHP asks
// the connection whether that call left a transaction of the caller's own open.
// A mysqli object that close() has just closed cannot be asked anything without an
// Error, so close() must come back as mysqli answers it: true, and nothing raised.
//
// The bound is the startup default_socket_timeout, two seconds in this image, and
// the holder waits for up to fifteen, so the give-up branch is the one taken.
set_time_limit(30);
unset(
    $sharedState['shared_txn_conn'],
    $sharedState['shared_txn_parked'],
    $sharedState['shared_txn_released'],
    $sharedState['shared_txn_done'],
    $sharedState['shared_txn_reopen']
);

$task = oxphp_async(function (): array {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return ['body' => "connect failed: {$errstr} ({$errno})"];
    }
    stream_set_timeout($sock, 20);
    fwrite($sock, "GET /tests/hooksdb/fixture_shared_txn_hold.php?client=mysqli&txn=0 HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    $body = (string) stream_get_contents($sock);
    fclose($sock);

    return ['body' => $body];
});

$deadline = microtime(true) + 3.0;
while (!($sharedState['shared_txn_parked'] ?? false) && microtime(true) < $deadline) {
    oxphp_usleep(20_000);
}
$parked = $sharedState['shared_txn_parked'] ?? false;
$t->assertTrue('the holding request built its connection before this one woke', $parked);
if (!$parked) {
    $sharedState['shared_txn_done'] = true;
    oxphp_async_await($task);
    $t->done();
}
$conn = $sharedState['shared_txn_conn'];

$error = '';
$closed = null;
$started = microtime(true);
try {
    $closed = mysqli_close($conn);
} catch (\Throwable $e) {
    $error = get_class($e) . ': ' . $e->getMessage();
}
$waited = microtime(true) - $started;

$t->assertSame("close() raised nothing: {$error}", $error, '');
$t->assertSame('and returned what mysqli returns for a close', $closed, true);
$t->assertGreaterThan('after waiting for the holder first', $waited, 1.5);

// A call on the object once closed gets the one Error mysqli raises for that, and
// not that Error twice, chained: asking a closed object about its transaction
// raises it too. Run in a userland fiber, where the wait gives up at once.
$late = null;
$fiber = new Fiber(function () use ($conn, &$late): void {
    try {
        mysqli_query($conn, 'SELECT 1');
    } catch (\Throwable $e) {
        $late = $e;
    }
});
$fiber->start();
$t->assertSame(
    'a call on the closed object raises the Error mysqli raises',
    [$late === null ? null : get_class($late), $late?->getMessage()],
    [Error::class, 'mysqli object is already closed']
);
$t->assertSame('once', $late?->getPrevious() === null, true);

$sharedState['shared_txn_done'] = true;
oxphp_async_await($task);
unset($conn, $fiber, $sharedState['shared_txn_conn'], $sharedState['shared_txn_parked']);

$t->done();
