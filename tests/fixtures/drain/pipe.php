<?php
// A stream whose writes come from inside an internal function, for
// tests/graceful_drain.sh (Scenario L5), run as a script in a classic process.
// fpassthru() of a pipe that never ends writes an event every 200 ms and never
// returns to the script, so no interrupt check is reached between its writes:
// the write after the flush that found the drain has to end the stream itself.

ini_set('display_errors', '0');
register_shutdown_function(static function (): void {
    error_log('pipe-shutdown');
});
while (ob_get_level() > 0) {
    ob_end_flush();
}
header('Content-Type: text/event-stream');
ob_implicit_flush();
echo "data: start\n\n";
error_log('pipe-started');
// The loop stops at the first write that fails once PHP has closed the pipe:
// the server ignores SIGPIPE, and its children inherit that.
fpassthru(popen("while printf 'data: tick\\n\\n'; do sleep 0.2; done", 'r'));
