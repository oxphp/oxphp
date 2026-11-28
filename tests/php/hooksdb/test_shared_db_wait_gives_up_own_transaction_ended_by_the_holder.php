<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_own_transaction_ended_by_the_holder', 'hooksdb');

// A transaction a request began itself on a connection whose holder it could not
// wait for stops being its own once the holder makes a call on that connection
// that runs a statement: the statement ran inside it, or ended it. Here the
// holder's START TRANSACTION commits it and opens the holder's own, and the
// request's next statement and its rollback must be refused rather than land in,
// or end, the holder's transaction. On a persistent connection the rollback is
// the case that matters most: nothing else stands between it and the holder's
// transaction.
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
$refusal = 'holds this database connection with a transaction open';

foreach (['pdo', 'mysqli', 'pdo-persistent'] as $client) {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_reopen'],
        $sharedState['shared_txn_reopened'],
        $sharedState['shared_txn_done']
    );

    // START TRANSACTION rather than beginTransaction() for PDO: PDO refuses to begin
    // while it sees a transaction open, and the one open then is this request's.
    $task = oxphp_async(function () use ($client): array {
        $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
        if ($sock === false) {
            return ['body' => "connect failed: {$errstr} ({$errno})"];
        }
        stream_set_timeout($sock, 20);
        fwrite($sock, "GET /tests/hooksdb/fixture_shared_txn_hold.php?client={$client}&txn=0&begin=sql HTTP/1.0\r\n"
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
    $pdo = $client !== 'mysqli';
    $insert = static fn (int $n) => static fn () => $pdo
        ? $conn->exec("INSERT INTO ox_shared_txn VALUES ({$n})")
        : mysqli_query($conn, "INSERT INTO ox_shared_txn VALUES ({$n})");

    [$result, $error] = $inFiber(static fn () => $pdo ? $conn->beginTransaction() : mysqli_begin_transaction($conn));
    $t->assertSame("{$client}: this request began a transaction of its own: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber($insert(5));
    $t->assertSame("{$client}: and a statement in it went ahead: {$error}", [$result, $error], [$pdo ? 1 : true, '']);

    $sharedState['shared_txn_reopen'] = true;
    $deadline = microtime(true) + 3.0;
    while (!($sharedState['shared_txn_reopened'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    $t->assertTrue(
        "{$client}: the holder began a transaction of its own over this one",
        $sharedState['shared_txn_reopened'] ?? false
    );

    [, $error] = $inFiber($insert(7));
    $t->assertContains("{$client}: the next statement was refused", $error, $refusal);
    [, $error] = $inFiber(static fn () => $pdo ? $conn->rollBack() : mysqli_rollback($conn));
    $t->assertContains("{$client}: and so was the rollback", $error, $refusal);
    $t->assertTrue(
        "{$client}: all while the holder still had its transaction open",
        !($sharedState['shared_txn_released'] ?? false)
    );

    $sharedState['shared_txn_done'] = true;
    $body = oxphp_async_await($task)['body'];
    unset(
        $conn,
        $insert,
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_reopened']
    );

    // 1 went in before anything; 5 was committed by the holder's START TRANSACTION,
    // which is the mixing a transaction begun past the bound cannot avoid; 3 is the
    // holder's, still there for it to roll back. 7 would mean the refused statement
    // ran, and a missing 3 that the rollback reached the holder's transaction.
    $t->assertContains("{$client}: the holder's transaction kept only its own row", $body, 'shared-txn-done: rows:1,3,5 after:2');
}

$t->done();
