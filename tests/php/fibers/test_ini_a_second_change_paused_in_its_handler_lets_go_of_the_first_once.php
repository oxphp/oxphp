<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// A second change of a directive, paused inside its handler while another
// request puts the directive back (?how=restore) or sets a value of its own
// (?how=set): the value of the first change is let go of once, and the second
// change is what the directive holds.
//
// The other request releases the first value as it takes the directive over. PHP
// has the pointer to it from before the pause and, from 8.5, releases it as it
// stores the second. A reference too few is what frees a string a script still
// holds, so it is counted here: this request holds two of its own to the first
// value, which keeps it whole for the counting either way.

$t = new TestCase('ini_a_second_change_paused_in_its_handler_lets_go_of_the_first_once', 'fibers');

$refcount = static function (string $value): int {
    ob_start();
    debug_zval_dump($value);
    return preg_match('/refcount\((\d+)\)/', (string) ob_get_clean(), $m) ? (int) $m[1] : -1;
};

$name = 'session.use_only_cookies';
$how = ($_GET['how'] ?? '') === 'set' ? 'set' : 'restore';

$first = str_repeat('0', 1500);
$held = [$first, [$first]];
$free = $refcount($first);

set_error_handler(static fn (): bool => true, E_DEPRECATED);
ini_set($name, $first);
restore_error_handler();
$t->assertSame('the first change holds a reference to its value', $refcount($first), $free + 1);

$innerBody = null;
set_error_handler(static function () use (&$innerBody, $how): bool {
    $innerBody ??= fiber_inner_request(
        '/tests/fibers/fixture_ini_use_only_cookies_changed_again.php?how=' . $how
    );
    return true;
}, E_DEPRECATED);
$second = str_repeat('0', 1499) . 'x';
ini_set($name, $second);
restore_error_handler();

$inner = json_decode((string) $innerBody, true);
$t->assertSame(
    'this request parked in the handler while the inner request changed the directive',
    $inner,
    ['length' => $how === 'set' ? 701 : 1]
);
$t->assertSame('the value of the first change was let go of once', $refcount($first), $free);
$t->assertSame('the second change is what the directive holds', ini_get($name) === $second, true);

ini_restore($name);
$t->assertSame('and ini_restore() puts it back', ini_get($name), '1');

$t->done();
