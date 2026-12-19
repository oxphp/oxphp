<?php

declare(strict_types=1);

// Two signals wait for one dispatch, and the handler fatals on the first. The
// probe after it reads what became of the second. Answers 500.
//
// With ?newer=1 the handler lets signals in again and gets a third before it
// fatals. With ?async=1 it has PHP dispatch signals by itself from then on.
//
// SIGPIPE for the reason pcntl/test_fatal_in_a_signal_handler gives.

if (!extension_loaded('pcntl')) {
    http_response_code(501);
    exit('needs the pcntl extension');
}

require_once __DIR__ . '/../engine_fatal.php';

$sharedState['pcntl_queue_heard'] = 0;
pcntl_signal(SIGPIPE, static function () use (&$sharedState): void {
    if (++$sharedState['pcntl_queue_heard'] === 1) {
        if (isset($_GET['newer'])) {
            pcntl_sigprocmask(SIG_SETMASK, []);
            [$ours, $theirs] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, 0);
            fclose($theirs);
            @fwrite($ours, 'x');
        }
        if (isset($_GET['async'])) {
            pcntl_async_signals(true);
        }
        engine_fatal('OxphpPcntlQueueFatal');
    }
});

// The write fails with a warning as well as the signal, and the handler an
// earlier test left on the worker throws on one, @ or not.
set_error_handler(null);
for ($i = 0; $i < 2; $i++) {
    [$ours, $theirs] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, 0);
    fclose($theirs);
    @fwrite($ours, 'x');
}
pcntl_signal_dispatch();

http_response_code(200);
echo 'the handler returned';
