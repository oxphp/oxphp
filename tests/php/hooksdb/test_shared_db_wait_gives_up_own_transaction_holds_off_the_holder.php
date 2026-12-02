<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_own_transaction_holds_off_the_holder', 'hooksdb');

// A transaction a request began itself on a connection whose holder it could not
// wait for holds that connection against the holder too, until it ends. Here the
// holder's START TRANSACTION waits while the request's statement and commit go
// ahead, and goes once the commit has ended the transaction; the request's next
// statement and its rollback must then be refused rather than land in, or end,
// the holder's transaction. On a persistent connection the rollback is the case
// that matters most: nothing else stands between it and the holder's transaction.
//
// Every call of this request's runs in a userland fiber, where the wait for the
// holder gives up at once. The holder's waits out up to the startup
// default_socket_timeout, two seconds in this image.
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
$refusal = 'has a transaction open on this database connection';

foreach (['pdo', 'mysqli', 'pdo-persistent'] as $client) {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_reopen'],
        $sharedState['shared_txn_reopening'],
        $sharedState['shared_txn_reopened'],
        $sharedState['shared_txn_done']
    );

    // START TRANSACTION rather than beginTransaction() for PDO: where the holder
    // did not wait, PDO would refuse it for the transaction it sees open and send
    // nothing, and the statement reaching the server is the case to rule out.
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
    while (!($sharedState['shared_txn_reopening'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    $t->assertTrue("{$client}: the holder set about beginning a transaction", $sharedState['shared_txn_reopening'] ?? false);
    oxphp_usleep(300_000);
    $t->assertTrue(
        "{$client}: and its START TRANSACTION waited for this request's transaction",
        !($sharedState['shared_txn_reopened'] ?? false)
    );

    [$result, $error] = $inFiber($insert(7));
    $t->assertSame("{$client}: meanwhile this request's next statement went ahead: {$error}", [$result, $error], [$pdo ? 1 : true, '']);
    [$result, $error] = $inFiber(static fn () => $pdo ? $conn->commit() : mysqli_commit($conn));
    $t->assertSame("{$client}: and so did its commit: {$error}", [$result, $error], [true, '']);

    $deadline = microtime(true) + 3.0;
    while (!($sharedState['shared_txn_reopened'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    $t->assertTrue(
        "{$client}: after which the holder began a transaction of its own",
        $sharedState['shared_txn_reopened'] ?? false
    );

    [, $error] = $inFiber($insert(9));
    $t->assertContains("{$client}: this request's next statement was refused", $error, $refusal);
    [, $error] = $inFiber(static fn () => $pdo ? $conn->rollBack() : mysqli_rollback($conn));
    $t->assertContains("{$client}: and so was a rollback", $error, $refusal);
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
        $sharedState['shared_txn_reopening'],
        $sharedState['shared_txn_reopened']
    );

    // 1 went in before anything; 5 and 7 were committed by this request's commit;
    // 3 is the holder's, still there for it to roll back. 9 would mean the refused
    // statement ran, and a missing 3 that the rollback reached the holder's
    // transaction.
    $t->assertContains("{$client}: the holder's transaction kept only its own row", $body, 'shared-txn-done: rows:1,3,5,7 after:3');
}

$t->done();
