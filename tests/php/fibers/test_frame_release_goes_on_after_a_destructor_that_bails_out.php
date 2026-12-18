<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/write_cancel_probe.php';
require_once __DIR__ . '/release_probe.php';

// A stream whose client has gone is ended at its next write, and the worker gives
// back what its frames held, running the destructors of the objects that go. One
// that throws, calls exit() or raises a fatal leaves the release for good, with
// no frame beneath it to return to. The release goes on from the value after it:
// the next variable, the next argument, the next frame, and finds the thread as the
// destructor found it. Left there, everything the frames still held stayed on the
// worker until it was replaced.
//
// A fatal has PHP run no destructor of an object alive at that moment, so the
// others are released without theirs, unless the fatal is displayed: that is a
// write to the client that has gone, which ends it before PHP gets there.

$t = new TestCase('frame_release_goes_on_after_a_destructor_that_bails_out', 'fibers');

// Innermost first, the order the frames are released in.
$places = ['generator', 'internal', 'argument', 'loop', 'extra', 'symbol', 'local', 'script'];
$held = ['script', 'local', 'waiting', 'symbol', 'extra', 'loop', 'argument', 'internal', 'generator'];

foreach (['throw' => $places, 'exit' => $places, 'fatal' => $places, 'quiet-fatal' => ['generator']] as $how => $left) {
    OxphpReleaseProbe::reset();
    if (!write_cancel_stage($t, $how, "?how={$how}", 'fixture_release_interrupted.php')) {
        continue;
    }
    $t->assertTrue("{$how}: the request ended", write_cancel_wait(static fn (): bool => OxphpReleaseProbe::$ended, 6.0));
    $t->assertSame("{$how}: at the write", OxphpWriteCancelProbe::$stage, 'before-write');
    $t->assertSame("{$how}: every place held an object", array_keys(OxphpReleaseProbe::$held), $held);
    $t->assertSame("{$how}: the destructors that ran, and left the release", OxphpReleaseProbe::$left, $left);
    $t->assertSame("{$how}: nothing the frames held outlives the request", OxphpReleaseProbe::stillHeld(), []);
    $t->assertNotNull("{$how}: what the test holds too was given up once by each", OxphpReleaseProbe::$sharedIs?->get());
    $t->assertSame(
        "{$how}: each destructor found the thread as the first did",
        array_values(array_unique(OxphpReleaseProbe::$found)),
        ['in the fiber, collector on']
    );
}

$t->done();
