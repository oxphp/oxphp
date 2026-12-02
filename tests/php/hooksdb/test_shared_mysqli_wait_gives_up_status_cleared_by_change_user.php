<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_mysqli_wait_gives_up_status_cleared_by_change_user', 'hooksdb');

// A mysqli connection whose server status flags are all clear is not taken for one
// with autocommit off when nothing has set them: after a change of user, which
// clears them until the next statement's reply, and on an object never connected.
// A call that gave up its wait for the holder:
//
// 1. goes ahead after the holder's change_user(), and still does once the
//    holder has made calls after it that read nothing and return false;
// 2. is not recorded as a transaction of its own when it is itself a
//    change_user(), so the holder's next call goes ahead at once;
// 3. after that, still counts a statement turning autocommit off as one, so the
//    holder's next call waits and is refused;
// 4. is refused once the holder, after its change_user(), turns autocommit off
//    through a prepared statement, whose reply no call on the connection object
//    reads;
// 5. on an object the holder never connected, gets mysqli's own error rather than
//    the refusal.
//
// Every call of this request's runs in a userland fiber, where the wait for the
// holder gives up at once.
set_time_limit(30);

$user = getenv('DB_USER') ?: 'appuser';
$pass = getenv('DB_PASS') ?: 'apppass';
$name = getenv('DB_NAME') ?: 'appdb';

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
// The holder's call, and how long it took.
$holderCall = static function (string $call) use (&$sharedState, $waitFor): array {
    unset($sharedState['shared_txn_called'], $sharedState['shared_txn_called_in']);
    $sharedState['shared_txn_call'] = $call;

    return [(string) $waitFor('shared_txn_called', 5.0), (float) ($sharedState['shared_txn_called_in'] ?? 9.0)];
};
$holder = static function (string $client) use ($t, $get, $waitFor, &$sharedState): mixed {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_done'],
        $sharedState['shared_txn_call'],
        $sharedState['shared_txn_called']
    );
    $task = $get("fixture_shared_txn_hold.php?client={$client}&txn=0&count=0");
    $parked = $waitFor('shared_txn_parked', 3.0) ?? false;
    $t->assertTrue("{$client}: the holding request built its connection before this one woke", $parked);
    if (!$parked) {
        $sharedState['shared_txn_done'] = true;
        oxphp_async_await($task);

        return null;
    }

    return $task;
};
$endHolder = static function (string $label, mixed $task) use ($t, &$sharedState): void {
    $sharedState['shared_txn_done'] = true;
    $t->assertContains("{$label}: the holder's request ended", oxphp_async_await($task), 'shared-txn-done: not counted');
    unset($sharedState['shared_txn_conn']);
};
$refusal = 'has a transaction open on this database connection';

$task = $holder('mysqli');
if ($task !== null) {
    $conn = $sharedState['shared_txn_conn'];

    $label = "after the holder's change_user()";
    $t->assertSame("{$label}: the holder changed user", $holderCall('change_user')[0], 'ok: true');
    [$result, $error] = $inFiber(static fn () => $conn->query('SELECT 1')->fetch_row()[0] ?? null);
    $t->assertSame("{$label}: this request's statement went ahead: {$error}", [$result, $error], ['1', '']);

    $label = "calls of the holder's that read nothing after its change_user()";
    $t->assertSame("{$label}: the holder changed user", $holderCall('change_user')[0], 'ok: true');
    $t->assertSame("{$label}: then made them", $holderCall('empty')[0], 'ok: true');
    [$result, $error] = $inFiber(static fn () => $conn->query('SELECT 1')->fetch_row()[0] ?? null);
    $t->assertSame("{$label}: this request's statement went ahead: {$error}", [$result, $error], ['1', '']);

    $label = "this request's change_user()";
    [$result, $error] = $inFiber(static fn () => $conn->change_user($user, $pass, $name));
    $t->assertSame("{$label}: went ahead: {$error}", [$result, $error], [true, '']);
    [$called, $took] = $holderCall('stat');
    $t->assertSame("{$label}: the holder's next call went ahead", $called, 'ok: true');
    $t->assertTrue(sprintf('%s: at once (%.2fs)', $label, $took), $took < 1.0);

    $label = 'autocommit off after a change of user';
    [$result, $error] = $inFiber(static fn () => $conn->query('SET autocommit = 0'));
    $t->assertSame("{$label}: this request's statement went ahead: {$error}", [$result, $error], [true, '']);
    [$called, $took] = $holderCall('stat');
    $t->assertContains("{$label}: the holder's next call was refused", $called, $refusal);
    $t->assertTrue(sprintf('%s: after waiting (%.2fs)', $label, $took), $took >= 1.5);
    [$result, $error] = $inFiber(static fn () => $conn->query('SET autocommit = 1'));
    $t->assertSame("{$label}: this request turned it back on: {$error}", [$result, $error], [true, '']);
    [$called, $took] = $holderCall('stat');
    $t->assertSame("{$label}: then the holder's next call went ahead", $called, 'ok: true');
    $t->assertTrue(sprintf('%s: at once (%.2fs)', $label, $took), $took < 1.0);

    $label = "autocommit off through the holder's prepared statement after its change_user()";
    $t->assertSame("{$label}: the holder changed user", $holderCall('change_user')[0], 'ok: true');
    $t->assertSame("{$label}: then turned autocommit off", $holderCall('stmt_autocommit_off')[0], 'ok: true');
    [$result, $error] = $inFiber(static fn () => $conn->query('SELECT 1')->fetch_row()[0] ?? null);
    $t->assertContains("{$label}: this request's statement was refused", $error, $refusal);

    unset($conn);
    $endHolder('mysqli', $task);
}

$task = $holder('mysqli-init');
if ($task !== null) {
    $label = 'an object never connected';
    $conn = $sharedState['shared_txn_conn'];
    [$result, $error] = $inFiber(static fn () => $conn->query('SELECT 1'));
    $t->assertContains("{$label}: this request's call got mysqli's own error", $error, 'not fully initialized');
    unset($conn);
    $endHolder('mysqli-init', $task);
}
unset($sharedState['shared_txn_parked'], $sharedState['shared_txn_released'], $sharedState['shared_txn_done']);

$t->done();
