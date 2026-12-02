<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_mysqli_wait_gives_up_own_transaction_not_recorded_for_a_call_resumed_elsewhere', 'hooksdb');

// A call let through past the bound for the holder records, once it returns, the
// transaction its request has open on the connection as that request's own. A call
// suspended in a userland Fiber, and resumed by another request after its own has
// ended, has no request left to record it for: the holder's next call must go
// ahead at once, rather than wait for a request that is gone and then be refused.
// The Fiber is resumed by:
//
// 1. this request, which was running before the suspending one began;
// 2. a request that began after the suspending one ended.
//
// The suspending request begins its transaction in the Fiber, where the wait for
// the holder gives up at once, and the call that is suspended is a statement whose
// SQL suspends the Fiber while mysqli converts it to a string, before anything is
// sent (fixture_shared_mysqli_suspended_call.php).
set_time_limit(30);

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
$holder = static function (string $label) use ($t, $get, $waitFor, &$sharedState): mixed {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_done'],
        $sharedState['shared_txn_call'],
        $sharedState['shared_txn_called']
    );
    $task = $get('fixture_shared_txn_hold.php?client=mysqli&txn=0&count=0');
    $parked = $waitFor('shared_txn_parked', 3.0) ?? false;
    $t->assertTrue("{$label}: the holding request built its connection before this one woke", $parked);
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
// The suspending request, run to its end.
$suspend = static function (string $label) use ($t, $get, &$sharedState): bool {
    unset($sharedState['suspended_call'], $sharedState['suspended_call_resumed'], $sharedState['suspended_call_done']);
    $body = oxphp_async_await($get('fixture_shared_mysqli_suspended_call.php?do=suspend'));
    $suspended = str_contains($body, 'call-suspended');
    $t->assertTrue("{$label}: a request began a transaction, suspended its next call and ended: {$body}", $suspended);
    // The response is out before the request has quite ended.
    oxphp_usleep(300_000);

    return $suspended;
};
$holderGoesAhead = static function (string $label) use ($t, $holderCall): void {
    [$called, $took] = $holderCall('stat');
    $t->assertSame("{$label}: the holder's next call went ahead", $called, 'ok: true');
    $t->assertTrue(sprintf('%s: at once (%.2fs)', $label, $took), $took < 1.0);
};

$label = 'resumed by this request';
$task = $holder($label);
if ($task !== null) {
    if ($suspend($label)) {
        $fiber = $sharedState['suspended_call'];
        $fiber->resume();
        $t->assertSame(
            "{$label}: the call returned in it",
            $fiber->isTerminated() ? $fiber->getReturn() : 'not terminated',
            '1'
        );
        unset($fiber);
        $holderGoesAhead($label);
    }
    unset($sharedState['suspended_call']);
    $endHolder($label, $task);
}

$label = 'resumed by a request that began after the suspending one ended';
$task = $holder($label);
if ($task !== null) {
    if ($suspend($label)) {
        $resumer = $get('fixture_shared_mysqli_suspended_call.php?do=resume');
        $t->assertSame("{$label}: the call returned in it", $waitFor('suspended_call_resumed', 3.0), '1');
        $holderGoesAhead($label);
        $sharedState['suspended_call_done'] = true;
        $t->assertContains("{$label}: that request ended", oxphp_async_await($resumer), 'call-resumed');
    }
    unset($sharedState['suspended_call']);
    $endHolder($label, $task);
}
unset(
    $sharedState['shared_txn_parked'],
    $sharedState['shared_txn_released'],
    $sharedState['shared_txn_done'],
    $sharedState['suspended_call_resumed'],
    $sharedState['suspended_call_done']
);

$t->done();
