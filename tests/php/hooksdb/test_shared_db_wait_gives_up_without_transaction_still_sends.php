<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_without_transaction_still_sends', 'hooksdb');

// The other half of the *_wait_gives_up_inside_holders_transaction tests: only a
// transaction open on the connection gets a call refused once its wait for the
// holder has given up. With none open, PDO and mysqli calls still go to the
// client as they would without the runtime hooks, and a statement sent between
// two of the holder's runs like any other.
//
// The bound is the startup default_socket_timeout, two seconds in this image, and
// the holder waits for up to fifteen, so the give-up branch is the one taken.
set_time_limit(30);

foreach (['pdo', 'mysqli'] as $client) {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_done'],
        $sharedState['shared_txn_reopen']
    );

    $task = oxphp_async(function () use ($client): array {
        $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
        if ($sock === false) {
            return ['body' => "connect failed: {$errstr} ({$errno})"];
        }
        stream_set_timeout($sock, 20);
        fwrite($sock, "GET /tests/hooksdb/fixture_shared_txn_hold.php?client={$client}&txn=0 HTTP/1.0\r\n"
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
    $t->assertTrue("{$client}: the holding request built its connection before this one woke", $parked);
    if (!$parked) {
        $sharedState['shared_txn_done'] = true;
        oxphp_async_await($task);
        continue;
    }
    $conn = $sharedState['shared_txn_conn'];

    $error = '';
    $result = null;
    $started = microtime(true);
    try {
        $result = $client === 'mysqli'
            ? mysqli_query($conn, 'INSERT INTO ox_shared_txn VALUES (2)')
            : $conn->exec('INSERT INTO ox_shared_txn VALUES (2)');
    } catch (\Throwable $e) {
        $error = get_class($e) . ': ' . str_replace("\n", ' ', $e->getMessage());
    }
    $waited = microtime(true) - $started;
    $stillHeld = !($sharedState['shared_txn_released'] ?? false);

    $t->assertSame("{$client}: the call went ahead: {$error}", $error, '');
    $t->assertTrue(
        "{$client}: and reported its row inserted",
        $result === 1 || $result === true
    );
    $t->assertGreaterThan("{$client}: after waiting for the holder first", $waited, 1.5);
    $t->assertTrue("{$client}: while the holder still had the connection", $stillHeld);

    $sharedState['shared_txn_done'] = true;
    $body = oxphp_async_await($task)['body'];
    unset($conn, $sharedState['shared_txn_conn'], $sharedState['shared_txn_parked']);

    $t->assertContains(
        "{$client}: the statement reached the server, on the holder's connection",
        $body,
        'shared-txn-done: rows:1,2 after:2'
    );
}

$t->done();
