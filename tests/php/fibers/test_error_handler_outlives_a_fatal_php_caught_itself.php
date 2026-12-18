<?php

declare(strict_types=1);

// A fatal inside a user error handler that PHP itself catches, so that the
// request it was raised in goes on, leaves the worker the handler: PHP has taken
// it off the thread for the length of the call, and the call never returned.
//
// session_destroy() is such a place: it runs the save handler's close() under a
// guard that swallows a fatal. This request sets a handler, and an inner one
// raises the error it fatals on in that close(). Then the inner request
//
//   (none)     ends;
//   ?parked=1  parks, and this one looks before it goes on as well as after.
//
// With ?pair=1 it sets a handler of its own and takes it off again first.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/error_handler_fatal_probe.php';

$parks = isset($_GET['parked']);
$pair = isset($_GET['pair']);
$t = new TestCase(
    'error_handler_outlives_a_fatal_php_caught_itself' . ($parks ? '_parked' : '') . ($pair ? '_pair' : ''),
    'fibers'
);

$marks = ['close_called', 'destroy_returned_1', 'left_the_park_1', 'go_on_1'];
OxphpDestructProbe::reset($marks);
if (!$parks) {
    OxphpDestructProbe::mark('go_on_1');
}

$run = bin2hex(random_bytes(4));
OxphpErrorHandlerFatalProbe::$heard = [];
$handler = OxphpErrorHandlerFatalProbe::handler('outer', $run);
set_error_handler($handler);

$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
if ($sock === false) {
    throw new \RuntimeException("inner connect failed: $errstr ($errno)");
}
stream_set_timeout($sock, 10);
fwrite($sock, "GET /tests/fibers/fixture_session_close_fatal.php?run=$run" . ($pair ? '&pair=1' : '')
    . " HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");

$deadline = microtime(true) + 5.0;
while (!OxphpDestructProbe::destructed('destroy_returned_1') && microtime(true) < $deadline) {
    usleep(10_000);
}
$whileParked = OxphpErrorHandlerFatalProbe::standing();
$stillParked = !OxphpDestructProbe::destructed('left_the_park_1');
OxphpDestructProbe::mark('go_on_1');
$raw = (string) stream_get_contents($sock);
fclose($sock);

$heard = OxphpErrorHandlerFatalProbe::$heard;
$after = OxphpErrorHandlerFatalProbe::standing();
ob_start();
trigger_error("after-$run", E_USER_WARNING);
ob_end_clean();
$heardAfter = array_slice(OxphpErrorHandlerFatalProbe::$heard, count($heard));
restore_error_handler();

$t->assertSame('the handler was called in the inner request, and fatalled', $heard, ["outer:fatal-$run"]);
$t->assertContains('which went on and reached its end', $raw, 'went on');
if ($parks) {
    $t->assertTrue('it was parked while this one looked', $stillParked);
    $t->assertTrue('the handler stood on the worker then', $whileParked === $handler);
}
$t->assertTrue('the handler stands on the worker after it', $after === $handler);
$t->assertSame('and hears the next error', $heardAfter, ["outer:after-$run"]);

OxphpDestructProbe::reset($marks);
$t->done();
