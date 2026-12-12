<?php
declare(strict_types=1);
require_once __DIR__ . '/../test_helper.php';

// Reads back the run profilerdepth/test_fiber_depth produced. Not profiled
// itself, so it adds no run of its own.

$t = new TestCase('fiber_depth_index', 'profilerdepth');

// The index line is written after the probe's response is sent; poll for it.
$dir = '/tmp/oxphp-profiles';
$run = null;
for ($attempt = 0; $attempt < 40 && $run === null; $attempt++) {
    $lines = is_file("$dir/index.json")
        ? file("$dir/index.json", FILE_IGNORE_NEW_LINES | FILE_SKIP_EMPTY_LINES)
        : [];
    foreach ($lines as $line) {
        $entry = json_decode($line, true);
        if (is_array($entry) && str_contains((string) ($entry['url'] ?? ''), 'test_fiber_depth.php')) {
            $run = $entry;
        }
    }
    if ($run === null) {
        usleep(50 * 1000);
    }
}

$t->assertTrue('index has the probe run', $run !== null);
$collapsed = (string) @file_get_contents($dir . '/' . ($run['run_id'] ?? '') . '.collapsed');

// The script's frame has no function name, so it is spelled {closure}.
$t->assertTrue(
    'the fiber\'s open calls take no level from the chain that resumes it',
    preg_match('/^main\(\);\{closure\};_pd_a;_pd_b \d+$/m', $collapsed) === 1
);
$t->assertFalse('the fourth level is not recorded', str_contains($collapsed, '_pd_c'));
$t->assertTrue('the run counts it', ($run['depth_dropped'] ?? 0) >= 1);
$t->assertSame('every recorded call closed', $run['leaked_count'] ?? null, 0);

$t->done();
