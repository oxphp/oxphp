<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// A change paused inside its directive's handler, which another request puts
// back in the meantime, is this request's change once it completes: it holds
// while other requests end, and ini_restore() puts it back.
//
// Disabling session.use_only_cookies raises a deprecation from inside the
// handler, before the engine has stored the new value, and the error handler
// here parks on an inner request that puts the directive back to the value the
// worker starts with: with ini_restore() for ?how=restore, by setting that value
// again for ?how=set. Either takes the entry out of the set of changed
// directives and this request off those that changed it, and the engine then
// completes this request's change on the entry all the same. Left out of the
// set, the value would outlast this request on the worker; left unnoted, the end
// of another request would put it back under this one.

$t = new TestCase('ini_a_change_paused_in_its_handler_outlives_a_neighbours_put_back', 'fibers');

$name = 'session.use_only_cookies';
$before = ini_get($name);
$t->assertSame('the worker starts with the directive on', $before, '1');

$how = ($_GET['how'] ?? '') === 'set' ? 'set' : 'restore';
$deprecations = 0;
$innerBody = null;
set_error_handler(static function () use (&$deprecations, &$innerBody, $how): bool {
    if ($deprecations++ === 0) {
        $innerBody = fiber_inner_request(
            '/tests/fibers/fixture_ini_use_only_cookies_put_back.php?how=' . $how
        );
    }
    return true;
}, E_DEPRECATED);
ini_set($name, '0');
$set = ini_get($name);
restore_error_handler();

$neighbourBody = fiber_inner_request('/?action=is_worker');
$held = ini_get($name);

ini_restore($name);
$restored = ini_get($name);

$inner = is_string($innerBody) ? json_decode($innerBody, true) : null;
$t->assertSame(
    'this request parked in the handler while the inner request put the directive back',
    $inner,
    [$name => $before]
);
$t->assertTrue('a neighbour ended while this request was in flight', $neighbourBody !== '');
$t->assertSame('the change took', $set, '0');
$t->assertSame("and held past the neighbour's end", $held, '0');
$t->assertSame('and ini_restore() puts it back', $restored, $before);

$t->done();
