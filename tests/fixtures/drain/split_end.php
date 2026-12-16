<?php
// A stream whose last statements are writes made after the drain has found it,
// for tests/graceful_drain.sh (Scenarios L6 and L7): required by the worker's
// /splitend route (L6), and run as a script in a classic process (L7). The
// flush of the last event's first part finds the drain, and the script ends
// after the second part without PHP checking for an interrupt again. The
// drain's error has to end it there, ahead of its two shutdown functions, so
// that both of them run. It waits in a native usleep(), which the drain cannot
// end early, so that the drain is found at a flush.

ini_set('display_errors', '0');
foreach (['first', 'second'] as $which) {
    register_shutdown_function(static function () use ($which): void {
        error_log("splitend-shutdown $which " . (error_get_last()['message'] ?? 'no error'));
    });
}
while (ob_get_level() > 0) {
    ob_end_flush();
}
header('Content-Type: text/event-stream');
ob_implicit_flush();
echo "data: first\n\n";
error_log('splitend-started');
usleep(3000000);
echo "data: last";
echo "\n\n";
