<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/ini_put_back_probe.php';

// Follows fibers/test_ini_put_back_lets_go_of_an_error_handler_it_calls, twice:
// a handler left standing one reference short is freed by the first request
// that calls it, and called freed by the next. Read, and warned, before the
// TestCase is made: its constructor sets an error handler of its own, one that
// throws on any error. The warning is silenced so that, with no handler
// standing, nothing of it reaches the body; a handler is called whatever the
// level.

$inTheWindow = OxphpIniPutBackProbe::$callsInTheWindow;
$toStringRan = OxphpIniPutBackProbe::$toStringRan;
$released = OxphpIniPutBackProbe::$calledHandlerReleased;
$before = OxphpIniPutBackProbe::$calledHandlerCalls;
@trigger_error('raised after the put-back', E_USER_WARNING);
$after = OxphpIniPutBackProbe::$calledHandlerCalls;

$t = new TestCase('ini_put_back_lets_go_of_an_error_handler_it_calls_probe', 'fibers');

$t->assertSame('the destructor the put-back ran called the handler it set', $inTheWindow, 1);
$t->assertTrue('the exception it threw had a fatal as it was reported', $toStringRan);
$t->assertTrue('the handler has been let go of', $released);
$t->assertSame('a warning raised since does not reach it', $after, $before);

// Back to what the put-back left, for the next run to warn under.
restore_error_handler();

$t->done();
