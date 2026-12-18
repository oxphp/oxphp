<?php

declare(strict_types=1);

// A request that fatals does not put back an error handler that the request
// running beside it took off the worker. The inner request has the handler this
// one set called, and returned from, and parks; this one sets none meanwhile;
// then the inner request fatals, with no call of a handler running. With
// ?fiber=1 that call was made in a Fiber. With ?get=1 the inner request parks in a
// __get() called where the error was raised, which looks like the call still running.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/error_handler_fatal_probe.php';

$fiber = isset($_GET['fiber']);
$get = isset($_GET['get']);
$t = new TestCase(
    'error_handler_a_neighbour_took_off_is_not_put_back' . ($fiber ? '_fiber' : '') . ($get ? '_get' : ''),
    'fibers'
);

$marks = ['handler_parked', 'go_on_1'];
OxphpDestructProbe::reset($marks);
$run = bin2hex(random_bytes(4));
OxphpErrorHandlerFatalProbe::$heard = [];
set_error_handler(OxphpErrorHandlerFatalProbe::handler('outer', $run));

$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
if ($sock === false) {
    throw new \RuntimeException("inner connect failed: $errstr ($errno)");
}
stream_set_timeout($sock, 10);
fwrite($sock, "GET /tests/fibers/fixture_error_handler_fatal.php?run=$run&waits=1" . ($fiber ? '&fiber=1' : '') . ($get ? '&get=1' : '')
    . " HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
$deadline = microtime(true) + 5.0;
while (!OxphpDestructProbe::destructed('handler_parked') && microtime(true) < $deadline) {
    usleep(10_000);
}
$parked = OxphpDestructProbe::destructed('handler_parked');
set_error_handler(null);
OxphpDestructProbe::mark('go_on_1');
$raw = (string) stream_get_contents($sock);
fclose($sock);
$standing = OxphpErrorHandlerFatalProbe::standing();
restore_error_handler();
restore_error_handler();

$t->assertTrue('the inner request was parked while this one set no handler', $parked);
$t->assertSame(
    'its call of the handler had returned',
    OxphpErrorHandlerFatalProbe::$heard,
    [$get ? "outer:Undefined array key \"heard-$run\"" : "outer:heard-$run"]
);
$t->assertContains('it then failed', $raw, ' 500 ');
$t->assertTrue('no handler stands on the worker', $standing === null);

OxphpDestructProbe::reset($marks);
$t->done();
