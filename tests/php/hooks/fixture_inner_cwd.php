<?php

declare(strict_types=1);

// Inner self-request for hooks/test_cwd_is_request_state ?mode=park and
// ?mode=vanish. Served while the outer request is parked: it reports the
// directory it starts in, removes ?rmdir= if given, moves to ?to=, parks for
// ?sleep= seconds — during which the outer request wakes and runs — and reports
// the directory it wakes in. The outer test asserts on this body.

$start = getcwd();
$removed = isset($_GET['rmdir']) && rmdir((string) $_GET['rmdir']);
$movedOk = chdir((string) ($_GET['to'] ?? '/'));
$moved = getcwd();
oxphp_sleep((float) ($_GET['sleep'] ?? 0));

echo 'INNER-OK ' . json_encode([
    'start' => $start,
    'removed' => $removed,
    'moved' => $movedOk ? $moved : false,
    'woke' => getcwd(),
], JSON_UNESCAPED_SLASHES) . "\n";
