<?php
// A stream the drain ends without an error, for tests/graceful_drain.sh
// (Scenarios L3 and L4): required by the worker's /split route (L3), and run
// as a script in a classic process (L4). Each event is written in two parts
// under ob_implicit_flush(). The flush after the first part finds the drain,
// and the write of the second, made before PHP next checks for an interrupt,
// ends the request there without a fatal error — so nothing but the drain
// itself is left to tell the server to cut the stream short. It waits in a
// native usleep(), which the drain cannot end early, so that the drain is
// found at a flush.

ini_set('display_errors', '0');
register_shutdown_function(static function (): void {
    error_log('split-shutdown ' . (error_get_last()['message'] ?? 'no error'));
});
while (ob_get_level() > 0) {
    ob_end_flush();
}
header('Content-Type: text/event-stream');
ob_implicit_flush();
for ($i = 0; ; $i++) {
    echo "data: tick $i";
    echo "\n\n";
    if ($i === 0) {
        error_log('split-started');
    }
    usleep(500000);
}
