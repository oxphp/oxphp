<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('persistent_dtor_keeps_a_transaction_begun_past_the_bound', 'hooksdb');

// A transaction a request began on a pooled connection after its wait for the
// holder gave up is its own, and dropping a PDO object of another request's on
// that connection must not roll it back. The holder's object is dropped here once
// the holder's request has ended, the way a worker drops what an earlier request
// left in a service container:
//
// 1. while this request has an object of its own on the connection — the rollback
//    PDO's destructor holds back while other objects share the handle, and which
//    is sent for it on a connection a request has left;
// 2. while it has none, and goes on with the transaction through the dropped
//    object — the rollback PDO's destructor sends itself. This request then takes
//    the connection back with an object of its own to commit.
//
// Either way the connection stays held for the transaction: another request that
// builds an object on the same pool key must have its statement refused rather
// than run inside it.
//
// Once the holder's request has ended and its object is gone, dropping one of this
// request's own objects must not roll the transaction back either, while this
// request still has another object on the connection to go on with:
//
// 3. one built by this request, with no call on the connection since the holder's
//    request ended;
// 4. the holder's, through which this request made a call after the holder's
//    request ended.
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
    // The response is out before the request has quite ended.
    oxphp_usleep(200_000);
};
$opts = static fn (string $key): array => [PDO::ATTR_ERRMODE => PDO::ERRMODE_SILENT, PDO::ATTR_PERSISTENT => $key];
$rows = static fn (PDO $pdo): string => (string) ($pdo->query('SELECT GROUP_CONCAT(n ORDER BY n) FROM ox_shared_txn') ?: throw new RuntimeException(implode(' ', $pdo->errorInfo())))->fetchColumn();
$intruder = static function (string $label, string $key) use ($t): void {
    $body = oxphp_async_await(oxphp_async(function () use ($key): string {
        $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
        if ($sock === false) {
            return "connect failed: {$errstr} ({$errno})";
        }
        stream_set_timeout($sock, 20);
        fwrite($sock, "GET /tests/hooksdb/fixture_shared_txn_other.php?op=build-insert&key={$key} HTTP/1.0\r\n"
            . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
        $body = (string) stream_get_contents($sock);
        fclose($sock);

        return $body;
    }));
    $t->assertContains("{$label}: another request's statement on the connection was refused", $body, 'has a transaction open on this database connection');
};

// 1. An object of this request's own beside the dropped one.
$label = 'beside its own object';
$held = $holder($label);
if ($held !== null) {
    [$task, $key] = $held;
    $mine = new PDO($dsn, $user, $pass, $opts($key));
    [$result, $error] = $inFiber(static fn () => $mine->beginTransaction());
    $t->assertSame("{$label}: this request began a transaction of its own: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber(static fn () => $mine->exec('INSERT INTO ox_shared_txn VALUES (5)'));
    $t->assertSame("{$label}: and a statement in it went ahead: {$error}", [$result, $error], [1, '']);

    $endHolder($label, $task);
    unset($sharedState['shared_txn_conn']);
    $intruder($label, $key);

    [$result, $error] = $inFiber(static fn () => $mine->commit());
    $t->assertSame("{$label}: its commit went ahead after the holder's object was dropped: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber(static fn () => $rows($mine));
    $t->assertSame("{$label}: and kept its row: {$error}", [$result, $error], ['1,5', '']);
    unset($mine);
}

// 2. Only the dropped object.
$label = 'through the dropped object';
$held = $holder($label);
if ($held !== null) {
    [$task, $key] = $held;
    [$result, $error] = $inFiber(function () use (&$sharedState) {
        return $sharedState['shared_txn_conn']->beginTransaction();
    });
    $t->assertSame("{$label}: this request began a transaction of its own: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber(function () use (&$sharedState) {
        return $sharedState['shared_txn_conn']->exec('INSERT INTO ox_shared_txn VALUES (5)');
    });
    $t->assertSame("{$label}: and a statement in it went ahead: {$error}", [$result, $error], [1, '']);

    $endHolder($label, $task);
    unset($sharedState['shared_txn_conn']);

    $again = new PDO($dsn, $user, $pass, $opts($key));
    [$result, $error] = $inFiber(static fn () => $again->inTransaction());
    $t->assertSame("{$label}: the transaction was still open when this request took the connection back: {$error}", [$result, $error], [true, '']);
    $intruder($label, $key);
    [$result, $error] = $inFiber(static fn () => $again->commit());
    $t->assertSame("{$label}: and its commit went ahead: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber(static fn () => $rows($again));
    $t->assertSame("{$label}: keeping its row: {$error}", [$result, $error], ['1,5', '']);
    unset($again);
}
// 3. Two objects of this request's own, one of them dropped.
$label = 'one of two own objects dropped';
$held = $holder($label);
if ($held !== null) {
    [$task, $key] = $held;
    $mine = new PDO($dsn, $user, $pass, $opts($key));
    $spare = new PDO($dsn, $user, $pass, $opts($key));
    [$result, $error] = $inFiber(static fn () => $mine->beginTransaction());
    $t->assertSame("{$label}: this request began a transaction of its own: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber(static fn () => $mine->exec('INSERT INTO ox_shared_txn VALUES (5)'));
    $t->assertSame("{$label}: and a statement in it went ahead: {$error}", [$result, $error], [1, '']);

    $endHolder($label, $task);
    unset($sharedState['shared_txn_conn'], $spare);

    [$result, $error] = $inFiber(static fn () => $mine->commit());
    $t->assertSame("{$label}: its commit went ahead after the other was dropped: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber(static fn () => $rows($mine));
    $t->assertSame("{$label}: and kept its row: {$error}", [$result, $error], ['1,5', '']);
    unset($mine);
}

// 4. The holder's object, used after the holder's request ended, beside a dropped
//    object of this request's own.
$label = "own object dropped beside the holder's";
$held = $holder($label);
if ($held !== null) {
    [$task, $key] = $held;
    $spare = new PDO($dsn, $user, $pass, $opts($key));
    [$result, $error] = $inFiber(function () use (&$sharedState) {
        return $sharedState['shared_txn_conn']->beginTransaction();
    });
    $t->assertSame("{$label}: this request began a transaction of its own: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber(function () use (&$sharedState) {
        return $sharedState['shared_txn_conn']->exec('INSERT INTO ox_shared_txn VALUES (5)');
    });
    $t->assertSame("{$label}: and a statement in it went ahead: {$error}", [$result, $error], [1, '']);

    $endHolder($label, $task);
    [$result, $error] = $inFiber(function () use (&$sharedState) {
        return $sharedState['shared_txn_conn']->exec('INSERT INTO ox_shared_txn VALUES (6)');
    });
    $t->assertSame("{$label}: a statement after the holder's request ended went ahead: {$error}", [$result, $error], [1, '']);
    unset($spare);

    [$result, $error] = $inFiber(function () use (&$sharedState) {
        return $sharedState['shared_txn_conn']->commit();
    });
    $t->assertSame("{$label}: its commit went ahead after its own object was dropped: {$error}", [$result, $error], [true, '']);
    [$result, $error] = $inFiber(static fn () => $rows($sharedState['shared_txn_conn']));
    $t->assertSame("{$label}: and kept its rows: {$error}", [$result, $error], ['1,5,6', '']);
    unset($sharedState['shared_txn_conn']);
}
unset($sharedState['shared_txn_parked'], $sharedState['shared_txn_key']);

$t->done();
