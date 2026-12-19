<?php

declare(strict_types=1);

// A fatal inside a user error handler leaves the worker the handlers it would
// have had if the handler had returned. PHP takes the handler off the thread for
// the length of its own call and puts it back when the call returns, which a
// fatal inside it never does; on a worker the handler is every later request's
// too, so one request's fatal would leave them all without it.
//
// This request sets a handler and parks on an inner request's answer. The inner
// one raises an error and fatals inside the handler that hears it:
//
//   (none)     this request's handler;
//   ?own=1     one the inner request set over it, which a worker keeps;
//   ?nested=1  one this request's handler set inside its own call, called for
//              an error raised there: PHP puts the inner one back, and lets go
//              of the outer once its call returns over a handler that stands;
//   ?nestedfiber=1  the same, called in a Fiber the first handler started;
//   ?set=1     this request's handler, after it set another inside its call:
//              the one it set stands and stays;
//   ?none=1    this request's handler, after it set none inside its call: PHP
//              puts it back all the same;
//   ?fiber=1   this request's handler, called inside a Fiber the inner request
//              started, whose frames go with the Fiber as the fatal leaves it;
//   ?magic=1   one the inner request set over it, reached through __call();
//   ?pairfiber=1, ?pairmagic=1  as `fiber` and `magic`, the handler having set
//              another and taken it off again inside its call, as a library does
//              around an operation whose warnings it wants for itself;
//   ?pairmany=1  the same with this request's handler, in a request that did as
//              much eight times before;
//   ?suspended=1  this request's handler, whose call waits in a suspended Fiber while
//              the inner request sets another and takes it off again, and fatals;
//   ?refused=1  this request's handler, which leaves an E_USER_ERROR to PHP: the
//              fatal comes once its call has returned and before PHP puts it back.
//
// With ?dropped=1 no call is cut short: the inner request takes the handler off
// after one that returned, and fatals then. None stands, and none is put back;
// nor with ?droppedfiber=1, where that call was made in a Fiber.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/error_handler_fatal_probe.php';

$variant = null;
$queries = ['pairfiber' => 'pair=1&fiber=1', 'pairmagic' => 'pair=1&magic=1', 'pairmany' => 'pair=1&many=1',
    'droppedfiber' => 'dropped=1&fiber=1'];
foreach (['own', 'nested', 'nestedfiber', 'set', 'none', 'fiber', 'magic', 'suspended', 'refused', 'dropped', ...array_keys($queries)] as $name) {
    if (isset($_GET[$name])) {
        $variant = $name;
    }
}
$t = new TestCase('error_handler_outlives_a_fatal_inside_it' . ($variant !== null ? "_$variant" : ''), 'fibers');

$run = bin2hex(random_bytes(4));
OxphpErrorHandlerFatalProbe::$heard = [];

$below = OxphpErrorHandlerFatalProbe::handler('below', $run);
$outer = OxphpErrorHandlerFatalProbe::handler('outer', $run);
set_error_handler($below);
set_error_handler($outer);
$level = error_reporting();

$query = "run=$run" . ($variant !== null ? '&' . ($queries[$variant] ?? "$variant=1") : '');
$body = fiber_inner_request("/tests/fibers/fixture_error_handler_fatal.php?$query", 10.0);
$heardInner = OxphpErrorHandlerFatalProbe::$heard;

$levelAfter = error_reporting();
$standing = OxphpErrorHandlerFatalProbe::standing();
OxphpErrorHandlerFatalProbe::$heard = [];
$shown = '';
ob_start();
trigger_error("after-$run", E_USER_WARNING);
$shown = (string) ob_get_clean();
$heardAfter = OxphpErrorHandlerFatalProbe::$heard;

// Off the thread again, so the tests that follow start from what this one found:
// one handler more than this request set stands in the variants that set one.
$pushed = in_array($variant, [null, 'fiber', 'pairfiber', 'pairmany', 'suspended', 'refused'], true) ? 2 : 3;
for ($i = 0; $i < $pushed; $i++) {
    restore_error_handler();
}
$stood = $standing !== null;
$isOuter = $standing === $outer;
$ref = WeakReference::create($outer);
unset($standing, $outer);

$expectedInner = match ($variant) {
    'own' => ["own:fatal-$run"],
    'nested' => ["outer:nested-$run", "inner:fatal-$run"],
    'nestedfiber' => ["outer:nestedfiber-$run", "inner:fatal-$run"],
    'set' => ["outer:set-$run"],
    'none' => ["outer:none-$run"],
    'suspended' => ["outer:suspend-$run"],
    'refused' => ["outer:refused-$run"],
    'magic' => ["magic:fatal-$run"],
    'dropped', 'droppedfiber' => ["outer:heard-$run"],
    'pairfiber', 'pairmany' => ["outer:pair-$run", "temporary:temporary-$run"],
    'pairmagic' => ["magic:pair-$run", "temporary:temporary-$run"],
    default => ["outer:fatal-$run"],
};
$stands = match ($variant) {
    'own' => 'own',
    'nested', 'nestedfiber', 'set' => 'inner',
    'magic', 'pairmagic' => 'magic',
    default => 'outer',
};

$t->assertNotContains('the inner request failed before its end', $body, 'not reached');
$t->assertSame('and the handler was called in it', $heardInner, $expectedInner);
if (in_array($variant, ['dropped', 'droppedfiber'], true)) {
    $t->assertTrue('no handler stands on the worker', !$stood);
    $t->assertSame('and none hears the next error', $heardAfter, []);
} else {
    $t->assertTrue('a handler stands on the worker', $stood);
    if (in_array($variant, [null, 'none', 'fiber', 'pairfiber', 'pairmany', 'suspended', 'refused'], true)) {
        $t->assertTrue("it is this request's", $isOuter);
    }
    $t->assertSame('and hears the next error', $heardAfter, ["$stands:after-$run"]);
    $t->assertSame('which PHP reports nowhere else', $shown, '');
}
// Where the handler was called in a Fiber that the fatal ended, or that is still
// suspended, its own frame there holds it too, and those frames are not given
// back: ..._lets_go_of_the_handler counts the references of one that no frame holds.
if (!in_array($variant, ['fiber', 'pairfiber', 'suspended'], true)) {
    $t->assertTrue("this request's handler is freed once it is taken off", $ref->get() === null);
}
$t->assertSame("this request's reporting level is what it was", $levelAfter, $level);

$t->done();
