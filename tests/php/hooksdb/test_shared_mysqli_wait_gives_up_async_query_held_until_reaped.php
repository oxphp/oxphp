<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_mysqli_wait_gives_up_async_query_held_until_reaped', 'hooksdb');

// A query a request sends with MYSQLI_ASYNC after its wait for the holder gave up
// holds the connection until it is reaped, and what the reply says decides what
// then: the holder's call made in between waits rather than going to the client,
// which would refuse it unsent, and
//
// 1. after a START TRANSACTION is refused past the bound, the transaction being
//    this request's own;
// 2. after a SELECT goes ahead as soon as the reply is reaped.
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
$waitFor = static function (string $key, float $seconds) use (&$sharedState): mixed {
    $deadline = microtime(true) + $seconds;
    while (!isset($sharedState[$key]) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }

    return $sharedState[$key] ?? null;
};
$refusal = 'has a transaction open on this database connection';

unset(
    $sharedState['shared_txn_conn'],
    $sharedState['shared_txn_parked'],
    $sharedState['shared_txn_released'],
    $sharedState['shared_txn_done'],
    $sharedState['shared_txn_call'],
    $sharedState['shared_txn_called']
);
$holder = $get('fixture_shared_txn_hold.php?client=mysqli&txn=0&count=0');
$parked = $waitFor('shared_txn_parked', 3.0) ?? false;
$t->assertTrue('the holding request built its connection before this one woke', $parked);
if ($parked) {
    $conn = $sharedState['shared_txn_conn'];
    foreach (['START TRANSACTION' => true, 'SELECT 1' => false] as $sql => $opens) {
        $label = $sql;
        [$result, $error] = $inFiber(static fn () => $conn->query($sql, MYSQLI_ASYNC));
        $t->assertSame("{$label}: this request sent it: {$error}", [$result, $error], [true, '']);

        unset($sharedState['shared_txn_called'], $sharedState['shared_txn_called_in'], $sharedState['shared_txn_call_started']);
        $sharedState['shared_txn_call'] = 'stat';
        oxphp_usleep(300_000);
        $reaped = microtime(true);
        [$result, $error] = $inFiber(static function () use ($conn) {
            $reply = $conn->reap_async_query();

            return $reply instanceof mysqli_result ? $reply->fetch_row()[0] : $reply;
        });
        $t->assertSame("{$label}: and reaped the reply: {$error}", [$result, $error], [$opens ? true : '1', '']);

        $called = (string) $waitFor('shared_txn_called', 5.0);
        $took = (float) ($sharedState['shared_txn_called_in'] ?? 9.0);
        $began = (float) ($sharedState['shared_txn_call_started'] ?? INF);
        $t->assertTrue(
            sprintf("%s: the holder's call came before the reply was reaped (%.2fs before)", $label, $reaped - $began),
            $reaped - $began >= 0.1
        );
        if ($opens) {
            $t->assertContains("{$label}: the holder's call was refused", $called, $refusal);
            $t->assertTrue(sprintf('%s: after waiting (%.2fs)', $label, $took), $took >= 1.5);
            [$result, $error] = $inFiber(static fn () => $conn->rollback());
            $t->assertSame("{$label}: this request rolled its transaction back: {$error}", [$result, $error], [true, '']);
        } else {
            $t->assertSame("{$label}: the holder's call went ahead", $called, 'ok: true');
            $t->assertTrue(sprintf('%s: once the reply was reaped (%.2fs)', $label, $took), $took < 1.0);
        }
    }
    unset($conn);
    $sharedState['shared_txn_done'] = true;
    $t->assertContains("the holder's request ended", oxphp_async_await($holder), 'shared-txn-done: not counted');
}
unset(
    $sharedState['shared_txn_conn'],
    $sharedState['shared_txn_parked'],
    $sharedState['shared_txn_released'],
    $sharedState['shared_txn_done'],
    $sharedState['shared_txn_called'],
    $sharedState['shared_txn_called_in'],
    $sharedState['shared_txn_call_started']
);

$t->done();
