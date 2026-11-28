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
// pdo-persistent a persistent PDO one, and ?txn=0 holds the connection with no
// transaction open. ?begin=sql begins the PDO transaction with a START TRANSACTION
// statement rather than beginTransaction(), so that only the server, and not the
// flag PDO keeps for itself, says one is open. The PDO connection runs in ERRMODE_SILENT, so that a refusal
// which went by the error mode would come back as a quiet false rather than an
// exception. Setting shared_txn_reopen while this request waits has it begin a
// transaction then and insert 3 in it, and say so in shared_txn_reopened. ?conns=2
// also holds a second connection of the same client, with no transaction open on
// it, as shared_txn_conn2. ?stmt=1 (PDO) prepares START TRANSACTION and INSERT 3
// before it parks, and setting shared_txn_stmt_begin has it run the two, which
// begins its transaction with no call on the connection object, and say so in
// shared_txn_stmt_begun. Setting shared_txn_call has it make one call on the
// connection and put what came of it in shared_txn_called: begin, lastid or stat
// for beginTransaction(), lastInsertId() or mysqli's stat(); badquery for a query()
// the server rejects; multi (PDO) for an exec() of START TRANSACTION, INSERT 3 and
// a statement the server rejects; ctor (PDO) for a query() of START TRANSACTION and
// INSERT 3 whose statement class throws from its constructor. The last three
// throw: PDO is switched to ERRMODE_EXCEPTION for them, and mysqli reports
// strictly. ?count=0 ends the request without the count below, so that its last
// call on the connection is whatever it made before.
$client = $_GET['client'] ?? 'pdo';
$txn = ($_GET['txn'] ?? '1') !== '0';
$sqlBegin = ($_GET['begin'] ?? '') === 'sql';
$second = ($_GET['conns'] ?? '1') === '2';
$stmts = ($_GET['stmt'] ?? '0') === '1';
$count = ($_GET['count'] ?? '1') !== '0';

if (!class_exists('OxSharedTxnThrowingStatement', false)) {
    final class OxSharedTxnThrowingStatement extends PDOStatement
    {
        protected function __construct()
        {
            throw new RuntimeException('statement constructor refused');
        }
    }
}

try {
    $host = getenv('DB_MYSQL_HOST') ?: 'hooksdb-mysql';
    $name = getenv('DB_NAME') ?: 'appdb';
    $user = getenv('DB_USER') ?: 'appuser';
    $pass = getenv('DB_PASS') ?: 'apppass';

    if ($client === 'mysqli') {
        $conn = new mysqli($host, $user, $pass, $name, 3306);
        $run = static fn (string $sql) => $conn->query($sql);
        $one = static fn (string $sql): string => (string) $conn->query($sql)->fetch_row()[0];
        $begin = static fn () => $conn->begin_transaction();
        $end = static fn () => $conn->rollback();
    } else {
        // A pool entry of its own each time, so the temporary table below is
        // never one an earlier request left on a pooled connection.
        $conn = new PDO("mysql:host={$host};port=3306;dbname={$name}", $user, $pass, [
            PDO::ATTR_ERRMODE => PDO::ERRMODE_SILENT,
        ] + ($client === 'pdo-persistent'
            ? [PDO::ATTR_PERSISTENT => 'shared-txn-' . bin2hex(random_bytes(4))]
            : []));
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
    while (!($sharedState['shared_txn_done'] ?? false) && microtime(true) < $deadline) {
        if (!$txn && ($sharedState['shared_txn_reopen'] ?? false)) {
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
        if (($call = $sharedState['shared_txn_call'] ?? null) !== null) {
            unset($sharedState['shared_txn_call']);
            // Both begin this request's transaction before they throw.
            $txn = $txn || $call === 'multi' || $call === 'ctor';
            $throwing = static function (callable $make) use ($conn, $client): mixed {
                if ($client === 'mysqli') {
                    return $make();
                }
                $conn->setAttribute(PDO::ATTR_ERRMODE, PDO::ERRMODE_EXCEPTION);
                try {
                    return $make();
                } finally {
                    $conn->setAttribute(PDO::ATTR_ERRMODE, PDO::ERRMODE_SILENT);
                    $conn->setAttribute(PDO::ATTR_STATEMENT_CLASS, [PDOStatement::class]);
                }
            };
            try {
                $result = match ($call) {
                    'begin' => $conn->beginTransaction(),
                    'lastid' => $conn->lastInsertId(),
                    'stat' => $conn->stat(),
                    'badquery' => $throwing(static fn () => $conn->query('INSERT INTO ox_shared_txn_absent VALUES (9)')),
                    'multi' => $throwing(static fn () => $conn->exec(
                        'START TRANSACTION; INSERT INTO ox_shared_txn VALUES (3); INSERT INTO ox_shared_txn_absent VALUES (9)'
                    )),
                    'ctor' => $throwing(static function () use ($conn) {
                        $conn->setAttribute(PDO::ATTR_STATEMENT_CLASS, [OxSharedTxnThrowingStatement::class]);

                        return $conn->query('START TRANSACTION; INSERT INTO ox_shared_txn VALUES (3)');
                    }),
                };
                $txn = $txn || ($call === 'begin' && $result === true);
                $sharedState['shared_txn_called'] = 'ok: ' . var_export($result !== false, true);
            } catch (\Throwable $e) {
                $sharedState['shared_txn_called'] = 'threw: ' . get_class($e) . ': ' . $e->getMessage();
            }
        }
        oxphp_usleep(20_000);
    }

    // The other end of the window: past this line the transaction is about to end,
    // and a statement that arrives after it proves nothing.
    $sharedState['shared_txn_released'] = true;
    if (!$count) {
        echo 'shared-txn-done: not counted';
        return;
    }

    $rows = $one('SELECT COALESCE(GROUP_CONCAT(n ORDER BY n), \'\') FROM ox_shared_txn');
    if ($txn) {
        $end();
    }
    // Zero after a rollback says the rows counted above were inside the transaction,
    // which was therefore still open when the other request made its calls.
    $after = $one('SELECT COUNT(*) FROM ox_shared_txn');

    echo "shared-txn-done: rows:{$rows} after:{$after}";
} catch (\Throwable $e) {
    echo 'shared-txn-failed:' . str_replace("\n", ' ', $e->getMessage());
}
