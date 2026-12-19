<?php

declare(strict_types=1);

// The worker's error handler hears errors again after a fatal raised while PHP
// was showing the errors it had kept from a compilation.
//
// From PHP 8.5, a fatal raised while errors are being kept shows the kept ones
// first, with the error handler's level lowered to nothing so that no user code
// hears them, and raises it again once they are shown. A fatal in an output
// handler the display runs never lets it. The level belongs to the handler, and
// on a worker both are every later request's too.
//
// This request sets a handler and parks on the inner request's answer, which
// fails that way, with ?pair=1 past a handler the output handler set and took off
// again, which carries the lowered level through PHP's own stack. With ?caught=1 PHP
// catches the fatal itself, and the inner request does the same after it. PHP 8.4
// keeps no errors over a fatal, and only the handler's being heard is asserted there.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/destruct_probe.php';

$mode = isset($_GET['pair']) ? 'pair' : (isset($_GET['caught']) ? 'caught' : '');
$t = new TestCase(rtrim("error_handler_hears_after_a_fatal_while_recorded_errors_show_$mode", '_'), 'fibers');

OxphpDestructProbe::reset(['went_on']);
$heard = [];
set_error_handler(static function (int $severity, string $message) use (&$heard): bool {
    $heard[] = $message;

    return true;
}, E_ALL & ~E_USER_NOTICE);

$body = fiber_inner_request('/tests/fibers/fixture_recorded_error_fatal.php' . ($mode !== '' ? "?$mode=1" : ''), 10.0);

$heardInner = $heard;
$heard = [];
ob_start();
trigger_error('after', E_USER_WARNING);
@trigger_error('masked', E_USER_NOTICE);
$shown = (string) ob_get_clean();
restore_error_handler();

if ($mode === 'caught') {
    $t->assertTrue('the inner request went on', OxphpDestructProbe::destructed('went_on'));
    $t->assertContains('and the handler heard what it raised then', implode("\n", $heardInner), 'caught');
} else {
    $t->assertNotContains('the inner request failed before its end', $body, 'not reached');
}
if (PHP_VERSION_ID >= 80500) {
    $t->assertTrue('inside an output handler showing a kept error', OxphpDestructProbe::destructed('recorded_shown'));
}
$t->assertSame("this request's handler hears the errors it was set for, and no others", $heard, ['after']);
$t->assertSame('which PHP reports nowhere else', $shown, '');

OxphpDestructProbe::reset(['went_on']);
$t->done();
