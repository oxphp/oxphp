<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('persistent_dtor_rolls_back_the_callers_own_transaction_while_another_holds', 'hooksdb');

// A transaction a request began on a pooled connection after its wait for the
// holder gave up is its own, and dropping its last object on the connection rolls
// that transaction back, as PDO does for a script's last object, while the holder's
// request still holds the connection as well:
//
// 1. its only object, dropped as an exception leaves the function that built it;
// 2. but not one of its own objects when it began the transaction through the
//    holder's object, through which it can go on with it.
//
// Every call of this request's on the connection runs in a userland fiber, where
// the wait for the holder gives up at once. Its objects are built with the
// holder's options, which is what lets a constructor share a pooled connection
// another request is using.
set_time_limit(30);

$dsn = 'mysql:host=' . (getenv('DB_MYSQL_HOST') ?: 'hooksdb-mysql')
    . ';port=3306;dbname=' . (getenv('DB_NAME') ?: 'appdb');
$user = getenv('DB_USER') ?: 'appuser';
$pass = getenv('DB_PASS') ?: 'apppass';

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
// A holder that builds a connection on a pool key of its own, makes two calls on
// it with no transaction open, and ends its request when told to, leaving its
// object in shared state.
$holder = static function (string $label) use ($t, &$sharedState): ?array {
    unset(
        $sharedState['shared_txn_conn'],
        $sharedState['shared_txn_key'],
        $sharedState['shared_txn_parked'],
        $sharedState['shared_txn_released'],
        $sharedState['shared_txn_done']
    );
    $task = oxphp_async(function (): string {
        $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
        if ($sock === false) {
            return "connect failed: {$errstr} ({$errno})";
        }
        stream_set_timeout($sock, 20);
        fwrite($sock, "GET /tests/hooksdb/fixture_shared_txn_hold.php?client=pdo-persistent&txn=0&count=0 HTTP/1.0\r\n"
            . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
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
        oxphp_async_await($task);

        return null;
    }
    return [$task, $sharedState['shared_txn_key']];
};
$endHolder = static function (string $label, mixed $task) use ($t, &$sharedState): void {
    $sharedState['shared_txn_done'] = true;
    $t->assertContains("{$label}: the holder's request ended", oxphp_async_await($task), 'shared-txn-done: not counted');
    unset($sharedState['shared_txn_conn']);
    // The response is out before the request has quite ended.
    oxphp_usleep(200_000);
};
$stillHeld = static function (string $label) use ($t, &$sharedState): void {
    $t->assertTrue("{$label}: the holder's request still held the connection", !($sharedState['shared_txn_released'] ?? false));
};
$opts = static fn (string $key): array => [PDO::ATTR_ERRMODE => PDO::ERRMODE_SILENT, PDO::ATTR_PERSISTENT => $key];
$rows = static fn (PDO $pdo): string => (string) ($pdo->query('SELECT GROUP_CONCAT(n ORDER BY n) FROM ox_shared_txn') ?: throw new RuntimeException(implode(' ', $pdo->errorInfo())))->fetchColumn();

// 1. Its only object.
$label = 'its only object';
$held = $holder($label);
if ($held !== null) {
    [$task, $key] = $held;
    [, $error] = $inFiber(static function () use ($dsn, $user, $pass, $opts, $key): never {
        $mine = new PDO($dsn, $user, $pass, $opts($key));
        $mine->beginTransaction() || throw new RuntimeException('beginTransaction: ' . implode(' ', $mine->errorInfo()));
        $mine->exec('INSERT INTO ox_shared_txn VALUES (5)') === 1 || throw new RuntimeException('INSERT: ' . implode(' ', $mine->errorInfo()));
        throw new RuntimeException('failed after its insert');
    });
    $t->assertContains("{$label}: this request began a transaction of its own and inserted in it", $error, 'RuntimeException: failed after its insert');

    [$result, $error] = $inFiber(static fn () => $sharedState['shared_txn_conn']->inTransaction());
    $t->assertSame("{$label}: no transaction was open once the object was gone: {$error}", [$result, $error], [false, '']);
    [$result, $error] = $inFiber(static fn () => $rows($sharedState['shared_txn_conn']));
    $t->assertSame("{$label}: and its row went with it: {$error}", [$result, $error], ['1', '']);
    $stillHeld($label);
    $endHolder($label, $task);
}

// 2. One of its own objects, beside the holder's it began the transaction through.
$label = "own object dropped beside the holder's";
$held = $holder($label);
if ($held !== null) {
    [$task, $key] = $held;
    [$mine, $error] = $inFiber(static fn () => new PDO($dsn, $user, $pass, $opts($key)));
    $t->assertSame("{$label}: this request built an object of its own", $error, '');
    [$result, $error] = $inFiber(static fn () => $sharedState['shared_txn_conn']->beginTransaction());
    $t->assertSame("{$label}: this request began a transaction of its own: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber(static fn () => $sharedState['shared_txn_conn']->exec('INSERT INTO ox_shared_txn VALUES (5)'));
    $t->assertSame("{$label}: and a statement in it went ahead: {$error}", [$result, $error], [1, '']);

    unset($mine);
    [$result, $error] = $inFiber(static fn () => $rows($sharedState['shared_txn_conn']));
    $t->assertSame("{$label}: the transaction stayed open with its row: {$error}", [$result, $error], ['1,5', '']);
    $stillHeld($label);
    [$result, $error] = $inFiber(static fn () => $sharedState['shared_txn_conn']->rollBack());
    $t->assertSame("{$label}: and this request rolled it back itself: {$error}", [$result, $error], [true, '']);
    $endHolder($label, $task);
}
unset($sharedState['shared_txn_parked'], $sharedState['shared_txn_released'], $sharedState['shared_txn_done'], $sharedState['shared_txn_key']);

$t->done();
