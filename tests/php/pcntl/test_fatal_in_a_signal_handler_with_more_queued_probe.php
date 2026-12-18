<?php

declare(strict_types=1);

// Follows pcntl/test_fatal_in_a_signal_handler_with_more_queued on the one
// worker. PHP takes the whole queue off the thread for a dispatch; the signal
// behind the one whose handler fatalled is there for the next dispatch, as it is
// after a handler that threw, and the one whose handler ran is not. ?newer=1 and
// ?async=1 follow the same there.

require_once __DIR__ . '/../test_helper.php';

$async = pcntl_async_signals(false);
$before = $sharedState['pcntl_queue_heard'] ?? null;
pcntl_signal_dispatch();
$after = $sharedState['pcntl_queue_heard'] ?? null;
pcntl_signal_dispatch();
$last = $sharedState['pcntl_queue_heard'] ?? null;
pcntl_signal(SIGPIPE, SIG_IGN);
unset($sharedState['pcntl_queue_heard']);

$t = new TestCase('fatal_in_a_signal_handler_with_more_queued_probe', 'pcntl');
$all = isset($_GET['newer']) ? 3 : 2;
$t->assertSame('premise: PHP dispatches by itself only where told to', $async, isset($_GET['async']));
if ($async) {
    $t->assertSame('PHP called the handler for the second signal by itself', $before, $all);
} else {
    $t->assertSame('premise: the handler ran once, and fatalled', $before, 1);
}
$t->assertSame('the next dispatch calls it for every signal left', $after, $all);
$t->assertSame('and there is no more', $last, $all);

$t->done();
