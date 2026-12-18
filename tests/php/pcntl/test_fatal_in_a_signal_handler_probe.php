<?php

declare(strict_types=1);

// Follows pcntl/test_fatal_in_a_signal_handler on the one worker: the signals it
// found unblocked are unblocked again, and a dispatch calls a handler.

require_once __DIR__ . '/../test_helper.php';

$before = $sharedState['pcntl_blocked_before'] ?? null;
$inside = $sharedState['pcntl_blocked_inside'] ?? null;
$ran = $sharedState['pcntl_handler_ran'] ?? null;
unset($sharedState['pcntl_blocked_before'], $sharedState['pcntl_blocked_inside'], $sharedState['pcntl_handler_ran']);

preg_match('/^SigBlk:\s*(\S+)/m', (string) file_get_contents('/proc/thread-self/status'), $m);

// The write fails with a warning as well as the signal. TestCase installs a
// handler that throws on one, so it is made only once the write is done.
set_error_handler(null);
$called = 0;
pcntl_signal(SIGPIPE, static function () use (&$called): void {
    $called++;
});
[$ours, $theirs] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, 0);
fclose($theirs);
@fwrite($ours, 'x');
pcntl_signal_dispatch();
pcntl_signal(SIGPIPE, SIG_IGN);

$t = new TestCase('fatal_in_a_signal_handler_probe', 'pcntl');
$t->assertSame('premise: the handler ran on this worker', $ran, true);
$t->assertTrue('premise: more signals were blocked inside it than before', $inside !== null && $inside !== $before);
$t->assertSame('the blocked signals are those from before it', $m[1] ?? null, $before);
$t->assertSame('a later dispatch calls its handler', $called, 1);

$t->done();
