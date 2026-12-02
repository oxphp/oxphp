<?php

declare(strict_types=1);

// The holder for the tests where another request's call on a connection this
// request holds stops waiting for it. The connection is one object kept in the
// worker's shared state, the way a framework keeps its database connection for
// the life of the worker, and this request is parked on something other than the
// database while it holds it — between two statements, where a statement from
// another request reaches the server rather than being refused by the client.
//
// ?client=mysqli holds a mysqli connection instead of a PDO one, ?client=
// pdo-persistent a persistent PDO one, whose pool key it puts in shared_txn_key,
// and ?txn=0 holds the connection with no transaction open. ?autocommit=0 then
// turns autocommit off, with no statement after it, so that the server has no
// transaction open yet and the next statement sent opens one. ?begin=sql begins
// the PDO transaction with a START TRANSACTION statement rather than
// beginTransaction(), so that only the server, and not the flag PDO keeps for
// itself, says one is open. The PDO connection runs in ERRMODE_SILENT, so that a
// refusal which went by the error mode would come back as a quiet false rather
// than an exception. Setting shared_txn_reopen while this request waits has it
// set shared_txn_reopening, begin a transaction and insert 3 in it, and say so in
// shared_txn_reopened. ?conns=2 also holds a second connection of the same
// client, with no transaction open on it, as shared_txn_conn2. ?stmt=1 (PDO)
// prepares START TRANSACTION and INSERT 3 before it parks, and setting
// shared_txn_stmt_begin has it run the two, which begins its transaction with no
// call on the connection object, and say so in shared_txn_stmt_begun. Setting
// shared_txn_call has it make one call on the connection — begin for
// beginTransaction(), stat for mysqli's stat(), change_user for mysqli's
// change_user() to the same user, empty for mysqli's store_result(),
// next_result() and reap_async_query() with nothing to read, each returning false,
// stmt_autocommit_off for SET autocommit = 0 through a mysqli prepared statement,
// whose reply no call on the connection object reads
// — and put what came of it in shared_txn_called,
// when it started in shared_txn_call_started and how long it took in
// shared_txn_called_in; with shared_txn_call_at set as well, not before that
// time. shared_txn_done_at ends the wait at that time, as shared_txn_done does at
// once, and the end of the wait goes in shared_txn_released_at. ?count=0 ends the
// request without the count below, so that its last call on the connection is
// whatever it made before.
//
// ?client=mysqli-init holds a mysqli object it never connected, which its one
// call — a stat() that fails — makes this request's, and ends without a count.
$client = $_GET['client'] ?? 'pdo';
// The warnings of a call that reads nothing, kept from the handler a test request
// leaves on the thread, which would turn them into exceptions.
$quiet = static function (callable $call): mixed {
    set_error_handler(static fn (): bool => true);
    try {
        return $call();
    } finally {
        restore_error_handler();
    }
};
$txn = ($_GET['txn'] ?? '1') !== '0';
$sqlBegin = ($_GET['begin'] ?? '') === 'sql';
$second = ($_GET['conns'] ?? '1') === '2';
$stmts = ($_GET['stmt'] ?? '0') === '1';
$count = ($_GET['count'] ?? '1') !== '0';
$autocommitOff = ($_GET['autocommit'] ?? '1') === '0';

