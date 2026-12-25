<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// A request paused inside the handler of a directive it is changing still owns
// that change, so another request that ends in the meantime leaves it alone.
//
// Disabling session.use_only_cookies raises a deprecation from inside the
// directive's handler, before the engine has stored the new value. The error
// handler here parks on a read of an inner request, which ends while this one
// is paused there. Put back by that end, the directive would leave the set of
// changed ones and then take this request's value as the engine finished the
// change, where neither ini_restore() nor the end of any request puts it back.

$t = new TestCase('ini_a_change_paused_in_its_handler_stays_its_requests', 'fibers');

$name = 'session.use_only_cookies';
$before = ini_get($name);

$deprecations = 0;
$body = null;
set_error_handler(static function () use (&$deprecations, &$body): bool {
    if ($deprecations++ === 0) {
        $body = fiber_inner_request('/?action=is_worker');
    }
    return true;
}, E_DEPRECATED);
ini_set($name, '0');
$set = ini_get($name);
restore_error_handler();

ini_restore($name);
$restored = ini_get($name);

$t->assertSame('the worker starts with the directive on', $before, '1');
$t->assertTrue(
    'the handler raised the deprecation and this request parked in it while the inner request ran',
    $deprecations > 0 && is_string($body) && $body !== ''
);
$t->assertSame('the change took', $set, '0');
$t->assertSame('and ini_restore() puts it back', $restored, $before);

$t->done();
