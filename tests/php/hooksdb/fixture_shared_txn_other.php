<?php

declare(strict_types=1);

// A request other than the holder's making one call, in a userland fiber, on the
// connection fixture_shared_txn_hold.php keeps as shared_txn_conn: ?op=begin
// begins a transaction and inserts 5 in it, and the request then ends with that
// transaction left open; ?op=insert inserts 9. ?op=build-insert&key=K inserts 9
// through a PDO object of its own built on pool key K, with the options the holder
// fixture builds its persistent one with, rather than through shared_txn_conn.
// Prints what the call returned, or the exception it threw.
//
// ?op=take is for a connection no request holds: outside any userland fiber it sets
// shared_txn_taking, calls beginTransaction() (PDO) or stat() (mysqli), which takes
// the connection, puts what came of the call in shared_txn_taken, and holds the
// connection until shared_txn_take_done is set; then it rolls back a transaction
// its call began.
//
// ?op=after waits for shared_txn_after_go, then, outside any userland fiber,
// begins a transaction and inserts 8 in it, says so in shared_txn_after_begun, and
// once shared_txn_after_done is set prints the rows its transaction sees and rolls
// it back.
$op = $_GET['op'] ?? 'insert';
if ($op === 'build-insert') {
    $op = 'insert';
    $conn = new PDO(
        'mysql:host=' . (getenv('DB_MYSQL_HOST') ?: 'hooksdb-mysql') . ';port=3306;dbname=' . (getenv('DB_NAME') ?: 'appdb'),
        getenv('DB_USER') ?: 'appuser',
        getenv('DB_PASS') ?: 'apppass',
        [PDO::ATTR_ERRMODE => PDO::ERRMODE_SILENT, PDO::ATTR_PERSISTENT => (string) ($_GET['key'] ?? '')]
    );
} else {
    $conn = $sharedState['shared_txn_conn'] ?? null;
}
if ($conn === null) {
    echo 'other-failed: no shared connection';
    return;
}
$pdo = $conn instanceof PDO;

if ($op === 'after') {
    $deadline = microtime(true) + 10.0;
    while (!($sharedState['shared_txn_after_go'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    try {
        $pdo ? $conn->beginTransaction() : $conn->begin_transaction();
        $pdo ? $conn->exec('INSERT INTO ox_shared_txn VALUES (8)') : $conn->query('INSERT INTO ox_shared_txn VALUES (8)');
        $sharedState['shared_txn_after_begun'] = true;
        $deadline = microtime(true) + 10.0;
        while (!($sharedState['shared_txn_after_done'] ?? false) && microtime(true) < $deadline) {
            oxphp_usleep(20_000);
        }
        $sql = 'SELECT GROUP_CONCAT(n ORDER BY n) FROM ox_shared_txn';
        $rows = $pdo ? $conn->query($sql)->fetchColumn() : $conn->query($sql)->fetch_row()[0];
        $pdo ? $conn->rollBack() : $conn->rollback();
        $out = "other-ok: rows:{$rows}";
    } catch (\Throwable $e) {
        $out = 'other-failed: ' . get_class($e) . ': ' . str_replace("\n", ' ', $e->getMessage());
        $sharedState['shared_txn_after_begun'] = $out;
    }
    unset($conn);
    echo $out;
    return;
}

if ($op === 'take') {
    $sharedState['shared_txn_taking'] = true;
    $began = false;
    try {
        $began = $pdo && $conn->beginTransaction();
        $out = 'other-ok: ' . var_export($pdo ? $began : $conn->stat() !== false, true);
    } catch (\Throwable $e) {
        $out = 'other-failed: ' . get_class($e) . ': ' . str_replace("\n", ' ', $e->getMessage());
    }
    $sharedState['shared_txn_taken'] = $out;
    $deadline = microtime(true) + 10.0;
    while (!($sharedState['shared_txn_take_done'] ?? false) && microtime(true) < $deadline) {
        oxphp_usleep(20_000);
    }
    if ($began) {
        $conn->rollBack();
    }
    unset($conn);
    echo $out;
    return;
}

$run =static fn (string $sql) => $pdo ? $conn->exec($sql) : mysqli_query($conn, $sql);

$out = 'other-failed: the fiber did not finish';
$fiber = new Fiber(function () use ($op, $pdo, $conn, $run, &$out): void {
    try {
        if ($op === 'begin') {
            $began = $pdo ? $conn->beginTransaction() : mysqli_begin_transaction($conn);
            $out = 'other-ok: ' . var_export($began, true) . ' ' . var_export($run('INSERT INTO ox_shared_txn VALUES (5)'), true);
        } else {
            $out = 'other-ok: ' . var_export($run('INSERT INTO ox_shared_txn VALUES (9)'), true);
        }
    } catch (\Throwable $e) {
        $out = 'other-failed: ' . get_class($e) . ': ' . str_replace("\n", ' ', $e->getMessage());
    }
});
$fiber->start();
unset($conn, $run, $fiber);

echo $out;
