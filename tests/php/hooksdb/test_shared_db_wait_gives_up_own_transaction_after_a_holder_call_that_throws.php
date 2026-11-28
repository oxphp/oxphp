<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_own_transaction_after_a_holder_call_that_throws', 'hooksdb');

// A transaction a request began itself on a connection whose holder it could not
// wait for, and the holder's next call on that connection throws. Whether the
// transaction is still only this request's depends on what ran before the throw.
//
// A PDO exec() of several statements runs them in turn and throws on the first
// that fails, and a query() whose statement class throws from its constructor
// throws once the statement has run: here both commit this request's transaction
// with a START TRANSACTION and begin the holder's. This request's commit must then
// be refused, or it would commit the holder's transaction, and the holder's
// rollback would find nothing to end.
//
// A query() the server rejects, on PDO or mysqli, ran nothing that stays: this
// request's commit must go ahead, or its transaction would stay open on the
// holder's connection with no one left to end it.
//
// Every call of this request's runs in a userland fiber, where the wait for the
// holder gives up at once.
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
// 1 went in before this request began, 5 in this request's transaction, 3 in the
// holder's, which the holder then rolls back.
$cases = [
    ['pdo', 'multi', 'threw: PDOException: SQLSTATE[42S02]', true, 'shared-txn-done: rows:1,3,5 after:2'],
    ['pdo', 'ctor', 'threw: RuntimeException: statement constructor refused', true, 'shared-txn-done: rows:1,3,5 after:2'],
    ['pdo', 'badquery', 'threw: PDOException: SQLSTATE[42S02]', false, 'shared-txn-done: rows:1,5 after:2'],
    ['mysqli', 'badquery', 'threw: mysqli_sql_exception: Table', false, 'shared-txn-done: rows:1,5 after:2'],
];
foreach ($cases as [$client, $call, $called, $refused, $holderEnd]) {
    $label = "{$client} {$call}";
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_call'],
        $sharedState['shared_txn_called'],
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
    $t->assertTrue("{$label}: the holding request built its connection before this one woke", $parked);
    if (!$parked) {
        $sharedState['shared_txn_done'] = true;
        oxphp_async_await($task);
        continue;
    }
    $conn = $sharedState['shared_txn_conn'];
    $pdo = $client === 'pdo';

    [$result, $error] = $inFiber(static fn () => $pdo ? $conn->beginTransaction() : mysqli_begin_transaction($conn));
    $t->assertSame("{$label}: this request began a transaction of its own: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber(static fn () => $pdo
        ? $conn->exec('INSERT INTO ox_shared_txn VALUES (5)')
        : mysqli_query($conn, 'INSERT INTO ox_shared_txn VALUES (5)'));
    $t->assertSame("{$label}: and a statement in it went ahead: {$error}", [$result, $error], [$pdo ? 1 : true, '']);

    $sharedState['shared_txn_call'] = $call;
    $deadline = microtime(true) + 3.0;
    while (!isset($sharedState['shared_txn_called']) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    $t->assertContains("{$label}: the holder's call threw", $sharedState['shared_txn_called'] ?? 'no call', $called);

    [$result, $error] = $inFiber(static fn () => $pdo ? $conn->commit() : mysqli_commit($conn));
    if ($refused) {
        $t->assertContains("{$label}: this request's commit was refused", $error, $refusal);
    } else {
        $t->assertSame("{$label}: this request's commit went ahead: {$error}", [$result, $error], [true, '']);
    }
    $t->assertTrue(
        "{$label}: all while the holder still had the connection",
        !($sharedState['shared_txn_released'] ?? false)
    );

    $sharedState['shared_txn_done'] = true;
    $body = oxphp_async_await($task)['body'];
    unset($conn, $sharedState['shared_txn_conn'], $sharedState['shared_txn_parked'], $sharedState['shared_txn_called']);

    $t->assertContains("{$label}: what the holder found at its end", $body, $holderEnd);
}

$t->done();
