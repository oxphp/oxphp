<?php
// Runner-side test, unprofiled: stop() raises the observer's paused flag in a
// request that runs no profile, then the response is sent early. The next
// request on this worker (profiler/test_paused_leak_next, triggered) must still
// be profiled. No TestCase: done() writes headers after the early response.
declare(strict_types=1);

OxPHP\Profile\stop();
header('Content-Type: text/plain');
echo 'SENT';
oxphp_finish_request();
