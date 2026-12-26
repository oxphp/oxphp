<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// A change to a directive that travels with its request, paused inside the
// directive's handler, is still a change once the request resumes:
// ini_restore() puts it back.
//
// default_socket_timeout's handler warns about the unknown multiplier in "5x"
// before it stores the value, and the error handler here parks on a read of an
// inner request. Parking takes this request's travelling directives off the
// thread, this one among them, though its value is not in place yet. Put back
// there and left out of the set of changed directives, the entry would take the
// value as the engine finished the change, where neither ini_restore() nor the
// end of any request puts it back: every later request on the worker would run
// with it.

$t = new TestCase('ini_a_travelling_change_paused_in_its_handler_stays_a_change', 'fibers');

$name = 'default_socket_timeout';
$before = ini_get($name);

$warnings = 0;
$body = null;
set_error_handler(static function () use (&$warnings, &$body): bool {
    if ($warnings++ === 0) {
        $body = fiber_inner_request('/?action=is_worker');
    }
    return true;
}, E_WARNING);
ini_set($name, '5x');
$set = ini_get($name);
restore_error_handler();

ini_restore($name);
$restored = ini_get($name);

$t->assertTrue('the worker starts with another value', $before !== '5x');
$t->assertTrue(
    'the handler warned and this request parked in it while the inner request ran',
    $warnings > 0 && is_string($body) && $body !== ''
);
$t->assertSame('the change took', $set, '5x');
$t->assertSame('and ini_restore() puts it back', $restored, $before);

$t->done();
