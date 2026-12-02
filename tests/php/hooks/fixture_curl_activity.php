<?php

declare(strict_types=1);

// For test_curl_shared_multi_waiting_select_returns_the_holders_activity: a
// curl_multi_exec()/curl_multi_select() loop on a multi handle of its own, which no
// other request uses, until its one transfer is done. `?delay=` is the milliseconds
// the peer waits before it answers, 2500 by default. Answers with JSON: each select
// as [started, ended, returned], and the body.

$peer = getenv('NET_PEER') ?: 'hooks-netpeer';
$delay = (int) ($_GET['delay'] ?? 2500);

$ch = curl_init("http://{$peer}:8080/{$delay}/activity");
curl_setopt_array($ch, [CURLOPT_RETURNTRANSFER => true, CURLOPT_TIMEOUT => 8]);
$mh = curl_multi_init();
curl_multi_add_handle($mh, $ch);

$selects = [];
$deadline = microtime(true) + 8.0;
do {
    curl_multi_exec($mh, $running);
    if ($running > 0) {
        $started = microtime(true);
        $returned = curl_multi_select($mh, 1.0);
        $selects[] = [$started, microtime(true), $returned];
    }
} while ($running > 0 && microtime(true) < $deadline);

$body = curl_multi_getcontent($ch);
curl_multi_remove_handle($mh, $ch);

header('Content-Type: application/json');
echo json_encode(['selects' => $selects, 'body' => $body]);
