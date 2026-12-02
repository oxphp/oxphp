<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_own_transaction_kept_past_the_holders_end', 'hooksdb');

// A transaction a request began itself on a connection whose holder it could not
// wait for stays its own when that holder's request ends, and holds the connection
// against the next request to take it: that request's call — PDO's
// beginTransaction(), mysqli's stat() — waits while this request's commit goes
// ahead, and goes once the commit has ended the transaction.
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
$get = static fn (string $query) => oxphp_async(function () use ($query): string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return "connect failed: {$errstr} ({$errno})";
    }
    stream_set_timeout($sock, 20);
    fwrite($sock, "GET /tests/hooksdb/{$query} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    $body = (string) stream_get_contents($sock);
    fclose($sock);

    return $body;
});

$taken = 'other-ok: true';
foreach (['pdo', 'mysqli'] as $client) {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_done'],
        $sharedState['shared_txn_taking'],
        $sharedState['shared_txn_taken'],
        $sharedState['shared_txn_take_done']
    );

    // ?count=0: the holder's last call on the connection is its insert of 1, made
    // before this request's transaction began.
    $holder = $get("fixture_shared_txn_hold.php?client={$client}&txn=0&count=0");
    $deadline = microtime(true) + 3.0;
    while (!($sharedState['shared_txn_parked'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    $parked = $sharedState['shared_txn_parked'] ?? false;
    $t->assertTrue("{$client}: the holding request built its connection before this one woke", $parked);
    if (!$parked) {
        $sharedState['shared_txn_done'] = true;
        oxphp_async_await($holder);
        continue;
    }
    $conn = $sharedState['shared_txn_conn'];
    $pdo = $client === 'pdo';

    [$result, $error] = $inFiber(static fn () => $pdo ? $conn->beginTransaction() : mysqli_begin_transaction($conn));
    $t->assertSame("{$client}: this request began a transaction of its own: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber(static fn () => $pdo
        ? $conn->exec('INSERT INTO ox_shared_txn VALUES (5)')
        : mysqli_query($conn, 'INSERT INTO ox_shared_txn VALUES (5)'));
    $t->assertSame("{$client}: and a statement in it went ahead: {$error}", [$result, $error], [$pdo ? 1 : true, '']);

    $sharedState['shared_txn_done'] = true;
    $t->assertContains("{$client}: the holder's request ended", oxphp_async_await($holder), 'shared-txn-done: not counted');

    $other = $get('fixture_shared_txn_other.php?op=take');
    $deadline = microtime(true) + 3.0;
    while (!($sharedState['shared_txn_taking'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    $t->assertTrue("{$client}: another request set about taking the connection", $sharedState['shared_txn_taking'] ?? false);
    oxphp_usleep(300_000);
    $t->assertTrue(
        "{$client}: and its call waited for this request's transaction",
        !isset($sharedState['shared_txn_taken'])
    );

    [$result, $error] = $inFiber(static fn () => $pdo ? $conn->commit() : mysqli_commit($conn));
    $t->assertSame("{$client}: this request's commit went ahead: {$error}", [$result, $error], [true, '']);

    $deadline = microtime(true) + 3.0;
    while (!isset($sharedState['shared_txn_taken']) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    $t->assertSame("{$client}: after which that call went ahead", $sharedState['shared_txn_taken'] ?? 'not taken', $taken);

    $sharedState['shared_txn_take_done'] = true;
    $t->assertContains("{$client}: and that request ended", oxphp_async_await($other), $taken);

    // No one holds the connection now, so this takes it and reads what the commit
    // left; an open transaction would be ended by the rollback below instead.
    [$rows, $error] = $inFiber(static fn () => $pdo
        ? $conn->query('SELECT GROUP_CONCAT(n ORDER BY n) FROM ox_shared_txn')->fetchColumn()
        : mysqli_query($conn, 'SELECT GROUP_CONCAT(n ORDER BY n) FROM ox_shared_txn')->fetch_row()[0]);
    $open = $pdo ? $conn->inTransaction() : null;
    $inFiber(static fn () => $pdo ? $conn->exec('ROLLBACK') : mysqli_query($conn, 'ROLLBACK'));
    [$after, $error2] = $inFiber(static fn () => $pdo
        ? $conn->query('SELECT GROUP_CONCAT(n ORDER BY n) FROM ox_shared_txn')->fetchColumn()
        : mysqli_query($conn, 'SELECT GROUP_CONCAT(n ORDER BY n) FROM ox_shared_txn')->fetch_row()[0]);
    $t->assertSame("{$client}: the committed rows outlast a rollback: {$error} {$error2}", [$rows, $after], ['1,5', '1,5']);
    if ($open !== null) {
        $t->assertTrue("{$client}: no transaction was left open", !$open);
    }

    unset($conn, $sharedState['shared_txn_conn'], $sharedState['shared_txn_parked']);
}

$t->done();
