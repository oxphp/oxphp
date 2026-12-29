<?php

declare(strict_types=1);

// A change of a directive the bootstrap left paused inside its handler, in a Fiber a request
// resumes. What the directive held as the bootstrap ended is by then what every request
// starts with, in a copy the worker keeps. The change finishes as one of the request that
// resumes it: the directive holds it, goes back to what the bootstrap left with it, and each
// value is let go of once.
//
// Without a step this arms tests/fixtures/worker/boot_ini_paused.php and retires the worker;
// ?step=resume is the first request of the worker that booted with it, ?step=after the one
// after it, which retires the worker in turn: the values the bootstrap gave are its own.
//
// A reference too few is what frees a string a script still holds, so it is counted.

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('ini_a_change_paused_at_boot_finishes_in_a_request', 'fibers');
$armed = sys_get_temp_dir() . '/oxphp-entry-boot-ini-paused.armed';
$step = $_GET['step'] ?? '';

if ($step === '') {
    touch($armed);
    $t->assertTrue('armed', is_file($armed));
    OxPHP\Server\Worker::current()->scheduleExit();
    $t->done();
}

$t->assertTrue('the worker booted with it', class_exists('OxphpIniPausedAtBoot', false));

if ($step === 'resume') {
    $t->assertFalse('and had sent no headers, past which the session module refuses a change',
        OxphpIniPausedAtBoot::$headersSent);
    foreach (OxphpIniPausedAtBoot::$changes as $name => $change) {
        $second = OxphpIniPausedAtBoot::DIRECTIVES[$name][1];
        $t->assertTrue("the change of $name is paused in its handler", $change->isSuspended());
        $t->assertSame('the directive holds what the bootstrap left',
            OxphpIniPausedAtBoot::reads($name), OxphpIniPausedAtBoot::$baseline[$name]);
        $change->resume();
        $t->assertTrue('the change has finished', $change->isTerminated());
        $t->assertSame('and is what the directive holds', OxphpIniPausedAtBoot::reads($name), "1600 $second");
    }
    $t->done();
}

OxPHP\Server\Worker::current()->scheduleExit();
foreach (OxphpIniPausedAtBoot::$baseline as $name => $value) {
    $t->assertSame("$name is back at what the bootstrap left", OxphpIniPausedAtBoot::reads($name), $value);
}
foreach (OxphpIniPausedAtBoot::$free as $which => $references) {
    $t->assertSame("the value of $which was let go of once",
        OxphpIniPausedAtBoot::references($which), $references);
}
$t->done();
