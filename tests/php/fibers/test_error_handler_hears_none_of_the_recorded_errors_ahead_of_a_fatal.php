<?php

declare(strict_types=1);

// PHP keeps the errors of a compilation, and from 8.5 those of linking a class, and
// there a fatal shows them first with the application's error handler deaf to them, so
// that no user code runs for them that far into a fatal. They are shown through the
// request's output handlers, and one of those can set an error handler and take it off
// again: the application's is as deaf after that as it was before, for the errors still
// to be shown.
//
// This request sets the handler of the worker. The inner request includes a file
// with two such errors and a fatal, and its output handler
//
//   (none)       sets and takes off a handler at the first error;
//   ?goes=parks  parks there instead: the handler is the worker's, which hears
//                what is raised on it meanwhile. The errors are those of linking a
//                class then, since a request does not park in the middle of a compile.
//                PHP 8.4 calls the handler for those as it raises them;
//   ?goes=parks&pair=1  does both.
//
// ?neighbour=1 is a request the worker takes meanwhile, right after the other one
// has parked, which sets a handler and takes it off too.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/destruct_probe.php';

if (isset($_GET['neighbour'])) {
    set_error_handler(static fn (): bool => true);
    restore_error_handler();
    @trigger_error('raised by a neighbour', E_USER_WARNING);
    OxphpDestructProbe::nextIsOver();

    return;
}

$parks = ($_GET['goes'] ?? '') === 'parks';
$pair = !$parks || isset($_GET['pair']);
$t = new TestCase(
    'error_handler_hears_none_of_the_recorded_errors_ahead_of_a_fatal' . ($parks ? '_parks' : '') . ($pair ? '_pair' : ''),
    'fibers'
);
$marks = ['recorded_shown', 'pair_heard', 'go_on_1'];
OxphpDestructProbe::reset($marks);

$heard = [];
set_error_handler(static function (int $severity, string $message) use (&$heard): bool {
    $heard[] = $severity === E_DEPRECATED ? 'recorded' : $message;

    return true;
}, E_ALL & ~E_USER_NOTICE);

$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
stream_set_timeout($sock, 10);
fwrite($sock, 'GET /tests/fibers/fixture_recorded_error_fatal.php?goes=' . ($parks ? 'parks' : 'on') . ($pair ? '&pair=1' : '')
    . " HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
if ($parks && PHP_VERSION_ID >= 80500) {
    $deadline = microtime(true) + 5.0;
    while (!OxphpDestructProbe::destructed('recorded_shown') && microtime(true) < $deadline) {
        usleep(10_000);
    }
    @trigger_error('meanwhile', E_USER_WARNING);
    @trigger_error('masked', E_USER_NOTICE);
    // A handler of this request's, set and taken off while the other one waits.
    set_error_handler(static fn (): bool => true);
    restore_error_handler();
    @trigger_error('meanwhile, past another', E_USER_WARNING);
    // Resumed in between, this request would hide what the neighbour finds.
    OxphpDestructProbe::waitNext(
        OxphpDestructProbe::prepareNext('/tests/fibers/' . basename(__FILE__) . '?neighbour=1')
    );
}
OxphpDestructProbe::mark('go_on_1');
$body = (string) stream_get_contents($sock);
fclose($sock);

@trigger_error('after', E_USER_WARNING);
@trigger_error('masked', E_USER_NOTICE);
restore_error_handler();

$t->assertNotContains('the inner request failed before its end', $body, 'not reached');
if (PHP_VERSION_ID >= 80500) {
    $t->assertTrue('its output handler ran for a kept error', OxphpDestructProbe::destructed('recorded_shown'));
    $t->assertSame('PHP showed both', substr_count($body, 'Deprecated'), 2);
    $t->assertSame('the handler set in there heard what was raised under it', OxphpDestructProbe::destructed('pair_heard'), $pair);
}
$t->assertSame(
    'the handler heard what was raised on the worker, and none of the kept errors',
    $heard,
    match (true) {
        !$parks => ['after'],
        PHP_VERSION_ID >= 80500 => ['meanwhile', 'meanwhile, past another', 'raised by a neighbour', 'after'],
        default => ['recorded', 'recorded', 'after'],
    }
);

OxphpDestructProbe::reset($marks);
$t->done();
