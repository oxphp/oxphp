<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_own_transaction_kept_past_a_holder_call_that_changes_nothing', 'hooksdb');

// A transaction a request began itself on a connection whose holder it could not
// wait for stays its own across a call of the holder's that cannot have run inside
// it or ended it, and its commit must go ahead: refused, the transaction would stay
// open on the holder's connection with no one left to end it. PDO refuses the
// holder's beginTransaction() inside it with an exception and sends nothing;
// lastInsertId() reads what pdo_mysql kept; mysqli's stat() is a command outside
// SQL.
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

$cases = [
    ['pdo', 'begin', 'threw: PDOException: There is already an active transaction'],
    ['pdo', 'lastid', 'ok: true'],
    ['mysqli', 'stat', 'ok: true'],
];
foreach ($cases as [$client, $call, $called]) {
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
    $t->assertSame("{$label}: the holder made its call", $sharedState['shared_txn_called'] ?? 'no call', $called);

    [$result, $error] = $inFiber(static fn () => $pdo ? $conn->commit() : mysqli_commit($conn));
    $t->assertSame("{$label}: this request's commit went ahead: {$error}", [$result, $error], [true, '']);
    $t->assertTrue(
        "{$label}: all while the holder still had the connection",
        !($sharedState['shared_txn_released'] ?? false)
    );

    $sharedState['shared_txn_done'] = true;
    $body = oxphp_async_await($task)['body'];
    unset($conn, $sharedState['shared_txn_conn'], $sharedState['shared_txn_parked'], $sharedState['shared_txn_called']);

    // The holder's call began nothing of its own for it to roll back: 1 went in
    // before this request began, 5 in this request's transaction.
    $t->assertContains("{$label}: the holder ended with no transaction of its own", $body, 'shared-txn-done: rows:1,5 after:2');
}

$t->done();
