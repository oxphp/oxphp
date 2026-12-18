<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/error_mode_probe.php';

// The server keeps a record of a limited number of calls of an error handler, and
// the record of a handler the request took off is given up with it. So a request
// that has called many, one after another, still lends the worker the handler it
// is parked inside the call of. The other request here sets nine in turn, each
// heard once and removed, and parks inside the ninth call. With ?fibers=1 it has one
// heard in nine Fibers, and then parks inside its own call of it.

$run = bin2hex(random_bytes(4));
$in = static fn (): bool => OxphpErrorModeProbe::$inWindow["saturated-$run"] ?? false;

$fibers = isset($_GET['fibers']);
$parked = OxphpErrorModeProbe::send("mode=turns&run=$run" . ($fibers ? '&fibers=1' : ''), 'fixture_error_handler_park.php');
for ($i = 0; $i < 100 && !$in(); $i++) {
    usleep(20_000);
}
$before = $in();
// Read without changing it: set and put straight back.
$standing = set_error_handler(null);
restore_error_handler();
$inCall = $before && $in();
$parkedResp = OxphpErrorModeProbe::read($parked);

$t = new TestCase('error_handler_is_lent_after_the_request_took_many_off' . ($fibers ? '_fibers' : ''), 'fibers');

$t->assertTrue('premise: the other request was parked inside its ninth call while this one looked', $inCall);
$t->assertSame(
    "the ninth one's handler stands for this one",
    $standing instanceof OxphpErrorHandlerCollector ? "handler-{$standing->id}" : get_debug_type($standing),
    'handler-9'
);
$t->assertContains('the other request ran to its end', $parkedResp, "DONE\n");

$t->done();
