<?php

declare(strict_types=1);

// A fatal error in a cURL debug callback is held until the transfer ends, and
// nothing parks on the worker until then. Nor may the Fiber the transfer runs in
// be suspended then, here by the stream wrapper the body is written to: the
// request would go on with the transfer left half done in a Fiber the worker
// keeps, and nothing would park on the worker for as long as it kept it.
// Fiber::suspend() throws instead, the transfer ends on the failed write, and
// the request with the fatal error.
//
// The inner request runs that transfer. This one then sends another and sleeps,
// and the other runs while it sleeps; and a Fiber suspends on the worker again.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

$t = new TestCase('a_fiber_a_curl_bailout_is_held_in_does_not_suspend', 'fibers');

$fixture = '/tests/fibers/fixture_curl_held_in_a_fiber.php';
$refusedAt = '/tmp/oxphp_curl_held_fiber_refused';
if (is_file($refusedAt)) {
    unlink($refusedAt);
}
$inner = thread_cell_read(thread_cell_send($fixture, 10.0), 10.0);
$refused = '';
if (is_file($refusedAt)) {
    $refused = (string) file_get_contents($refusedAt);
    unlink($refusedAt);
}

$sock = thread_cell_send("{$fixture}?step=stamp", 3.0);
usleep(300_000); // hooked: the other request runs meanwhile
$woke = microtime(true);
$stamp = (float) thread_cell_read($sock, 3.0)['body'];

$fiber = new Fiber(static fn () => Fiber::suspend('suspended'));
try {
    $suspended = $fiber->start();
} catch (\FiberError $e) {
    $suspended = 'FiberError: ' . $e->getMessage();
}
if ($fiber->isSuspended()) {
    $fiber->resume();
}

$t->assertContains('the inner request failed', $inner['headers'], ' 500 ');
$t->assertContains("the stream wrapper's Fiber::suspend() was refused", $refused, 'Cannot switch fibers');
$t->assertNotContains('the inner request went no further than its transfer', $inner['body'], 'went on');
$t->assertTrue(
    sprintf('a request sent after it ran while this one slept (%.3f s before it woke)', $woke - $stamp),
    $stamp > 0 && $stamp < $woke,
);
$t->assertSame('a Fiber suspends on this worker', $suspended, 'suspended');

$t->done();
