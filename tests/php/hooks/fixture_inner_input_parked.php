<?php

declare(strict_types=1);

// Inner request of hooks/test_neighbour_input_survives_closed_body: opens
// php://input on its own body, parks across the end of the request that sent
// it, and then reads the handle it opened.

$h = fopen('php://input', 'r');

sleep(2);                                   // hooked: suspends this request fiber

if (!is_resource($h)) {
    echo "INNER-FAIL: the php://input handle was closed while this request was parked\n";
    return;
}
$body = (string) stream_get_contents($h);
echo str_contains($body, 'neighbour-body-5c3d') ? "INNER-OK $body\n" : 'INNER-FAIL: read ' . var_export($body, true) . "\n";
