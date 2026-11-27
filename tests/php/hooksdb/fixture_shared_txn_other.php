<?php

declare(strict_types=1);

// A request other than the holder's making one call, in a userland fiber, on the
// connection fixture_shared_txn_hold.php keeps as shared_txn_conn: ?op=begin
// begins a transaction and inserts 5 in it, and the request then ends with that
// transaction left open; ?op=insert inserts 9. Prints what the call returned, or
// the exception it threw.
$op = $_GET['op'] ?? 'insert';
$conn = $sharedState['shared_txn_conn'] ?? null;
if ($conn === null) {
    echo 'other-failed: no shared connection';
    return;
}
$pdo = $conn instanceof PDO;
$run = static fn (string $sql) => $pdo ? $conn->exec($sql) : mysqli_query($conn, $sql);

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
