<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_own_transaction_left_by_an_ended_request', 'hooksdb');

// A request that began a transaction of its own on a connection whose holder it
// could not wait for, and ended without ending it, leaves that transaction open on
// the holder's connection. The request after it is served by the same fiber, taken
// back off the scheduler's free list, and must not be taken for the one that began
// it: its statement is refused rather than sent into that transaction.
//
// Both other requests make their calls in a userland fiber, where the wait for the
// holder gives up at once. Nothing else runs on this worker between them, so the
// second request is handed the fiber the first gave back.
set_time_limit(30);

$get = static function (string $query): string {
    return (string) oxphp_async_await(oxphp_async(function () use ($query): string {
        $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
        if ($sock === false) {
            return "connect failed: {$errstr} ({$errno})";
        }
        stream_set_timeout($sock, 20);
        fwrite($sock, "GET /tests/hooksdb/{$query} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        $body = (string) stream_get_contents($sock);
        fclose($sock);

        return $body;
    }));
};

foreach (['pdo', 'mysqli'] as $client) {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_done']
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

    $began = $get('fixture_shared_txn_other.php?op=begin');
    $t->assertContains(
        "{$client}: a request began a transaction of its own and ended",
        $began,
        $client === 'mysqli' ? 'other-ok: true true' : 'other-ok: true 1'
    );
    $next = $get('fixture_shared_txn_other.php?op=insert');
    $t->assertContains(
        "{$client}: the next request's statement was refused",
        $next,
        'holds this database connection with a transaction open'
    );
    $t->assertTrue(
        "{$client}: all while the holder still had the connection",
        !($sharedState['shared_txn_released'] ?? false)
    );

    $sharedState['shared_txn_done'] = true;
    $body = oxphp_async_await($task)['body'];
    // The holder's request is over and the connection is no one's: the transaction
    // left open goes, so that nothing of it outlives the test.
    $conn = $sharedState['shared_txn_conn'];
    $client === 'mysqli' ? mysqli_rollback($conn) : $conn->rollBack();
    unset($conn, $sharedState['shared_txn_conn'], $sharedState['shared_txn_parked']);

    // The holder begins nothing, so what it counts is the transaction the first
    // request left open: 5, and no 9.
    $t->assertContains("{$client}: the refused statement never reached the server", $body, 'shared-txn-done: rows:1,5 after:2');
}

$t->done();
