<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_mysqli_wait_gives_up_inside_holders_transaction', 'hooksdb');

// test_shared_pdo_wait_gives_up_inside_holders_transaction through mysqli, in its
// procedural form, the one WordPress uses. PDO asks its driver whether a
// transaction is open; mysqli has no such call, so what is read is the status the
// server sent with its last reply, and this is the test that reaches that read.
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
    fwrite($sock, "GET /tests/hooksdb/fixture_shared_txn_hold.php?client=mysqli HTTP/1.0\r\n"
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
$t->assertTrue('the holding request opened its transaction before this one woke', $parked);
if (!$parked) {
    $sharedState['shared_txn_done'] = true;
    oxphp_async_await($task);
    $t->done();
}
$conn = $sharedState['shared_txn_conn'];

$error = null;
$result = null;
$started = microtime(true);
try {
    $result = mysqli_query($conn, 'INSERT INTO ox_shared_txn VALUES (2)');
} catch (\Throwable $e) {
    $error = $e;
}
$waited = microtime(true) - $started;
// Read before anything that would wait for the holder, which always finds it done.
$stillHeld = !($sharedState['shared_txn_released'] ?? false);

$t->assertInstanceOf(
    'a call whose wait gave up is refused with a mysqli_sql_exception (returned '
        . var_export($result, true) . ')',
    $error,
    mysqli_sql_exception::class
);
$t->assertContains(
    'saying the other fiber has a transaction open',
    $error?->getMessage() ?? '',
    'holds this database connection with a transaction open'
);
$t->assertGreaterThan('after waiting for the holder first', $waited, 1.5);
$t->assertTrue('while the holder was still inside its transaction', $stillHeld);

$sharedState['shared_txn_done'] = true;
$body = oxphp_async_await($task)['body'];
unset($conn, $sharedState['shared_txn_conn'], $sharedState['shared_txn_parked']);

$t->assertContains(
    'the holder\'s transaction holds only its own row, and its rollback empties the table',
    $body,
    'shared-txn-done: rows:1 after:0'
);

$t->done();
