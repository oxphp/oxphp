<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// A request's first change of a directive, paused inside its handler while
// another request sets the directive too, is what the directive holds from then
// on, and the other request's value is let go of.
//
// PHP finishes the paused change by what it read before the pause, when the
// directive had not been changed. From 8.5 it takes the other request's value for
// one the handler stored itself and drops the change; 8.4 replaces it without
// letting go of it.

$t = new TestCase('ini_a_first_change_paused_in_its_handler_takes_over_a_neighbours', 'fibers');

$refcount = static function (string $value): int {
    ob_start();
    debug_zval_dump($value);
    return preg_match('/refcount\((\d+)\)/', (string) ob_get_clean(), $m) ? (int) $m[1] : -1;
};

$name = 'session.use_only_cookies';
$entry = ini_get($name);

$innerBody = null;
set_error_handler(static function () use (&$innerBody): bool {
    $innerBody ??= fiber_inner_request(
        '/tests/fibers/fixture_ini_use_only_cookies_changed_again.php?how=set'
    );
    return true;
}, E_DEPRECATED);
$mine = str_repeat('0', 1500);
ini_set($name, $mine);
restore_error_handler();

$t->assertSame(
    'this request parked in the handler while the inner request set the directive',
    json_decode((string) $innerBody, true),
    ['length' => 701]
);
$t->assertTrue('this request\'s change is what the directive holds', ini_get($name) === $mine);

// Held as the inner request's value is: once in $sharedState.
$sharedState['ini_control'] = str_repeat('1', 701);
$t->assertSame(
    'and the inner request\'s value was let go of',
    $refcount($sharedState['ini_neighbours_value']),
    $refcount($sharedState['ini_control'])
);
unset($sharedState['ini_control'], $sharedState['ini_neighbours_value']);

ini_restore($name);
$t->assertSame('ini_restore() puts it back', ini_get($name), $entry);

$t->done();
