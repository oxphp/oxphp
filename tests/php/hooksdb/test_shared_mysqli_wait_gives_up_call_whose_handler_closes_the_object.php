<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('shared_mysqli_wait_gives_up_call_whose_handler_closes_the_object', 'hooksdb');

// A mysqli call that gave up its wait for the holder and fails, reporting the
// failure as a warning whose error handler closes the object, returns false, as
// mysqli's own does: what the hook reads once the call has returned must not raise
// the Error a closed object raises when asked for its connection. The call is:
//
// 1. one let through past the bound, with no transaction open;
// 2. one inside a transaction this request began after the same wait.
//
// Every call of this request's on the connection runs in a userland fiber, where
// the wait for the holder gives up at once.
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
$holder = static function (string $label) use ($t, $get, &$sharedState): mixed {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_done']
    );
    $task = $get('fixture_shared_txn_hold.php?client=mysqli&txn=0&count=0');
    $deadline = microtime(true) + 3.0;
    while (!($sharedState['shared_txn_parked'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    $parked = $sharedState['shared_txn_parked'] ?? false;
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
// A statement that fails, reported as a warning, whose handler closes the object.
$failAndClose = static function (mysqli $conn) use ($inFiber): array {
    mysqli_report(MYSQLI_REPORT_ERROR);
    set_error_handler(static function () use ($conn): bool {
        $conn->close();

        return true;
    });
    try {
        return $inFiber(static fn () => $conn->query('SELECT * FROM ox_no_such_table'));
    } finally {
        restore_error_handler();
        // The mode is the thread's: put back for whatever runs on it next.
        mysqli_report(MYSQLI_REPORT_ERROR | MYSQLI_REPORT_STRICT);
    }
};
$check = static function (string $label, mysqli $conn) use ($t, $inFiber, $failAndClose): void {
    [$result, $error] = $failAndClose($conn);
    $t->assertSame("{$label}: the failing statement returned false: {$error}", [$result, $error], [false, '']);
    [, $error] = $inFiber(static fn () => $conn->stat());
    $t->assertContains("{$label}: and its handler closed the object", $error, 'already closed');
};

$label = 'let through past the bound';
$task = $holder($label);
if ($task !== null) {
    $check($label, $sharedState['shared_txn_conn']);
    $endHolder($label, $task);
}

$label = "inside this request's own transaction";
$task = $holder($label);
if ($task !== null) {
    $conn = $sharedState['shared_txn_conn'];
    [$result, $error] = $inFiber(static fn () => $conn->begin_transaction());
    $t->assertSame("{$label}: this request began it: {$error}", [$result, $error], [true, '']);
    $check($label, $conn);
    unset($conn);
    $endHolder($label, $task);
}
unset($sharedState['shared_txn_parked'], $sharedState['shared_txn_released'], $sharedState['shared_txn_done']);

$t->done();
