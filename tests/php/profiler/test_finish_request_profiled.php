<?php
// Runner-side test, triggered through the header: the response is sent with
// oxphp_finish_request() and the script goes on working. The run has to be
// stored all the same, with the calls made after the response in it —
// profiler/test_early_send_index reads it back. No TestCase: done() writes
// headers after the early response.
declare(strict_types=1);

// Not constant bodies: OPcache inlines a call to a function that only returns
// a constant, and an inlined call has no frame for the observer to see.
function _frp_before(int $n): int { return $n + 1; }
function _frp_after(int $n): int { usleep(1000); return $n + 2; }

_frp_before(1);
header('Content-Type: text/plain');
echo 'SENT';
oxphp_finish_request();
_frp_after(1);
