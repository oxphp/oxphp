<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_own_transaction_not_recorded_across_a_parked_call', 'hooksdb');

// A call that went ahead without the connection's claim, and was parked inside the
// client while the holder made calls of its own on that connection, must not take
// the transaction open when it returns for its caller's own. Here this request's
// failing statement reports through an error handler, which waits while the holder
// commits this request's transaction with START TRANSACTION and opens its own; the
// rollback this request then makes must be refused rather than end the holder's.
//
// The failing statement waits out the bound for the holder, since only a wait that
// gave up by running out leaves a call that can be parked; the calls around it run
// in a userland fiber, where the wait gives up at once.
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

foreach (['pdo', 'mysqli'] as $client) {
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
    $pdo = $client === 'pdo';

    [$result, $error] = $inFiber(static fn () => $pdo ? $conn->beginTransaction() : mysqli_begin_transaction($conn));
    $t->assertSame("{$client}: this request began a transaction of its own: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber(static fn () => $pdo
        ? $conn->exec('INSERT INTO ox_shared_txn VALUES (5)')
        : mysqli_query($conn, 'INSERT INTO ox_shared_txn VALUES (5)'));
    $t->assertSame("{$client}: and a statement in it went ahead: {$error}", [$result, $error], [$pdo ? 1 : true, '']);

    // A warning rather than an exception, so that the error handler runs inside
    // the call. The connection object is the holder's too, and so is
    // mysqli_report(), which is the thread's; both are put back below.
    if ($pdo) {
        $conn->setAttribute(PDO::ATTR_ERRMODE, PDO::ERRMODE_WARNING);
    } else {
        mysqli_report(MYSQLI_REPORT_ERROR);
    }
    $handled = false;
    set_error_handler(function () use (&$sharedState, &$handled): bool {
        $handled = true;
        $sharedState['shared_txn_reopen'] = true;
        $deadline = microtime(true) + 3.0;
        while (!($sharedState['shared_txn_reopened'] ?? false) && microtime(true) < $deadline) {
            oxphp_usleep(20_000);
        }

        return true;
    }, E_WARNING);
    $started = microtime(true);
    $failed = $pdo
        ? $conn->exec('INSERT INTO ox_shared_txn_absent VALUES (7)')
        : mysqli_query($conn, 'INSERT INTO ox_shared_txn_absent VALUES (7)');
    $waited = microtime(true) - $started;
    restore_error_handler();
    if ($pdo) {
        $conn->setAttribute(PDO::ATTR_ERRMODE, PDO::ERRMODE_SILENT);
    } else {
        mysqli_report(MYSQLI_REPORT_ERROR | MYSQLI_REPORT_STRICT);
    }
    $t->assertSame("{$client}: the failing statement went ahead and failed", $failed, false);
    $t->assertTrue("{$client}: having waited out the bound for the holder ({$waited}s)", $waited >= 1.5);
    $t->assertTrue("{$client}: and reported through the error handler, inside the call", $handled);
    $t->assertTrue(
        "{$client}: which waited while the holder began a transaction of its own over this one",
        $sharedState['shared_txn_reopened'] ?? false
    );

    [, $error] = $inFiber(static fn () => $pdo ? $conn->rollBack() : mysqli_rollback($conn));
    $t->assertContains(
        "{$client}: the rollback was refused",
        $error,
        'holds this database connection with a transaction open'
    );
    $t->assertTrue(
        "{$client}: all while the holder still had its transaction open",
        !($sharedState['shared_txn_released'] ?? false)
    );

    $sharedState['shared_txn_done'] = true;
    $body = oxphp_async_await($task)['body'];
    unset($conn, $sharedState['shared_txn_conn'], $sharedState['shared_txn_parked'], $sharedState['shared_txn_reopened']);

    // 1 went in before anything; 5 was committed by the holder's START TRANSACTION;
    // 3 is the holder's, still there for it to roll back. A missing 3 means this
    // request's rollback ended the holder's transaction.
    $t->assertContains("{$client}: the holder's transaction kept its own row", $body, 'shared-txn-done: rows:1,3,5 after:2');
}

$t->done();
