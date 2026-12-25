<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// A request whose change another request has put back no longer holds the
// directive. ini_restore() in one request takes a directive back to the value
// the worker started with, from under every request in flight, and the engine
// then has nothing to put back for this request's own ini_restore(). Held, the
// directive would stand as any later request left it for as long as this one is
// in flight.
//
// This request raises memory_limit and renames the session cookie, then parks
// twice: on an inner request that changes both and puts them back with
// ini_restore(), and on one that changes both and ends without putting them
// back. Once the second has ended, both must be back at the values this request
// started with.

$t = new TestCase('ini_restored_by_a_neighbour_is_held_no_longer', 'fibers');

$read = static fn (): array => [
    'memory_limit' => ini_get('memory_limit'),
    'session.name' => ini_get('session.name'),
];

$before = $read();

ini_set('memory_limit', '640M');
ini_set('session.name', 'OXPHPOUTERSID');

$restoredBody = fiber_inner_request('/tests/fibers/fixture_ini_set_and_restored.php');
$restored = json_decode($restoredBody, true);
$afterRestore = $read();

$changedBody = fiber_inner_request('/tests/fibers/fixture_ini_changed_too.php');
$changed = json_decode($changedBody, true);
$after = $read();

$t->assertTrue('the first inner request answered with JSON', is_array($restored));
$t->assertTrue('the second inner request answered with JSON', is_array($changed));
if (!is_array($restored) || !is_array($changed)) {
    $t->meta('bodies', [$restoredBody, $changedBody]);
    $t->done();
}

$t->assertTrue('640M is not the limit the worker starts with', $before['memory_limit'] !== '640M');
$t->assertSame('the first put both back to the values the worker starts with', $restored, $before);
$t->assertSame('from under this request as well', $afterRestore, $before);
$t->assertSame(
    'the second set both',
    $changed,
    ['memory_limit' => '640M', 'session.name' => 'OXPHPINNERSID']
);
$t->assertSame('both are back at the values this request started with', $after, $before);

$t->done();
