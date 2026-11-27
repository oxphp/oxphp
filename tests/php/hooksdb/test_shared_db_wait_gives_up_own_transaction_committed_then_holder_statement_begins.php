<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_own_transaction_committed_then_holder_statement_begins', 'hooksdb');

// A transaction a request began itself on a connection whose holder it could not
// wait for is its own only until it ends. Once its own commit has ended it, a
// transaction open on the connection later is someone else's — here the holder's,
// begun by a statement it prepared earlier, which is not a call on the connection
// object — and the request's next statement must be refused rather than run in it.
//
// Every call here runs in a userland fiber, where the wait for the holder gives up
// at once.
set_time_limit(30);

$inFiber = static function (callable $call): array {
    $out = [null, 'the fiber did not finish'];
    $fiber = new Fiber(function () use ($call, &$out): void {
        try {
            $out = [$call(), ''];
        } catch (\Throwable $e) {
            $out = [null, get_class($e) . ': ' . str_replace("\n", ' ', $e->getMessage())];
        }
    });
    $fiber->start();

    return $out;
};

foreach (['pdo', 'pdo-persistent'] as $client) {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_stmt_begin'],
        $sharedState['shared_txn_stmt_begun'],
        $sharedState['shared_txn_done']
    );

    $task = oxphp_async(function () use ($client): array {
        $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
        if ($sock === false) {
            return ['body' => "connect failed: {$errstr} ({$errno})"];
        }
        stream_set_timeout($sock, 20);
        fwrite($sock, "GET /tests/hooksdb/fixture_shared_txn_hold.php?client={$client}&txn=0&begin=sql&stmt=1 HTTP/1.0\r\n"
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

    [$result, $error] = $inFiber(static fn () => $conn->beginTransaction());
    $t->assertSame("{$client}: this request began a transaction of its own: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber(static fn () => $conn->exec('INSERT INTO ox_shared_txn VALUES (5)'));
    $t->assertSame("{$client}: a statement in it went ahead: {$error}", [$result, $error], [1, '']);
    [$result, $error] = $inFiber(static fn () => $conn->commit());
    $t->assertSame("{$client}: and so did its commit: {$error}", [$result, $error], [true, '']);

    $sharedState['shared_txn_stmt_begin'] = true;
    $deadline = microtime(true) + 3.0;
    while (!($sharedState['shared_txn_stmt_begun'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    $t->assertTrue(
        "{$client}: the holder began a transaction of its own with a prepared statement",
        $sharedState['shared_txn_stmt_begun'] ?? false
    );

    [, $error] = $inFiber(static fn () => $conn->exec('INSERT INTO ox_shared_txn VALUES (7)'));
    $t->assertContains(
        "{$client}: the next statement was refused",
        $error,
        'holds this database connection with a transaction open'
    );
    $t->assertTrue(
        "{$client}: all while the holder still had its transaction open",
        !($sharedState['shared_txn_released'] ?? false)
    );

    $sharedState['shared_txn_done'] = true;
    $body = oxphp_async_await($task)['body'];
    unset($conn, $sharedState['shared_txn_conn'], $sharedState['shared_txn_parked'], $sharedState['shared_txn_stmt_begun']);

    // 1 and 5 were committed before the holder began; 3 is the holder's, rolled
    // back after the count. 7 would mean the refused statement ran.
    $t->assertContains("{$client}: the holder's transaction kept only its own row", $body, 'shared-txn-done: rows:1,3,5 after:2');
}

$t->done();
