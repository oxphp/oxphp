<?php

declare(strict_types=1);

// A request whose error handler PHP let go of while the request was parked may
// fatal: the worker does not put back, from where that handler was, whatever
// stands there since.
//
// PHP holds the handler for the length of its call, and lets go of it as the call
// returns over another handler. A call made in a Fiber can return while the
// request it was made in is parked: the inner request hands this one a Fiber
// suspended inside the call, and parks. This one sets a handler, resumes the
// Fiber, takes its handler off again, and fills the memory freed with closures of
// its own. Then the inner request fatals.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/error_handler_fatal_probe.php';

$t = new TestCase('error_handler_that_went_while_a_request_was_parked_is_not_read', 'fibers');

$marks = ['handler_parked', 'left_the_park_1', 'go_on_1'];
OxphpDestructProbe::reset($marks);
OxphpErrorHandlerFatalProbe::$fiber = null;

$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
if ($sock === false) {
    throw new \RuntimeException("inner connect failed: $errstr ($errno)");
}
stream_set_timeout($sock, 10);
fwrite($sock, "GET /tests/fibers/fixture_error_handler_gone_while_parked.php HTTP/1.0\r\n"
    . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
$deadline = microtime(true) + 5.0;
while (!OxphpDestructProbe::destructed('handler_parked') && microtime(true) < $deadline) {
    usleep(10_000);
}

$suspended = OxphpErrorHandlerFatalProbe::$fiber?->isSuspended();
set_error_handler(static fn (): bool => true);
OxphpErrorHandlerFatalProbe::$fiber?->resume();
$parked = !OxphpDestructProbe::destructed('left_the_park_1');
restore_error_handler();
$label = 'stranger';
$strangers = [];
for ($i = 0; $i < 64; $i++) {
    $strangers[] = static fn (): string => $label;
}
$returned = OxphpErrorHandlerFatalProbe::$fiber?->isTerminated();
OxphpErrorHandlerFatalProbe::$fiber = null;

OxphpDestructProbe::mark('go_on_1');
$raw = (string) stream_get_contents($sock);
fclose($sock);

$standing = OxphpErrorHandlerFatalProbe::standing();
$stands = $standing instanceof \Closure
    ? ((new \ReflectionFunction($standing))->getStaticVariables()['label'] ?? 'another')
    : 'none';
// Off the thread again: the inner request set one.
restore_error_handler();

$t->assertTrue('the Fiber was suspended inside the call', $suspended === true);
$t->assertTrue('and returned from it while the inner request was parked', $returned === true && $parked);
$t->assertContains('which then failed', $raw, ' 500 ');
$t->assertTrue(
    "what stands on the worker is that request's handler or none, and not one made since ($stands)",
    in_array($stands, ['parked', 'none'], true)
);

OxphpDestructProbe::reset($marks);
$t->done();
