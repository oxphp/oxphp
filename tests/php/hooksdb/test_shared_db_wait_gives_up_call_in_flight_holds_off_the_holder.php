<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_db_wait_gives_up_call_in_flight_holds_off_the_holder', 'hooksdb');

// A call a request makes after its wait for the holder gave up holds the
// connection while it is partway through its query, so that what it opens is
// recorded as its own when it returns:
//
// 1. the holder's call made meanwhile waits for it rather than going to the client,
//    which would refuse it unsent, and is then refused past the bound, since the
//    call turned autocommit off;
// 2. the holder's request ending meanwhile leaves the record to be made, and the
//    next request's call on the connection is refused rather than run with
//    autocommit off.
//
// This request's call runs outside any userland fiber, so that it waits out the
// bound for the holder and is then parked on its reply, which SLEEP() holds back.
set_time_limit(60);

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
// All four runs take longer than the runner gives one request, so the suite asks
// for one client and one phase at a time; an unknown or missing value runs all.
$pick = static fn (string $key, array $all): array => in_array($_GET[$key] ?? null, $all, true) ? [$_GET[$key]] : $all;

foreach ($pick('client', ['pdo', 'mysqli']) as $client) {
    $pdo = $client === 'pdo';
    $run = static function (string $sql) use ($pdo, &$sharedState): array {
        try {
            $conn = $sharedState['shared_txn_conn'];

            return [$pdo ? $conn->exec($sql) : $conn->query($sql), ''];
        } catch (\Throwable $e) {
            return [null, get_class($e) . ': ' . str_replace("\n", ' ', $e->getMessage())];
        }
    };
    $wentAhead = [$pdo ? 0 : true, ''];

    foreach ($pick('phase', ['call', 'end']) as $phase) {
        $label = "{$client}, holder's {$phase} during the call";
        unset(
            $sharedState['shared_txn_conn'],
            $sharedState['shared_txn_parked'],
            $sharedState['shared_txn_released'],
            $sharedState['shared_txn_released_at'],
            $sharedState['shared_txn_done'],
            $sharedState['shared_txn_done_at'],
            $sharedState['shared_txn_call'],
            $sharedState['shared_txn_call_at'],
            $sharedState['shared_txn_call_started'],
            $sharedState['shared_txn_called'],
            $sharedState['shared_txn_called_in'],
            $sharedState['shared_txn_taking'],
            $sharedState['shared_txn_taken'],
            $sharedState['shared_txn_take_done']
        );
        $holder = $get("fixture_shared_txn_hold.php?client={$client}&txn=0&count=0");
        $parked = $waitFor('shared_txn_parked', 3.0) ?? false;
        $t->assertTrue("{$label}: the holding request built its connection before this one woke", $parked);
        if (!$parked) {
            $sharedState['shared_txn_done'] = true;
            oxphp_async_await($holder);
            continue;
        }

        // A second past the end of the wait, while SLEEP() holds the reply back.
        $start = microtime(true);
        if ($phase === 'call') {
            $sharedState['shared_txn_call'] = $pdo ? 'begin' : 'stat';
            $sharedState['shared_txn_call_at'] = $start + 3.0;
        } else {
            $sharedState['shared_txn_done_at'] = $start + 3.0;
        }
        $sent = $run('SET autocommit = 0, @ox_wait = SLEEP(2)');
        $returned = microtime(true);
        $t->assertSame("{$label}: this request's call went ahead: {$sent[1]}", $sent, $wentAhead);

        if ($phase === 'call') {
            $called = $waitFor('shared_txn_called', 5.0);
            $began = $sharedState['shared_txn_call_started'] ?? 0.0;
            $t->assertTrue(
                sprintf("%s: the holder's call came while this request's was partway (%.2fs in, %.2fs before it returned)", $label, $began - $start, $returned - $began),
                $began - $start >= 2.5 && $returned - $began >= 0.5
            );
            $t->assertContains("{$label}: the holder's call was refused", (string) $called, $refusal);
            $t->assertTrue(
                sprintf("%s: after waiting (%.2fs)", $label, $sharedState['shared_txn_called_in'] ?? 0.0),
                ($sharedState['shared_txn_called_in'] ?? 0.0) >= 1.5
            );

            $restored = $run('SET autocommit = 1');
            $t->assertSame("{$label}: this request turned autocommit back on: {$restored[1]}", $restored, $wentAhead);
            unset($sharedState['shared_txn_called']);
            $sharedState['shared_txn_call'] = $pdo ? 'begin' : 'stat';
            $called = $waitFor('shared_txn_called', 5.0);
            $t->assertSame("{$label}: then the holder's next call went ahead", $called, 'ok: true');
            $t->assertTrue(
                sprintf("%s: at once (%.2fs)", $label, $sharedState['shared_txn_called_in'] ?? 0.0),
                ($sharedState['shared_txn_called_in'] ?? 9.0) < 1.0
            );
            $sharedState['shared_txn_done'] = true;
            $t->assertContains("{$label}: the holder's request ended", oxphp_async_await($holder), 'shared-txn-done: not counted');
        } else {
            $t->assertContains("{$label}: the holder's request ended", oxphp_async_await($holder), 'shared-txn-done: not counted');
            $ended = $sharedState['shared_txn_released_at'] ?? INF;
            $t->assertTrue(
                sprintf("%s: while this request's call was partway (%.2fs before it returned)", $label, $returned - $ended),
                $returned - $ended >= 0.5
            );

            $other = $get('fixture_shared_txn_other.php?op=take');
            $taken = $waitFor('shared_txn_taken', 5.0);
            $t->assertContains("{$label}: the next request's call was refused", (string) $taken, $refusal);

            $restored = $run('SET autocommit = 1');
            $t->assertSame("{$label}: this request turned autocommit back on: {$restored[1]}", $restored, $wentAhead);
            $sharedState['shared_txn_take_done'] = true;
            oxphp_async_await($other);
        }
        unset($sharedState['shared_txn_conn']);
    }
}
unset(
    $sharedState['shared_txn_parked'],
    $sharedState['shared_txn_released'],
    $sharedState['shared_txn_released_at'],
    $sharedState['shared_txn_done'],
    $sharedState['shared_txn_done_at'],
    $sharedState['shared_txn_called'],
    $sharedState['shared_txn_called_in'],
    $sharedState['shared_txn_call_started'],
    $sharedState['shared_txn_taking'],
    $sharedState['shared_txn_taken'],
    $sharedState['shared_txn_take_done']
);

$t->done();
