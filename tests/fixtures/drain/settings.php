<?php
// Settings of a request or task that waits as it is torn down, for the routes of
// worker_drain.php that log them from a finally block then.

/** Sets every setting the server keeps per request. */
function drain_settings_set(): void
{
    chdir('/tmp');
    umask(0027);
    mb_internal_encoding('SJIS');
    date_default_timezone_set('Asia/Tokyo');
}

function drain_settings(): string
{
    return implode(',', [
        getcwd(),
        decoct(umask()),
        mb_internal_encoding(),
        date_default_timezone_get(),
    ]);
}
