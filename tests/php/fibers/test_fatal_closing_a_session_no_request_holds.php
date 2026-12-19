<?php

declare(strict_types=1);

// A fatal in the save handler of a session the worker closes itself, left open by
// what ran after its request had given its own session back, takes no destructor
// from what other requests or the worker hold.
//
// On its way into a fatal the engine flags every object alive on the thread as
// already destructed. No request is there to fail for this one, so nothing that
// ends one takes the flag back.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/destruct_probe.php';

$t = new TestCase('fatal_closing_a_session_no_request_holds', 'fibers');

$marks = ['close_called', 'session_opened', 'parked', 'kept'];
OxphpDestructProbe::reset($marks);
$parked = new OxphpDestructProbe('parked');
OxphpDestructProbe::$kept = new OxphpDestructProbe('kept');

$body = fiber_inner_request('/tests/fibers/fixture_session_opened_past_the_end.php');

unset($parked);
OxphpDestructProbe::$kept = null;

$t->assertContains('the inner request reached its end', $body, 'went on');
$t->assertTrue('a session was opened as it ended', OxphpDestructProbe::destructed('session_opened'));
$t->assertTrue('and closed through the handler that fatals', OxphpDestructProbe::destructed('close_called'));
$t->assertTrue("the destructor of this request's object ran", OxphpDestructProbe::destructed('parked'));
$t->assertTrue("the destructor of the worker's object ran", OxphpDestructProbe::destructed('kept'));

OxphpDestructProbe::reset($marks);
$t->done();
