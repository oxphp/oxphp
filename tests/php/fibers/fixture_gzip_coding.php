<?php

declare(strict_types=1);

// Inner request for fibers/test_gzip_coding_is_chosen_per_request. Answers
// through ob_gzhandler, which compresses for a client whose Accept-Encoding
// names gzip and passes the output through for any other.
//
// ?hold=1 parks before writing anything, so ob_gzhandler compresses only once
// it resumes; it says so in $sharedState['gz_held'] and waits for
// $sharedState['gz_go'].
//
// ?fn=1 calls ob_gzhandler() as a function instead, which compresses into one
// stream zlib keeps for the request: started before the park with ?hold=1,
// finished after it. It answers with what the two calls decode to.
//
// ?plain=1 answers without opening any zlib handler.

require_once __DIR__ . '/thread_cell_probe.php';

$hold = isset($_GET['hold']);

if (isset($_GET['fn'])) {
    $out = (string) ob_gzhandler($hold ? 'held-' : 'ran-', PHP_OUTPUT_HANDLER_START);
    if ($hold) {
        $sharedState['gz_held'] = true;
        thread_cell_wait_for($sharedState, 'gz_go', 5.0);
    }
    $out .= (string) ob_gzhandler('tail', PHP_OUTPUT_HANDLER_FINAL);
    header_remove('Content-Encoding');
    header_remove('Vary');
    // Not @: an error handler an earlier request's TestCase left on the worker
    // throws the warning gzdecode() raises on a body that is not gzip.
    set_error_handler(static fn (): bool => true);
    $decoded = gzdecode($out);
    restore_error_handler();
    echo $decoded === false ? 'not gzip' : $decoded;

    return;
}

if (isset($_GET['plain'])) {
    echo 'ran';

    return;
}

ob_start('ob_gzhandler');

if ($hold) {
    $sharedState['gz_held'] = true;
    thread_cell_wait_for($sharedState, 'gz_go', 5.0);
    echo 'held';

    return;
}

echo 'ran';
