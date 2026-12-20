<?php
// As refused_stream.php, but the time limit has ended the script by then, and a
// shutdown function streams. It asked to go on without a client, and records how
// many passes it began before connection_aborted() told it that it has none.
ignore_user_abort(true);
register_shutdown_function(static function (): void {
    oxphp_stream_start();
    readfile('/tmp/mid.bin');
    $until = microtime(true) + 3;
    for ($pass = 0; !connection_aborted() && microtime(true) < $until; $pass++) {
        oxphp_stream_flush();
        usleep(100000);
        echo "x\n";
    }
    file_put_contents('/tmp/refused-stream-late.part', $pass . ' ' . connection_aborted());
    rename('/tmp/refused-stream-late.part', '/tmp/refused-stream-late');
});
set_time_limit(1);
while (true) {
}
