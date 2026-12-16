<?php
// A stream that writes after the drain has found it, for
// tests/graceful_drain.sh (Scenarios L3 and L4): required by the worker's
// /split route (L3), and run as a script in a classic process (L4). Each event
// is written in two parts under ob_implicit_flush(). The flush after the first
// part finds the drain, and the write of the second is made before PHP next
// checks for an interrupt: it has to leave the ending to that check, which
// raises the drain's error. It waits in a native usleep(), which the drain
// cannot end early, so that the drain is found at a flush.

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
