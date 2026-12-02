<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_own_transaction_not_recorded_across_a_parked_call', 'hooksdb');

// A call that went ahead without the connection's claim, and was parked inside the
// client while other calls ran on that connection, must not take the transaction
// open when it returns for its caller's own. This request's failing statement
// reports through an error handler, which waits while:
//
// 1. the holder begins a transaction of its own with START TRANSACTION and inserts
//    3 in it; the rollback this request then makes must be refused rather than end
//    the holder's transaction;
// 2. the holder's request ends, and another request takes the connection, begins
//    a transaction and inserts 8 in it with as many calls as the holder had made
//    before this request's statement began. Those calls must read as made while
//    the statement was out, whether the connection's entry was kept or made again
//    in between, and the statement this request then sends must be refused rather
//    than run in that request's transaction.
//
// The failing statement waits out the bound for the holder, the startup
// default_socket_timeout, two seconds in this image, since only a wait that gave
// up by running out leaves a call that can be parked; the calls after it run in a
// userland fiber, where the wait gives up at once.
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
$holderParked = static function (string $label, string $query) use ($get, $t, &$sharedState): mixed {
    $holder = $get($query);
    $deadline = microtime(true) + 3.0;
    while (!($sharedState['shared_txn_parked'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    $parked = $sharedState['shared_txn_parked'] ?? false;
    $t->assertTrue("{$label}: the holding request built its connection before this one woke", $parked);
    if (!$parked) {
        $sharedState['shared_txn_done'] = true;
        oxphp_async_await($holder);

        return null;
    }

    return $holder;
};
// Runs a statement the server rejects, outside any userland fiber, with a warning
// rather than an exception, so that $handler runs inside the call. The connection
// object is the holder's too, and so is mysqli_report(), which is the thread's;
// both are put back.
$failing = static function (mixed $conn, callable $handler): array {
    $pdo = $conn instanceof PDO;
    if ($pdo) {
        $conn->setAttribute(PDO::ATTR_ERRMODE, PDO::ERRMODE_WARNING);
    } else {
        mysqli_report(MYSQLI_REPORT_ERROR);
    }
    $handled = false;
    set_error_handler(function () use ($handler, &$handled): bool {
        $handled = true;
        $handler();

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

    return [$failed, $waited, $handled];
};
$waitFor = static function (string $flag) use (&$sharedState): void {
    $deadline = microtime(true) + 5.0;
    while (!($sharedState[$flag] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
};
$refusal = 'has a transaction open on this database connection';

foreach (['pdo', 'mysqli'] as $client) {
    // 1. The holder's own transaction.
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_reopen'],
        $sharedState['shared_txn_reopening'],
        $sharedState['shared_txn_reopened'],
        $sharedState['shared_txn_done']
    );
    $label = "{$client} holder";
    $holder = $holderParked($label, "fixture_shared_txn_hold.php?client={$client}&txn=0&begin=sql");
    if ($holder !== null) {
        $conn = $sharedState['shared_txn_conn'];
        $pdo = $client === 'pdo';

        $reopenTook = INF;
        [$failed, $waited, $handled] = $failing($conn, static function () use (&$sharedState, $waitFor, &$reopenTook): void {
            $asked = microtime(true);
            $sharedState['shared_txn_reopen'] = true;
            $waitFor('shared_txn_reopened');
            $reopenTook = microtime(true) - $asked;
        });
        $t->assertSame("{$label}: the failing statement went ahead and failed", $failed, false);
        $t->assertTrue("{$label}: having waited out the bound for the holder ({$waited}s)", $waited >= 1.5);
        $t->assertTrue("{$label}: and reported through the error handler, inside the call", $handled);
        $t->assertTrue(
            "{$label}: which waited while the holder began a transaction of its own",
            $sharedState['shared_txn_reopened'] ?? false
        );
        // Parked in PHP code between two exchanges with the server, the call does not
        // hold the connection, so the holder's two calls do not wait for it.
        $t->assertTrue(sprintf('%s: and the holder did so at once (%.2fs)', $label, $reopenTook), $reopenTook < 1.0);

        [, $error] = $inFiber(static fn () => $pdo ? $conn->rollBack() : mysqli_rollback($conn));
        $t->assertContains("{$label}: the rollback was refused", $error, $refusal);
        $t->assertTrue(
            "{$label}: all while the holder still had its transaction open",
            !($sharedState['shared_txn_released'] ?? false)
        );

        $sharedState['shared_txn_done'] = true;
        $body = oxphp_async_await($holder);
        unset($conn);

        // 1 went in before anything, 3 in the holder's transaction. A missing 3
        // means this request's rollback ended the holder's transaction.
        $t->assertContains("{$label}: the holder's transaction kept its own row", $body, 'shared-txn-done: rows:1,3 after:1');
    }

    // 2. A request after the holder's, on the same connection object.
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_done'],
        $sharedState['shared_txn_after_go'],
        $sharedState['shared_txn_after_begun'],
        $sharedState['shared_txn_after_done']
    );
    $label = "{$client} later request";
    // Two calls before this request's statement: the temporary table and its 1.
    $holder = $holderParked($label, "fixture_shared_txn_hold.php?client={$client}&txn=0&count=0");
    if ($holder === null) {
        continue;
    }
    $conn = $sharedState['shared_txn_conn'];
    $pdo = $client === 'pdo';
    $after = $get('fixture_shared_txn_other.php?op=after');

    [$failed, $waited, $handled] = $failing($conn, static function () use (&$sharedState, $waitFor): void {
        $sharedState['shared_txn_done'] = true;
        $waitFor('shared_txn_released');
        $sharedState['shared_txn_after_go'] = true;
        $waitFor('shared_txn_after_begun');
    });
    $t->assertSame("{$label}: the failing statement went ahead and failed", $failed, false);
    $t->assertTrue("{$label}: having waited out the bound for the holder ({$waited}s)", $waited >= 1.5);
    $t->assertTrue("{$label}: and reported through the error handler, inside the call", $handled);
    $t->assertSame(
        "{$label}: which waited while another request began a transaction",
        $sharedState['shared_txn_after_begun'] ?? 'not begun',
        true
    );

    [, $error] = $inFiber(static fn () => $pdo
        ? $conn->exec('INSERT INTO ox_shared_txn VALUES (6)')
        : mysqli_query($conn, 'INSERT INTO ox_shared_txn VALUES (6)'));
    $t->assertContains("{$label}: this request's next statement was refused", $error, $refusal);

    $sharedState['shared_txn_after_done'] = true;
    $t->assertContains("{$label}: the holder's request had ended", oxphp_async_await($holder), 'shared-txn-done: not counted');
    // A 6 here means the refused statement ran inside that request's transaction.
    $t->assertContains("{$label}: and the later request's transaction held only its own row", oxphp_async_await($after), 'other-ok: rows:1,8');

    unset($conn, $sharedState['shared_txn_conn']);
}
unset($sharedState['shared_txn_parked'], $sharedState['shared_txn_reopening'], $sharedState['shared_txn_reopened']);

$t->done();
