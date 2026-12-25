<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/ini_put_back_probe.php';

// Follows fibers/test_ini_put_back_lets_go_of_an_error_handler_it_sets, which
// left two error handlers on the thread, the later standing over the earlier.
// Read before the TestCase is made: its constructor sets an error handler of
// its own.

$ran = OxphpIniPutBackProbe::$handlerSetterRan;
$released = OxphpIniPutBackProbe::$windowHandlerReleased;

restore_error_handler();
$standing = set_error_handler(null);

$t = new TestCase('ini_put_back_lets_go_of_an_error_handler_it_sets_probe', 'fibers');

$t->assertTrue('the destructor the put-back ran set an error handler', $ran);
$t->assertTrue(
    'restore_error_handler() brings back the handler set before the last one',
    $standing === OxphpIniPutBackProbe::$earlierHandler
);
$t->assertTrue('and the handler the destructor set has been let go of', $released);

$t->done();
