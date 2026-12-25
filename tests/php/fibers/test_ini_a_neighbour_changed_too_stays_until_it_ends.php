<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// A directive that stays on the worker while its request is paused, and that
// two requests in flight have changed, is not put back from under the one still
// running when the other ends. Put back, a memory_limit this request raised
// would drop to the worker's while it still needs the room.
//
// This request raises memory_limit and renames the session cookie, then parks
// on a read of an inner request that sets the same two and ends inside the
// window. Both are left as the inner request set them: this request had changed
// them too, and is still in flight. memory_limit is set to the same value in
// both, a literal each time, as an application whose requests all raise it the
// same way does.

$t = new TestCase('ini_a_neighbour_changed_too_stays_until_it_ends', 'fibers');

$before = ini_get('memory_limit');

ini_set('memory_limit', '640M');
ini_set('session.name', 'OXPHPOUTERSID');

$body = fiber_inner_request('/tests/fibers/fixture_ini_changed_too.php');
$inner = json_decode($body, true);

$after = [
    'memory_limit' => ini_get('memory_limit'),
    'session.name' => ini_get('session.name'),
];

ini_restore('memory_limit');
ini_restore('session.name');

$t->assertTrue('the inner request answered with JSON', is_array($inner));
if (!is_array($inner)) {
    $t->meta('body', $body);
    $t->done();
}

$t->assertTrue('640M is not the limit the worker starts with', $before !== '640M');
$t->assertSame('the inner request set both', $inner, ['memory_limit' => '640M', 'session.name' => 'OXPHPINNERSID']);
$t->assertSame('memory_limit is still raised once the inner request has ended', $after['memory_limit'], '640M');
$t->assertSame(
    'and the session cookie name stands as the inner request left it, both having changed it',
    $after['session.name'],
    'OXPHPINNERSID'
);

$t->done();
