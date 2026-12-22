<?php

declare(strict_types=1);

// Inner request for fibers/test_a_fatal_held_in_a_curl_debug_callback_runs_no_other_request.
// Fails in its debug callback at the first response header, on a transfer of the
// metrics page that CURLOPT_MAX_RECV_SPEED_LARGE stretches to over a second.

require_once __DIR__ . '/destruct_probe.php';

$h = curl_init('http://127.0.0.1:9090/metrics');
curl_setopt_array($h, [
    CURLOPT_RETURNTRANSFER => true,
    CURLOPT_VERBOSE => true,
    CURLOPT_MAX_RECV_SPEED_LARGE => 12_000,
    CURLOPT_DEBUGFUNCTION => static function ($h, int $type): void {
        if ($type === CURLINFO_HEADER_IN) {
            oxphp_destruct_probe_fatal();
        }
    },
]);
curl_exec($h);

echo 'not reached';
