<?php

// The dead connection and the object that takes its handle in one request.

require __DIR__ . '/../orphan_lib.php';

$handle = orphan_fail_a_connection();
echo orphan_query_on_handle($handle, 'SELECT 2 AS orphan') ? "ok\n" : "missed\n";
