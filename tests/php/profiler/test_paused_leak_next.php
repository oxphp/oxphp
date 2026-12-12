<?php
declare(strict_types=1);
require_once __DIR__ . '/../test_helper.php';

// Triggered through the header, right after profiler/test_paused_leak_finish
// on the same worker thread. That request paused the observer and answered
// early; nothing it left behind may keep this one from being profiled.
// profiler/test_early_send_index reads the run back.

$t = new TestCase('paused_leak_next', 'profiler');

function _pln_marker(int $n): int { return $n + 1; }

$t->assertTrue('profile is active', OxPHP\Profile\is_active());
_pln_marker(1);

$t->done();
