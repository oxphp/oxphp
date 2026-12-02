<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_inside_own_transaction_goes_ahead', 'hooksdb');

// A call whose wait for the request holding its connection gave up is refused on
// a connection with a transaction open only when that transaction is not the
// caller's. One the caller began itself, by a call that went ahead that way, is
// its own: its statements and its rollback go ahead. Once it has ended, a
// transaction the holder begins next is the holder's, and refused again.
//
// The first call of each round waits out the bound, the startup
// default_socket_timeout, two seconds in this image. The statement after it is
// made the same way and must not wait at all: the transaction open is its own.
// The rest run in a userland fiber, where the wait gives up at once, so the three
// rounds fit in the runner's timeout; both kinds of give-up take the same branch.
set_time_limit(30);

$attempt = static function (callable $call): array {
    try {
        return [$call(), ''];
    } catch (\Throwable $e) {
        return [null, get_class($e) . ': ' . str_replace("\n", ' ', $e->getMessage())];
    }
};
$inFiber = static function (callable $call) use ($attempt): array {
    $out = [null, 'the fiber did not finish'];
    $fiber = new Fiber(function () use ($call, $attempt, &$out): void {
        $out = $attempt($call);
    });
    $fiber->start();

    return $out;
};

// pdo-persistent is the one whose rollBack() passes through the guard PDO's
// pooled handles carry.
foreach (['pdo', 'mysqli', 'pdo-persistent'] as $client) {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_done'],
        $sharedState['shared_txn_reopen'],
        $sharedState['shared_txn_reopened']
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
    $pdo = $client !== 'mysqli';
    $insert = static fn (int $n) => $pdo
        ? $conn->exec("INSERT INTO ox_shared_txn VALUES ({$n})")
        : mysqli_query($conn, "INSERT INTO ox_shared_txn VALUES ({$n})");

    $started = microtime(true);
    [$began, $error] = $attempt(
        static fn () => $pdo ? $conn->beginTransaction() : mysqli_begin_transaction($conn)
    );
    $waited = microtime(true) - $started;
    $t->assertSame("{$client}: this request began a transaction: {$error}", [$began, $error], [true, '']);
    $t->assertGreaterThan("{$client}: after waiting for the holder first", $waited, 1.5);

    $started = microtime(true);
    [$inserted, $error] = $attempt(static fn () => $insert(2));
    $waited = microtime(true) - $started;
    $t->assertSame(
        "{$client}: a statement in it went ahead: {$error}",
        [$inserted, $error],
        [$pdo ? 1 : true, '']
    );
    $t->assertTrue("{$client}: without waiting for the holder ({$waited}s)", $waited < 1.0);
    [$rolledBack, $error] = $inFiber(
        static fn () => $pdo ? $conn->rollBack() : mysqli_rollback($conn)
    );
    $t->assertSame("{$client}: and so did its rollback: {$error}", [$rolledBack, $error], [true, '']);
    $t->assertTrue(
        "{$client}: all while the holder still had the connection",
        !($sharedState['shared_txn_released'] ?? false)
    );

    $sharedState['shared_txn_reopen'] = true;
    $deadline = microtime(true) + 3.0;
    while (!($sharedState['shared_txn_reopened'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    $t->assertTrue(
        "{$client}: the holder then began a transaction of its own",
        $sharedState['shared_txn_reopened'] ?? false
    );

    [$late, $error] = $inFiber(static fn () => $insert(4));
    $t->assertContains(
        "{$client}: a statement in the holder's transaction is refused (returned "
            . var_export($late, true) . ')',
        $error,
        'has a transaction open on this database connection'
    );
    $t->assertTrue(
        "{$client}: while the holder was still inside its transaction",
        !($sharedState['shared_txn_released'] ?? false)
    );

    $sharedState['shared_txn_done'] = true;
    $body = oxphp_async_await($task)['body'];
    unset(
        $conn,
        $insert,
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_reopen']
    );

    // 2 went with this request's rollback, 4 never reached the server, and 3 went
    // with the holder's.
    $t->assertContains(
        "{$client}: the holder's transaction holds only its own row",
        $body,
        'shared-txn-done: rows:1,3 after:1'
    );
}

$t->done();
