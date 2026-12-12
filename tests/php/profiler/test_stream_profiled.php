<?php
// Runner-side test, triggered through the header: the response is streamed,
// so its headers leave with the first flush, and the script goes on working.
// The run has to be stored with the calls made after that flush in it —
// profiler/test_early_send_index reads it back.
declare(strict_types=1);

function _stp_before(int $n): int { return $n + 1; }
function _stp_after(int $n): int { usleep(1000); return $n + 2; }

_stp_before(1);
echo "a\n";
oxphp_stream_flush();
_stp_after(1);
echo "b\n";
