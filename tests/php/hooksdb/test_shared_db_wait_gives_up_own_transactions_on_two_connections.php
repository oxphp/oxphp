<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_own_transactions_on_two_connections', 'hooksdb');

// A transaction a request began itself on a connection whose holder it could not
// wait for is its own, and its calls in it go ahead. That holds for each
// connection it has one open on: beginning one on a second connection must not
// leave the first looking like the holder's, or the request could neither commit
// nor roll back the first.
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

foreach (['pdo', 'mysqli'] as $client) {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_conn2'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_done']
    );

    $task = oxphp_async(function () use ($client): array {
        $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
        if ($sock === false) {
            return ['body' => "connect failed: {$errstr} ({$errno})"];
        }
        stream_set_timeout($sock, 20);
        fwrite($sock, "GET /tests/hooksdb/fixture_shared_txn_hold.php?client={$client}&txn=0&conns=2 HTTP/1.0\r\n"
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
    $t->assertTrue("{$client}: the holding request built both connections before this one woke", $parked);
    if (!$parked) {
        $sharedState['shared_txn_done'] = true;
        oxphp_async_await($task);
        continue;
    }
    $first = $sharedState['shared_txn_conn'];
    $second = $sharedState['shared_txn_conn2'];
    $pdo = $client !== 'mysqli';
    $begin = static fn ($c) => $pdo ? $c->beginTransaction() : mysqli_begin_transaction($c);
    $rollBack = static fn ($c) => $pdo ? $c->rollBack() : mysqli_rollback($c);

    $steps = [
        'begin on the first' => [static fn () => $begin($first), true],
        'begin on the second' => [static fn () => $begin($second), true],
        'a statement on the first' => [
            static fn () => $pdo
                ? $first->exec('INSERT INTO ox_shared_txn VALUES (5)')
                : mysqli_query($first, 'INSERT INTO ox_shared_txn VALUES (5)'),
            $pdo ? 1 : true,
        ],
        'rollback on the first' => [static fn () => $rollBack($first), true],
        'rollback on the second' => [static fn () => $rollBack($second), true],
    ];
    foreach ($steps as $step => [$call, $expected]) {
        [$result, $error] = $inFiber($call);
        $t->assertSame("{$client}: {$step} went ahead: {$error}", [$result, $error], [$expected, '']);
    }
    $t->assertTrue(
        "{$client}: all while the holder still had both connections",
        !($sharedState['shared_txn_released'] ?? false)
    );

    $sharedState['shared_txn_done'] = true;
    $body = oxphp_async_await($task)['body'];
    unset(
        $first,
        $second,
        $begin,
        $rollBack,
        $steps,
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_conn2'],
        $sharedState['shared_txn_parked']
    );

    // 5 reached the server inside this request's transaction and went with its
    // rollback, so the holder finds only its own row.
    $t->assertContains("{$client}: the first connection holds only the holder's row", $body, 'shared-txn-done: rows:1 after:1');
}

$t->done();
