<?php

declare(strict_types=1);

// A destructor the worker runs with no request on it can leave something behind
// in its turn: an object in $_GET, a shutdown function, an output buffer. None of
// it is the next request's, and neither is a fatal as it goes: the worker stays,
// the next request is answered, and its response has nothing in it of either.
//
//   ?leave=get, ?leave=shutdown, ?leave=buffer  leaves one so, with &late=1 from
//                                               the last destructor it runs;
//   (none)                                      is the request after that.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/destruct_probe.php';

$marks = ['left_destructed', 'beside_destructed'];

if (isset($_GET['leave'])) {
    OxphpDestructProbe::reset($marks);
    $_GET['do'] = $_GET['leave'];
    include __DIR__ . '/fixture_header_callback_left_fatal.php';

    return;
}

$t = new TestCase('what_a_destructor_leaves_between_requests_is_nobodys', 'fibers');
// On a worker that has been replaced neither is marked.
$t->assertTrue('the destructor ran on this worker', OxphpDestructProbe::destructed('left_destructed'));
$t->assertTrue('and what it left was let go of', OxphpDestructProbe::destructed('beside_destructed'));
$t->assertSame('no buffer stands', ob_get_level(), 0);
OxphpDestructProbe::reset($marks);
$t->done();
