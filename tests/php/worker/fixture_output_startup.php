<?php

declare(strict_types=1);

// Inner request for worker/test_output_startup_follows_the_ini.
//
// ?probe=state answers, after one byte of output, the output buffer the
// request started with and whether a header could still be set — which a
// buffer opened at request start allows and unbuffered output does not.
//
// ?probe=flush ends the buffers the request started with, starts a stream,
// writes 'A', waits 400 ms parked and writes 'B'. Under implicit flush 'A'
// leaves as it is written; otherwise it waits for the end of the request. PHP
// leaves implicit flush off when it opens a buffer, and ending the buffer does
// not turn it on.

$probe = (string) ($_GET['probe'] ?? '');

if ($probe === 'state') {
    $level = ob_get_level();
    $name = $level > 0 ? (ob_get_status()['name'] ?? null) : null;
    echo 'x';
    $headersSent = headers_sent();
    // Refused with a warning when the output has gone out: taken here whatever
    // error handler an earlier request on the worker left standing.
    set_error_handler(static fn (): bool => true);
    header('X-Output-Startup: after-echo');
    restore_error_handler();
    echo json_encode(['level' => $level, 'name' => $name, 'headers_sent_after_echo' => $headersSent]);

    return;
}

if ($probe === 'flush') {
    while (ob_get_level() > 0) {
        ob_end_flush();
    }
    oxphp_stream_flush();
    echo 'A';
    oxphp_usleep(400_000);
    echo 'B';
}
