<?php

declare(strict_types=1);

// The callback assert() calls is the one the bootstrap set last, with
// assert_options() over an assert.callback it had set with ini_set(). Taking the
// bootstrap's ini settings for the baseline does not put the directive's own back
// in its place.

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('boot_assert_callback_outlives_the_baseline', 'workeroutside');
// TestCase sets handlers of its own, which would outlive this request on the
// worker and stand in front of the boot's.
restore_error_handler();
restore_exception_handler();

$t->assertTrue('the directive reads what the bootstrap gave it',
    str_starts_with((string) ini_get('assert.callback'), 'oxidle'));

$calls = OxphpIniIdleProbe::$assertCalls;
$failed = false;
try {
    assert($t === null);
} catch (Throwable) {
    $failed = true;
}
$t->assertTrue('an assertion fails', $failed);
$t->assertSame('and the bootstrap\'s callback is called', OxphpIniIdleProbe::$assertCalls, $calls + 1);

$t->done();
