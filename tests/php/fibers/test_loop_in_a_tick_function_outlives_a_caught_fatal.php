<?php

declare(strict_types=1);

// An entry script can enter the serve loop from inside a call PHP blocks fiber
// switching for, a declare(ticks) function here. The block is that call's, and
// PHP lifts it as the call returns: taking it off with what a fatal between two
// requests left would have PHP lift one more than there is, and no Fiber would
// start on the thread again.
//
//   ?step=arm    has the worker that replaces this one enter its loop so;
//                fixture_header_callback_left_fatal.php?do=caught then leaves it
//                the fatal, and fixture_tick_fatal.php?registered=1 one inside
//                another tick function, registered ahead of the loop;
//   ?step=ticks  is a request after those that runs the tick functions, and not the
//                one the loop is in, which would enter the loop again;
//   ?step=leave  is the request after that, and ends that worker;
//   ?step=read   reads what the entry script found after the loop.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/tick_probe.php';
require_once __DIR__ . '/tick_probe_run.inc.php';

$step = (string) ($_GET['step'] ?? '');
$entry = sys_get_temp_dir() . '/oxphp-entry-loop-in-a-tick';
$marks = ['left_destructed', 'compile-failed'];
$t = new TestCase('loop_in_a_tick_function_outlives_a_caught_fatal_' . $step, 'fibers');

if ($step === 'arm') {
    OxphpDestructProbe::reset($marks);
    foreach (["$entry.said", "$entry.boot"] as $file) {
        if (is_file($file)) {
            unlink($file);
        }
    }
    $t->assertTrue('the next worker is told', touch("$entry.armed"));
    OxPHP\Server\Worker::current()->scheduleExit();
} elseif ($step === 'ticks') {
    OxphpTickProbe::$calls = 0;
    $thrown = null;
    try {
        oxphp_tick_probe_run();
    } catch (Error $e) {
        $thrown = $e->getMessage();
    }
    $t->assertNull('the function the loop is in is not entered again', $thrown);
    $t->assertGreaterThan('the one the fatal was in is', OxphpTickProbe::$calls, 0);
    unregister_tick_function([OxphpTickProbe::class, 'tick']);
} elseif ($step === 'leave') {
    $error = null;
    try {
        (new Fiber(static fn () => null))->start();
    } catch (FiberError $e) {
        $error = $e->getMessage();
    }
    $t->assertSame('fiber switching is blocked all through the loop', $error, 'Cannot switch fibers in current execution context');
    $t->assertTrue('the worker let go of what the request before it left', OxphpDestructProbe::destructed('left_destructed'));
    $t->assertTrue('and PHP caught the fatal in it', OxphpDestructProbe::destructed('compile-failed'));
    $t->assertFalse(
        'a shutdown function the entry script registered has not run with a request',
        is_file("$entry.boot")
    );
    OxPHP\Server\Worker::current()->scheduleExit();
} else {
    $said = null;
    $deadline = microtime(true) + 5.0;
    while ($said === null && microtime(true) < $deadline) {
        clearstatcache();
        if (is_file("$entry.said")) {
            $said = (string) file_get_contents("$entry.said");
        } else {
            usleep(10_000);
        }
    }
    $t->assertSame('a Fiber starts once the tick function has returned', $said, 'started');
    // Later than that: shutdown functions run as the script ends.
    while (!is_file("$entry.boot") && microtime(true) < $deadline) {
        usleep(10_000);
        clearstatcache();
    }
    $t->assertTrue('and the entry script\'s shutdown function ran as the script ended', is_file("$entry.boot"));
    foreach (["$entry.said", "$entry.boot", sys_get_temp_dir() . '/oxphp-left-'] as $file) {
        if (is_file($file)) {
            unlink($file);
        }
    }
    OxphpDestructProbe::reset($marks);
}

$t->done();
