<?php

declare(strict_types=1);

// A handler that a request is parked inside a call of is not taken for one that a
// neighbour's fatal cut short. PHP has it off the thread until that call returns,
// so that an error raised inside is not handed back to it; put on the thread for
// the neighbour, it would be called for what it raises itself.
//
// The handler parks in the destructor of a variable of its own, which PHP runs as
// the call returns: a park the server cannot tell from code run once the call is
// over, which leaves the thread without it. An inner request parks there, another
// one fatals outside any handler, and the first then raises an error inside the
// handler's call.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/error_handler_fatal_probe.php';

$t = new TestCase('error_handler_a_request_is_parked_inside_is_not_put_back_for_a_neighbour', 'fibers');

$marks = ['handler_parked', 'go_on_1'];
OxphpDestructProbe::reset($marks);
OxphpErrorHandlerFatalProbe::$heard = [];
$run = bin2hex(random_bytes(4));

$send = static function (string $path) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
    if ($sock === false) {
        throw new \RuntimeException("inner connect failed: $errstr ($errno)");
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET $path HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");

    return $sock;
};

// Both sent before this request parks, so that the neighbour is what the worker
// runs next once the first has parked: this one, resumed in between, would bring
// its own idea of the handler back to the thread.
$sock = $send("/tests/fibers/fixture_error_handler_fatal.php?own=1&park=1&run=$run");
$neighbourSock = $send('/tests/fibers/fixture_fatal.php?fatal=1');
$neighbour = (string) stream_get_contents($neighbourSock);
fclose($neighbourSock);
$parked = OxphpDestructProbe::destructed('handler_parked');
$after = OxphpErrorHandlerFatalProbe::standing();
OxphpDestructProbe::mark('go_on_1');
$raw = (string) stream_get_contents($sock);
fclose($sock);
$end = OxphpErrorHandlerFatalProbe::standing();
restore_error_handler();

$t->assertTrue('a request is parked inside the handler', $parked);
$t->assertContains('a neighbour then fatals', $neighbour, 'Fatal error');
$t->assertTrue('and the handler, off the thread meanwhile, is not put back for it', $after === null);
$t->assertContains('the parked request goes on to its end', $raw, 'went on');
$t->assertSame('and its handler is not called for the error it raises itself', OxphpErrorHandlerFatalProbe::$heard, ["own:park-$run"]);
$t->assertTrue('it stands again once its call has returned', $end !== null);

OxphpDestructProbe::reset($marks);
$t->done();
