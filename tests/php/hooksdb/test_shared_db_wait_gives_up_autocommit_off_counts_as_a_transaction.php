<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_autocommit_off_counts_as_a_transaction', 'hooksdb');

// With autocommit off, a MySQL connection runs every statement sent on it inside a
// transaction, though the server reports one open only once the first statement
// has begun it. So a connection with autocommit off counts as having a
// transaction open for a call whose wait for the holder gave up:
//
// 1. the holder turned autocommit off and sent nothing since; this request's
//    statement must be refused rather than open a transaction the holder then
//    commits or rolls back;
// 2. this request turned autocommit off itself; the connection is then held for it
//    the way a transaction it began is, against the holder too, until autocommit
//    is back on — a commit alone, which leaves it off, does not end that.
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
$holderParked = static function (string $label, string $query) use ($t, &$sharedState): mixed {
    $holder = oxphp_async(function () use ($query): string {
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
$reset = static function () use (&$sharedState): void {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_reopen'],
        $sharedState['shared_txn_reopening'],
        $sharedState['shared_txn_reopened'],
        $sharedState['shared_txn_done']
    );
};
$refusal = 'has a transaction open on this database connection';

foreach (['pdo', 'mysqli'] as $client) {
    $pdo = $client === 'pdo';

    // 1. The holder's autocommit is off.
    $reset();
    $label = "{$client} holder";
    $holder = $holderParked($label, "fixture_shared_txn_hold.php?client={$client}&txn=0&autocommit=0");
    if ($holder !== null) {
        $conn = $sharedState['shared_txn_conn'];
        [$result, $error] = $inFiber(static fn () => $pdo
            ? $conn->exec('INSERT INTO ox_shared_txn VALUES (9)')
            : mysqli_query($conn, 'INSERT INTO ox_shared_txn VALUES (9)'));
        $t->assertContains(
            "{$label}: this request's statement was refused (returned " . var_export($result, true) . ')',
            $error,
            $refusal
        );
        $t->assertTrue("{$label}: while the holder still had the connection", !($sharedState['shared_txn_released'] ?? false));

        $sharedState['shared_txn_done'] = true;
        $body = oxphp_async_await($holder);
        unset($conn);

        // 1 went in before autocommit went off. A 9 means the refused statement
        // ran in what the holder's ROLLBACK then ended.
        $t->assertContains("{$label}: the statement never reached the server", $body, 'shared-txn-done: rows:1 after:1');
    }

    // 2. This request's autocommit is off.
    $reset();
    $label = "{$client} own";
    $holder = $holderParked($label, "fixture_shared_txn_hold.php?client={$client}&txn=0");
    if ($holder === null) {
        continue;
    }
    $conn = $sharedState['shared_txn_conn'];
    $insert = static fn (int $n) => static fn () => $pdo
        ? $conn->exec("INSERT INTO ox_shared_txn VALUES ({$n})")
        : mysqli_query($conn, "INSERT INTO ox_shared_txn VALUES ({$n})");
    $autocommit = static fn (bool $on) => static fn () => $pdo
        ? $conn->setAttribute(PDO::ATTR_AUTOCOMMIT, $on)
        : mysqli_autocommit($conn, $on);

    [$result, $error] = $inFiber($autocommit(false));
    $t->assertSame("{$label}: this request turned autocommit off: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber($insert(5));
    $t->assertSame("{$label}: and a statement went ahead: {$error}", [$result, $error], [$pdo ? 1 : true, '']);

    $sharedState['shared_txn_reopen'] = true;
    $deadline = microtime(true) + 3.0;
    while (!($sharedState['shared_txn_reopening'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    $t->assertTrue("{$label}: the holder set about beginning a transaction", $sharedState['shared_txn_reopening'] ?? false);
    oxphp_usleep(300_000);
    $t->assertTrue("{$label}: and waited for this request", !($sharedState['shared_txn_reopened'] ?? false));

    [$result, $error] = $inFiber($insert(6));
    $t->assertSame("{$label}: meanwhile this request's next statement went ahead: {$error}", [$result, $error], [$pdo ? 1 : true, '']);
    [$result, $error] = $inFiber(static fn () => $pdo ? $conn->commit() : mysqli_commit($conn));
    $t->assertSame("{$label}: and so did its commit: {$error}", [$result, $error], [true, '']);
    oxphp_usleep(200_000);
    $t->assertTrue(
        "{$label}: after which the holder still waited, autocommit being still off",
        !($sharedState['shared_txn_reopened'] ?? false)
    );
    [$result, $error] = $inFiber($autocommit(true));
    $t->assertSame("{$label}: until this request turned it back on: {$error}", [$result, $error], [true, '']);

    $deadline = microtime(true) + 3.0;
    while (!($sharedState['shared_txn_reopened'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    $t->assertTrue("{$label}: then the holder began its transaction", $sharedState['shared_txn_reopened'] ?? false);
    [, $error] = $inFiber($insert(7));
    $t->assertContains("{$label}: and this request's next statement was refused", $error, $refusal);

    $sharedState['shared_txn_done'] = true;
    $body = oxphp_async_await($holder);
    unset($conn, $insert, $autocommit);

    // 1 before anything; 5 and 6 committed by this request; 3 the holder's, rolled
    // back by it. A 7 means the refused statement ran in the holder's transaction.
    $t->assertContains("{$label}: each transaction kept its own rows", $body, 'shared-txn-done: rows:1,3,5,6 after:3');
}
$reset();

$t->done();
