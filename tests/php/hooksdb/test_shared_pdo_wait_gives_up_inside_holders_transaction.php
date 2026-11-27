<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_pdo_wait_gives_up_inside_holders_transaction', 'hooksdb');

// A request that keeps one PDO connection for the life of the worker, as a
// framework does, can find another request in the middle of a transaction on it.
// The call waits for that request, and the wait is bounded; when it gives up, or
// cannot wait at all, the statement must not reach the server: the holder is
// between two of its statements, so nothing in the client would refuse it, and it
// would run inside the holder's transaction and go with its rollback.
//
// The bound is the startup default_socket_timeout, two seconds in this image
// (tests/fixtures/hooks_db/Dockerfile), and the holder waits for up to fifteen, so
// the give-up branch is the one taken. The holder's connection runs in
// ERRMODE_SILENT: the refusal is an exception whatever the error mode says.
//
// The second round has the holder begin its transaction with a START TRANSACTION
// statement, which PDO's own flag never records: the transaction counts as open
// when the driver says so, as PDO::inTransaction() answers.
set_time_limit(30);

foreach (['beginTransaction()' => '', 'START TRANSACTION' => '?begin=sql'] as $how => $query) {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_done'],
        $sharedState['shared_txn_reopen']
    );

    $task = oxphp_async(function () use ($query): array {
        $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
        if ($sock === false) {
            return ['body' => "connect failed: {$errstr} ({$errno})"];
        }
        stream_set_timeout($sock, 20);
        fwrite($sock, "GET /tests/hooksdb/fixture_shared_txn_hold.php{$query} HTTP/1.0\r\n"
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
    $t->assertTrue("{$how}: the holding request opened its transaction before this one woke", $parked);
    if (!$parked) {
        $sharedState['shared_txn_done'] = true;
        oxphp_async_await($task);
        continue;
    }
    $conn = $sharedState['shared_txn_conn'];

    // Where the call cannot wait at all: a userland fiber cannot be parked, so the
    // wait gives up at once.
    $fiberError = null;
    $fiberResult = null;
    $started = microtime(true);
    $fiber = new Fiber(function () use ($conn, &$fiberResult, &$fiberError): void {
        try {
            $fiberResult = $conn->exec('INSERT INTO ox_shared_txn VALUES (2)');
        } catch (\Throwable $e) {
            $fiberError = $e;
        }
    });
    $fiber->start();
    $fiberTook = microtime(true) - $started;
    $fiberStillHeld = !($sharedState['shared_txn_released'] ?? false);

    $t->assertInstanceOf(
        "{$how}: a call from a userland fiber is refused with a PDOException (returned "
            . var_export($fiberResult, true) . ')',
        $fiberError,
        PDOException::class
    );
    $t->assertContains(
        "{$how}: saying the other fiber has a transaction open",
        $fiberError?->getMessage() ?? '',
        'holds this database connection with a transaction open'
    );
    $t->assertLessThan("{$how}: without waiting for the holder", $fiberTook, 1.0);
    $t->assertTrue("{$how}: while the holder was still inside its transaction", $fiberStillHeld);

    // Where the call waits and the wait runs out.
    $error = null;
    $result = null;
    $started = microtime(true);
    try {
        $result = $conn->exec('INSERT INTO ox_shared_txn VALUES (3)');
    } catch (\Throwable $e) {
        $error = $e;
    }
    $waited = microtime(true) - $started;
    // Read before anything that would wait for the holder, which always finds it done.
    $stillHeld = !($sharedState['shared_txn_released'] ?? false);

    $t->assertInstanceOf(
        "{$how}: a call whose wait gave up is refused with a PDOException (returned "
            . var_export($result, true) . ')',
        $error,
        PDOException::class
    );
    $t->assertContains(
        "{$how}: saying the other fiber has a transaction open",
        $error?->getMessage() ?? '',
        'holds this database connection with a transaction open'
    );
    $t->assertGreaterThan("{$how}: after waiting for the holder first", $waited, 1.5);
    $t->assertTrue("{$how}: while the holder was still inside its transaction", $stillHeld);

    $sharedState['shared_txn_done'] = true;
    $body = oxphp_async_await($task)['body'];
    unset($conn, $fiber, $sharedState['shared_txn_conn'], $sharedState['shared_txn_parked']);

    // The mechanism: neither statement reached the server. Had one, its row would be
    // in the holder's transaction alongside the holder's own, and gone with it.
    $t->assertContains(
        "{$how}: the holder's transaction holds only its own row, and its rollback empties the table",
        $body,
        'shared-txn-done: rows:1 after:0'
    );
}

$t->done();