try {
    $host = getenv('DB_MYSQL_HOST') ?: 'hooksdb-mysql';
    $name = getenv('DB_NAME') ?: 'appdb';
    $user = getenv('DB_USER') ?: 'appuser';
    $pass = getenv('DB_PASS') ?: 'apppass';

    if ($client === 'mysqli-init') {
        $conn = mysqli_init();
        try {
            $conn->stat();
        } catch (\Throwable) {
        }
        $sharedState['shared_txn_conn'] = $conn;
        $sharedState['shared_txn_parked'] = true;
        $deadline = microtime(true) + 15.0;
        while (!($sharedState['shared_txn_done'] ?? false) && microtime(true) < $deadline) {
            oxphp_usleep(20_000);
        }
        $sharedState['shared_txn_released'] = true;
        echo 'shared-txn-done: not counted';
        return;
    }
    if ($client === 'mysqli') {
        $conn = new mysqli($host, $user, $pass, $name, 3306);
        $run = static fn (string $sql) => $conn->query($sql);
        $one = static fn (string $sql): string => (string) $conn->query($sql)->fetch_row()[0];
        $begin = static fn () => $conn->begin_transaction();
        $end = static fn () => $conn->rollback();
    } else {
        // A pool entry of its own each time, so the temporary table below is
        // never one an earlier request left on a pooled connection.
        $key = 'shared-txn-' . bin2hex(random_bytes(4));
        $conn = new PDO("mysql:host={$host};port=3306;dbname={$name}", $user, $pass, [
            PDO::ATTR_ERRMODE => PDO::ERRMODE_SILENT,
        ] + ($client === 'pdo-persistent' ? [PDO::ATTR_PERSISTENT => $key] : []));
        if ($client === 'pdo-persistent') {
            $sharedState['shared_txn_key'] = $key;
        }
        $must = static fn (mixed $r) => $r !== false
            ? $r
            : throw new RuntimeException(implode(' ', $conn->errorInfo()));
        $run = static fn (string $sql) => $must($conn->exec($sql));
        $one = static fn (string $sql): string => (string) $must($conn->query($sql))->fetchColumn();
        $begin = $sqlBegin
            ? static fn () => $run('START TRANSACTION')
            : static fn () => $must($conn->beginTransaction());
        $end = $sqlBegin
            ? static fn () => $run('ROLLBACK')
            : static fn () => $must($conn->rollBack());
    }

    // Private to this connection, so nothing another test does can add to it, and
    // seen by every request using the connection, so it is where another request's
    // statement shows up if it reaches the server.
    $run('CREATE TEMPORARY TABLE ox_shared_txn (n INT) ENGINE=InnoDB');
    if ($txn) {
        $begin();
    }
    $run('INSERT INTO ox_shared_txn VALUES (1)');
    if ($autocommitOff) {
        $client === 'mysqli' ? $conn->autocommit(false) : $must($conn->setAttribute(PDO::ATTR_AUTOCOMMIT, false));
    }

    if ($stmts) {
        // Emulated, as pdo_mysql prepares by default, so each runs as one query.
        $stmtBegin = $must($conn->prepare('START TRANSACTION'));
        $stmtInsert = $must($conn->prepare('INSERT INTO ox_shared_txn VALUES (3)'));
    }

    $sharedState['shared_txn_conn'] = $conn;
    if ($second) {
        $conn2 = $client === 'mysqli'
            ? new mysqli($host, $user, $pass, $name, 3306)
            : new PDO("mysql:host={$host};port=3306;dbname={$name}", $user, $pass, [
                PDO::ATTR_ERRMODE => PDO::ERRMODE_SILENT,
            ]);
        // A call of this request's on it, so that this request holds it too.
        if ($conn2->query('SELECT 1') === false) {
            throw new RuntimeException('SELECT 1 on the second connection failed');
        }
        $sharedState['shared_txn_conn2'] = $conn2;
    }
    $sharedState['shared_txn_parked'] = true;

    // Until the other side says it is done, rather than for a fixed time it ought
    // to have taken: a loaded host outrunning a fixed sleep would end this request's
    // transaction before anything had happened to it.
    $deadline = microtime(true) + 15.0;
    while (!($sharedState['shared_txn_done'] ?? false) && microtime(true) < $deadline
        && microtime(true) < ($sharedState['shared_txn_done_at'] ?? INF)) {
        if (!$txn && ($sharedState['shared_txn_reopen'] ?? false)) {
            $sharedState['shared_txn_reopening'] = true;
            $begin();
            $txn = true;
            $run('INSERT INTO ox_shared_txn VALUES (3)');
            unset($sharedState['shared_txn_reopen']);
            $sharedState['shared_txn_reopened'] = true;
        }
        if ($stmts && !$txn && ($sharedState['shared_txn_stmt_begin'] ?? false)) {
            $must($stmtBegin->execute());
            $must($stmtInsert->execute());
            $txn = true;
            unset($sharedState['shared_txn_stmt_begin']);
            $sharedState['shared_txn_stmt_begun'] = true;
        }
        if (($call = $sharedState['shared_txn_call'] ?? null) !== null
            && microtime(true) >= ($sharedState['shared_txn_call_at'] ?? 0.0)) {
            unset($sharedState['shared_txn_call'], $sharedState['shared_txn_call_at']);
            $started = microtime(true);
            $sharedState['shared_txn_call_started'] = $started;
            try {
                $result = match ($call) {
                    'begin' => $conn->beginTransaction(),
                    'stat' => $conn->stat(),
                    'change_user' => $conn->change_user($user, $pass, $name),
                    'empty' => $quiet(static fn () => [
                        $conn->store_result(), $conn->next_result(), $conn->reap_async_query(),
                    ]) === [false, false, false],
                    'stmt_autocommit_off' => $conn->prepare('SET autocommit = 0')->execute(),
                };
                $txn = $txn || ($call === 'begin' && $result === true);
                $outcome = 'ok: ' . var_export($result !== false, true);
            } catch (\Throwable $e) {
                $outcome = 'threw: ' . get_class($e) . ': ' . $e->getMessage();
            }
            $sharedState['shared_txn_called_in'] = microtime(true) - $started;
            $sharedState['shared_txn_called'] = $outcome;
        }
        oxphp_usleep(20_000);
    }

    // The other end of the window: past this line the transaction is about to end,
    // and a statement that arrives after it proves nothing.
    $sharedState['shared_txn_released_at'] = microtime(true);
    $sharedState['shared_txn_released'] = true;
    if (!$count) {
        echo 'shared-txn-done: not counted';
        return;
    }

    $rows = $one('SELECT COALESCE(GROUP_CONCAT(n ORDER BY n), \'\') FROM ox_shared_txn');
    if ($txn) {
        $end();
    } elseif ($autocommitOff) {
        // PDO's rollBack() refuses while the server reports no transaction open,
        // and a statement sent while this request waited would have opened one.
        $run('ROLLBACK');
    }
    // Zero after a rollback says the rows counted above were inside the transaction,
    // which was therefore still open when the other request made its calls.
    $after = $one('SELECT COUNT(*) FROM ox_shared_txn');

    echo "shared-txn-done: rows:{$rows} after:{$after}";
} catch (\Throwable $e) {
    echo 'shared-txn-failed:' . str_replace("\n", ' ', $e->getMessage());
}
