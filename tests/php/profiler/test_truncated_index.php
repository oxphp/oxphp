<?php
declare(strict_types=1);
require_once __DIR__ . '/../test_helper.php';

// Reads back the runs the five preceding probes produced. This request is
// not profiled itself (no start(), no trigger), so it adds no run of its own.
//
// What it pins: the span cap is reported all the way out to the artefacts
// operators read — the `truncated` field of an index.json entry and the
// oxphp_profiler_truncated_total counter on /metrics — and it is reported
// for the run that hit the cap and for no other.

$t = new TestCase('truncated_index', 'profiler');

// The index entry is written from a tokio::spawn fan-out after the response
// is sent, so the last probe's line need not be on disk when this request
// starts. Poll for it instead of sleeping a fixed amount: the wait is a
// scheduling race with no known duration, and a fixed sleep either wastes
// it or is too short on a loaded machine. A run that never shows up is a
// real failure and the assertions below report it as one — the disk writer
// also sheds runs above PROFILER_DISK_MAX_PER_SEC and announces that only
// at WARN, which this profile's LOG_LEVEL drops, so the missing line is the
// only signal that reaches the test.
$dir = '/tmp/oxphp-profiles';
$probes = ['under_cap', 'deep_stack', 'fiber_cut', 'over_cap', 'after_cap'];

/** @var array<string, array<string, mixed>> $runs keyed by the probe's script name */
$runs = [];
for ($attempt = 0; $attempt < 40; $attempt++) {
    $runs = [];
    $lines = is_file("$dir/index.json")
        ? file("$dir/index.json", FILE_IGNORE_NEW_LINES | FILE_SKIP_EMPTY_LINES)
        : [];
    foreach ($lines as $line) {
        $entry = json_decode($line, true);
        if (!is_array($entry) || !isset($entry['url'])) {
            continue;
        }
        foreach ($probes as $probe) {
            if (str_contains((string) $entry['url'], "test_truncated_$probe.php")) {
                $runs[$probe] = $entry;
            }
        }
    }
    if (count($runs) === count($probes)) {
        break;
    }
    usleep(50 * 1000);
}

$t->assertTrue('index has the under-cap run', isset($runs['under_cap']));
$t->assertTrue('index has the deep-stack run', isset($runs['deep_stack']));
$t->assertTrue('index has the fiber-cut run', isset($runs['fiber_cut']));
$t->assertTrue('index has the over-cap run', isset($runs['over_cap']));
$t->assertTrue('index has the after-cap run', isset($runs['after_cap']));

// The cap fired: the run says so, and its tree stops exactly at the cap.
$t->assertSame('over-cap run is truncated', $runs['over_cap']['truncated'] ?? null, true);
$t->assertSame('over-cap run stops at the cap', $runs['over_cap']['span_count'] ?? null, 500);
// The call the cap kept out returned into the recorded _oc_run without
// closing it: _oc_run's span ends after its 20 ms sleep.
$over_collapsed = (string) @file_get_contents($dir . '/' . ($runs['over_cap']['run_id'] ?? '') . '.collapsed');
$run_us = preg_match('/^main\(\);_oc_run (\d+)$/m', $over_collapsed, $m) ? (int) $m[1] : -1;
$t->assertGreaterThan('over-cap run keeps the capped frame open to its return', $run_us, 15000);

// And it fires for nothing else: a small run, and a run 140 frames deep —
// past the bridge's 128-entry open-frame mirror — are both untruncated.
$t->assertSame('under-cap run is not truncated', $runs['under_cap']['truncated'] ?? null, false);
$t->assertSame('deep-stack run is not truncated', $runs['deep_stack']['truncated'] ?? null, false);
// And it does not latch: the run that follows the truncated one on the same
// worker is clean again.
$t->assertSame('run after the truncated one is not truncated', $runs['after_cap']['truncated'] ?? null, false);
$t->assertTrue(
    'deep-stack run stayed under the cap',
    isset($runs['deep_stack']['span_count']) && $runs['deep_stack']['span_count'] < 500
);
// What the depth costs is counted on its own: the frames past the mirror are
// not in the tree and depth_dropped says how many, while every frame that is
// in the tree was closed by its own return, so nothing is force-closed.
// Exactly twelve: 140 frames against 128 entries. The probe script's own
// top-level frame takes no entry — this profile is Traditional mode, its begin
// fires before start() raises the mode — so the chain starts at depth 0.
$t->assertSame('deep-stack run counts the frames past the mirror',
    $runs['deep_stack']['depth_dropped'] ?? null, 12);
$t->assertSame('deep-stack run leaked nothing', $runs['deep_stack']['leaked_count'] ?? null, 0);
// The outermost call sleeps 20 ms after the chain returns. Its span ends at
// its own return only if no unrecorded frame's return closed a recorded one;
// otherwise the closes shift up the chain and it ends before the sleep.
$collapsed = (string) @file_get_contents($dir . '/' . ($runs['deep_stack']['run_id'] ?? '') . '.collapsed');
$outer_us = preg_match('/^main\(\);_ds_rec (\d+)$/m', $collapsed, $m) ? (int) $m[1] : -1;
$t->assertGreaterThan('deep-stack outermost span covers its sleep', $outer_us, 15000);
// A call the full mirror kept out stays cut after a fiber's return frees
// entries: _fc_rec(1), _fc_rec(0), and what _fc_rec(0) does once the fiber
// has returned — _fc_leaf, and a second fiber's closure and _fc_in_fiber.
// The cut ends with the call: _fc_after, made by the recorded _fc_rec(2)
// after it, is in the tree.
$cut_collapsed = (string) @file_get_contents($dir . '/' . ($runs['fiber_cut']['run_id'] ?? '') . '.collapsed');
$t->assertSame('fiber-cut run counts the cut calls', $runs['fiber_cut']['depth_dropped'] ?? null, 5);
$t->assertSame('fiber-cut run leaked nothing', $runs['fiber_cut']['leaked_count'] ?? null, 0);
$t->assertSame('fiber-cut run is not truncated', $runs['fiber_cut']['truncated'] ?? null, false);
$t->assertFalse('a call made in a cut call is not recorded', str_contains($cut_collapsed, '_fc_leaf'));
$t->assertFalse('nor is a fiber started in one', str_contains($cut_collapsed, '_fc_in_fiber'));
$t->assertTrue('the cut ends with the cut call', preg_match('/;_fc_rec;_fc_after \d+$/m', $cut_collapsed) === 1);
$t->assertSame('under-cap run dropped nothing', $runs['under_cap']['depth_dropped'] ?? null, 0);
$t->assertSame('under-cap run leaked nothing', $runs['under_cap']['leaked_count'] ?? null, 0);

// The same fact drives the metric that the documented alert rule watches.
$ch = curl_init('http://127.0.0.1:9090/metrics');
curl_setopt($ch, CURLOPT_RETURNTRANSFER, true);
$body = (string) curl_exec($ch);
$code = (int) curl_getinfo($ch, CURLINFO_HTTP_CODE);
$t->assertSame('metrics 200', $code, 200);
$t->assertTrue(
    'truncated_total counted the truncated run',
    preg_match('/^oxphp_profiler_truncated_total ([0-9]+)$/m', $body, $m) === 1 && (int) $m[1] >= 1
);

$t->done();
