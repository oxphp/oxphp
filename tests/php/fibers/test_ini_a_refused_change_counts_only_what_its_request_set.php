<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// A change its handler refuses leaves this request counted as having changed the
// directive only for a value this request set while the handler ran.
//
// session.sid_length's handler raises its deprecation before it checks the
// range, and 10 is then refused. From the deprecation, the error handler here
// sets the directive to 40 itself for ?by=self, or parks on an inner request that
// sets it to 48 for ?by=other. Its own 40 is this request's, so the end of
// another request while this one is in flight must leave it alone. The inner
// request's 48 is not, so once this request's change is refused the next end of
// another request puts it back.

$t = new TestCase('ini_a_refused_change_counts_only_what_its_request_set', 'fibers');

$name = 'session.sid_length';
$before = ini_get($name);
$self = ($_GET['by'] ?? '') !== 'other';
$set = $self ? '40' : '48';

$deprecations = 0;
$inner = null;
set_error_handler(static function (int $type) use (&$deprecations, &$inner, $name, $self): bool {
    if ($type === E_DEPRECATED && $deprecations++ === 0) {
        // Silenced: an error raised in here goes to PHP's own handler, which
        // would print the deprecation 40 raises into the response.
        $inner = $self
            ? @ini_set($name, '40')
            : json_decode(fiber_inner_request('/tests/fibers/fixture_ini_sid_length_set.php'), true);
    }
    return true;
});
$refused = ini_set($name, '10');
$afterRefusal = ini_get($name);
restore_error_handler();

$neighbourBody = fiber_inner_request('/?action=is_worker');
$afterNeighbour = ini_get($name);

ini_restore($name);
$restored = ini_get($name);

$t->assertTrue('the worker starts with neither value', !in_array($before, ['10', '40', '48'], true));
$t->assertSame(
    $self ? 'the change made inside the handler took' : 'the inner request set the directive while this one was parked',
    $inner,
    $self ? $before : [$name => '48']
);
$t->assertSame('the outer change was refused', $refused, false);
$t->assertSame('leaving the value set inside it', $afterRefusal, $set);
$t->assertTrue('a neighbour ended while this request was in flight', $neighbourBody !== '');
$t->assertSame(
    $self ? 'which left it alone' : 'which put it back',
    $afterNeighbour,
    $self ? '40' : $before
);
$t->assertSame('and ini_restore() leaves the value the worker starts with', $restored, $before);

$t->done();
