<?php
// A stream started with oxphp_stream_start() that writes past the threshold
// before its first flush, where the spool cannot take it. Then it writes and
// flushes for up to 10 seconds; a shutdown function records how many passes it
// began and connection_status() in /tmp/refused-stream.
$pass = 0;
register_shutdown_function(static function () use (&$pass): void {
    // Whole or not at all, for a reader that may look while it is written.
    file_put_contents('/tmp/refused-stream.part', $pass . ' ' . connection_status());
    rename('/tmp/refused-stream.part', '/tmp/refused-stream');
});
oxphp_stream_start();
readfile('/tmp/mid.bin');
$until = microtime(true) + 10;
while (microtime(true) < $until) {
    $pass++;
    oxphp_stream_flush();
    usleep(100000);
    echo "x\n";
}
