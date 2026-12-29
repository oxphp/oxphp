<?php

declare(strict_types=1);

// PHP holds a reference on the error handler for the length of each call of it,
// and lets go of it as the call returns. A fatal inside the call leaves it held:
// the handler would stay on the worker once it is taken off, one more each time.
// OxphpErrorHandlerCounted counts the references.
//
// The inner request fatals inside the handler:
//
//   (none)      in its own code;
//   ?fiber=1    in a Fiber it started, which the fatal ends;
//   ?set=1      after it set another in its place;
//   ?any=1      the same in a handler that declares no parameters;
//   ?refused=1  once the handler has left an E_USER_ERROR to PHP;
//   ?caught=1   in the close() that session_destroy() calls, so that PHP catches
//               the fatal itself.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/error_handler_fatal_probe.php';

$variant = array_key_first($_GET);
$t = new TestCase(
    'fatal_in_an_error_handler_lets_go_of_the_handler' . ($variant === null ? '' : "_$variant"),
    'fibers'
);

$marks = ['close_called', 'destroy_returned_1', 'left_the_park_1', 'go_on_1'];
OxphpDestructProbe::reset($marks);
OxphpDestructProbe::mark('go_on_1');
$run = bin2hex(random_bytes(4));
OxphpErrorHandlerFatalProbe::$heard = [];
OxphpErrorHandlerCounted::$handler = OxphpErrorHandlerFatalProbe::handler('outer', $run);
$callable = OxphpErrorHandlerCounted::callable($variant === 'any' ? 'handleAny' : 'handle');
$before = OxphpErrorHandlerCounted::references($callable);

set_error_handler($callable);
$inner = match ($variant) {
    'caught' => "fixture_session_close_fatal.php?run=$run",
    null => "fixture_error_handler_fatal.php?run=$run",
    'any' => "fixture_error_handler_fatal.php?run=$run&set=1",
    default => "fixture_error_handler_fatal.php?run=$run&$variant=1",
};
fiber_inner_request("/tests/fibers/$inner", 10.0);
if ($variant === 'set' || $variant === 'any') {
    restore_error_handler();
}
restore_error_handler();

$t->assertSame(
    'the handler was called in the inner request',
    OxphpErrorHandlerFatalProbe::$heard,
    ['outer:' . match ($variant) {
        'refused' => 'refused',
        'set', 'any' => 'set',
        default => 'fatal',
    } . "-$run"]
);
$t->assertSame('and is held by nothing more once it is taken off', OxphpErrorHandlerCounted::references($callable), $before);

OxphpErrorHandlerCounted::$handler = null;
OxphpDestructProbe::reset($marks);
$t->done();
