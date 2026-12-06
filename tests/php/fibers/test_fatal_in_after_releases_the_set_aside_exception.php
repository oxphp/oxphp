<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/recovery_probe.php';

// A decorated function throws, and its decorator's after(), which runs with
// that exception set aside, fatals. The worker recovers from the fatal and
// releases the exception, rather than holding it for as long as it serves.

$t = new TestCase('fatal_in_after_releases_the_set_aside_exception', 'fibers');

OxphpRecoveryProbe::reset();
$sock = recovery_inner_send('/tests/fibers/fixture_fatal_in_after_with_the_exception_set_aside.php');
$t->assertTrue('inner request socket connected', $sock !== false);

if ($sock !== false) {
    $resp = recovery_inner_read($sock);
    $t->meta('response', $resp);

    $t->assertContains('the inner request fataled', $resp, ' 500 ');
    $t->assertSame('its after() ran up to the fatal', OxphpRecoveryProbe::$stage, 'after-fataling');
    $t->assertNotNull('the function threw', OxphpRecoveryProbe::$setAside);
    $t->assertNull('the exception set aside for after() was released', OxphpRecoveryProbe::$setAside?->get());
}

$t->done();
