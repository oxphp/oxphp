<?php

declare(strict_types=1);

// Inner request of hooks/test_php_input_after_parked_body_closed: closes the
// body whose resource id it is given — the paused outer request's — and opens
// php://temp streams holding a marker, kept open in worker-scope state.

$body = get_resources('stream')[(int) ($_GET['id'] ?? 0)] ?? null;
if ($body === null) {
    echo "INNER-NO-BODY\n";
    return;
}
fclose($body);

$fillers = [];
for ($i = 0; $i < 8; $i++) {
    $filler = fopen('php://temp', 'w+');
    fwrite($filler, 'FILLER-MARK-9c1e');
    $fillers[] = $filler;
}
$sharedState['parked_body_fillers'] = $fillers;
echo "INNER-CLOSED\n";
