<?php

declare(strict_types=1);

// A request parked at a suspension point leaves behind, in the engine's own
// arrays for $_GET, $_POST and $_COOKIE, nothing of its own. PHP builds $_REQUEST
// from those arrays the first time a script names it, and a script the worker
// compiles between two slices — here in the destructor of what an ended request's
// async task held — can be the first. It must find none of the parked request's
// query or cookies there.
//
// Three rounds, as in fibers/test_parked_request_takes_its_superglobals_off_the_thread:
// the release can fall right after the inner request ends, before this one runs
// again. One round that finds them is enough to fail.
//
// First in its suite: nothing on the worker has named $_REQUEST yet, and nothing
// this request compiles does. The suite line gives it a query and a cookie.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/../fibers/fiber_park_registry.php';

$t = new TestCase('parked_slots_feed_no_request_superglobal_built_between_slices', 'workeroutside');
// TestCase sets handlers of its own, which would outlive this request on the
// worker and stand in front of the boot's.
restore_error_handler();
restore_exception_handler();

$rounds = [];
for ($round = 0; $round < 3; $round++) {
    $name = 'oxphp-slots-' . bin2hex(random_bytes(6));
    $file = sys_get_temp_dir() . '/' . $name;
    $inner = fiber_inner_request('/tests/workeroutside/fixture_request_built_between_slices.php?file=' . $name, 10.0);
    // Parked here, at every turn, while the task stops and its closure is released.
    for ($i = 0; $i < 150 && !is_file($file); $i++) {
        usleep(20_000);
        clearstatcache();
    }
    $seen = is_file($file) ? json_decode((string) file_get_contents($file), true) : null;
    if (is_file($file)) {
        unlink($file);
    }
    $rounds[] = ['inner' => $inner, 'keys' => $seen['keys'] ?? 'unread'];
}

$t->assertSame('every inner request ran to its end',
    array_column($rounds, 'inner'), ['dispatched', 'dispatched', 'dispatched']);
$t->assertSame('every destructor built $_REQUEST, and found it empty',
    array_column($rounds, 'keys'), [[], [], []]);
$t->assertSame('this request has its query back', $_GET['ox_slot'] ?? null, 'outer');
$t->assertSame('and its cookie', $_COOKIE['ox_slot_cookie'] ?? null, 'outer');

$t->done();
