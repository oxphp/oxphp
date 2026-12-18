<?php

declare(strict_types=1);

// A request that goes on after a fatal PHP itself caught, makes an object the
// worker keeps and then fails for good, takes no destructor from that object.
//
// On its way into a fatal the engine flags every object alive on the thread as
// already destructed, and the worker takes the flag back off those that were
// alive at the fatal. With two in one request and no park between them, what was
// made between the two was alive at the second alone.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/destruct_probe.php';

$t = new TestCase('fatal_after_a_swallowed_one_spares_the_destructor_of_what_was_made_between', 'fibers');

$marks = ['close_called', 'destroy_returned_1', 'left_the_park_1', 'go_on_1', 'kept'];
OxphpDestructProbe::reset($marks);
OxphpDestructProbe::$kept = null;

$body = fiber_inner_request('/tests/fibers/fixture_session_close_fatal.php?polls=0&keep=1&then=fatal');

$t->assertTrue('the inner request went on after a fatal inside session_destroy()', OxphpDestructProbe::destructed('destroy_returned_1'));
$t->assertTrue('made an object the worker holds', OxphpDestructProbe::$kept !== null);
$t->assertNotContains('and then failed', $body, 'went on');
OxphpDestructProbe::$kept = null;
$t->assertTrue('the destructor of that object ran as it was let go of', OxphpDestructProbe::destructed('kept'));

OxphpDestructProbe::reset($marks);
$t->done();
