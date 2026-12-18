<?php

declare(strict_types=1);

// A fatal inside a pcntl signal handler. pcntl blocks every signal of the thread
// for the length of a dispatch and marks the dispatch as running; both are put
// back only as it returns, which a fatal in a handler never lets it do. Answers
// 500; the probe after it reads what the fatal left on the worker.
//
// SIGPIPE, because the kernel hands it to the very thread whose write failed. A
// signal sent to the process goes to its main thread, where no PHP runs.

if (!extension_loaded('pcntl')) {
    http_response_code(501);
    exit('needs the pcntl extension');
}

require_once __DIR__ . '/../engine_fatal.php';

$blocked = static function (): string {
    preg_match('/^SigBlk:\s*(\S+)/m', (string) file_get_contents('/proc/thread-self/status'), $m);

    return $m[1] ?? '?';
};

$sharedState['pcntl_blocked_before'] = $blocked();
$sharedState['pcntl_handler_ran'] = false;

pcntl_signal(SIGPIPE, static function () use (&$sharedState, $blocked): void {
    $sharedState['pcntl_handler_ran'] = true;
    $sharedState['pcntl_blocked_inside'] = $blocked();
    engine_fatal('OxphpPcntlFatal');
});

// The write fails with a warning as well as the signal, and the handler an
// earlier test left on the worker throws on one, @ or not.
set_error_handler(null);
[$ours, $theirs] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, 0);
fclose($theirs);
@fwrite($ours, 'x');
pcntl_signal_dispatch();

http_response_code(200);
echo 'the handler returned';
