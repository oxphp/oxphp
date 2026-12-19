<?php

declare(strict_types=1);

// A handler set for no errors hears none, which is what PHP 8.5 makes of every
// handler while it shows the errors it kept ahead of a fatal. A request that parks
// with the former in place does not bring it back over a handler that the worker
// was given in its place meanwhile.
//
// The inner request, ?replaces=1, is the one that does that.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/destruct_probe.php';

if (isset($_GET['replaces'])) {
    restore_error_handler();
    set_error_handler(static function (int $severity, string $message): bool {
        OxphpDestructProbe::mark("heard-$message");

        return true;
    });
    echo 'replaced';

    return;
}

$marks = ['heard-for_nothing', 'heard-first', 'heard-second'];
OxphpDestructProbe::reset($marks);
$t = new TestCase('error_handler_set_while_one_set_for_nothing_was_parked_hears', 'fibers');

set_error_handler(static function (): bool {
    OxphpDestructProbe::mark('heard-for_nothing');

    return true;
}, 0);
@trigger_error('first', E_USER_WARNING);
$body = fiber_inner_request('/tests/fibers/' . basename(__FILE__) . '?replaces=1');
@trigger_error('second', E_USER_WARNING);
restore_error_handler();

$t->assertSame('the inner request gave the worker another handler', $body, 'replaced');
$t->assertFalse('the one set for no errors heard none', OxphpDestructProbe::destructed('heard-for_nothing'));
$t->assertTrue('the other one hears', OxphpDestructProbe::destructed('heard-second'));

OxphpDestructProbe::reset($marks);
$t->done();
