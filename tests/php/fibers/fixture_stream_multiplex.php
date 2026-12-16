<?php

declare(strict_types=1);

// Inner request for fibers/test_multiplexed_streams_keep_their_own_chunks.
//
// Streams lines tagged with ?id=, parking its fiber after each flush so the
// other streams on the worker run in between.

$id = preg_replace('/[^0-9a-z]/', '', (string) ($_GET['id'] ?? ''));

header('Content-Type: text/event-stream');
for ($i = 0; $i < 5; $i++) {
    echo "$id:$i\n";
    flush();
    usleep(30_000);
}
echo "$id:end\n";
