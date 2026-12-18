<?php

// Worker mode: the dead connection in one request, the object that takes its
// handle in the next. A connection the first request keeps must still be
// described in the second: connections outlive requests here.

require __DIR__ . '/orphan_lib.php';

oxphp_worker(function (): void {
    static $kept = null;
    static $handle = 0;

    if (($_GET['step'] ?? '') === 'open') {
        $kept = new PDO('sqlite::memory:');
        $handle = orphan_fail_a_connection();
        echo "ok\n";

        return;
    }

    $kept->query('SELECT 1 AS kept');
    echo orphan_query_on_handle($handle, 'SELECT 3 AS orphan_worker') ? "ok\n" : "missed\n";
});
