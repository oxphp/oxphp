<?php
declare(strict_types=1);
require_once __DIR__ . '/../test_helper.php';

// Reads back the runs of the probes that answer before their script ends:
// profiler/test_finish_request_profiled, profiler/test_stream_profiled and
// profiler/test_paused_leak_next. Untriggered, so it adds no run of its own.
//
// What it pins: a run is stored for a request whose response left early, and
// it holds the calls the script made after the response — which is what tells
// a tree finalized at the script's end from one cut at the response.

$t = new TestCase('early_send_index', 'profiler');

$dir = '/tmp/oxphp-profiles';
$wanted = [
    'finish' => ['test_finish_request_profiled.php', ['_frp_before', '_frp_after']],
    'stream' => ['test_stream_profiled.php', ['_stp_before', '_stp_after']],
    'paused' => ['test_paused_leak_next.php', ['_pln_marker']],
];

// The index line is written once the run's tree is complete, which for these
// requests is after the script ends rather than when the response left. Polled
// rather than slept past: the wait is a scheduling race with no known duration.
$runs = [];
for ($attempt = 0; $attempt < 60; $attempt++) {
    $runs = [];
    $lines = is_file("$dir/index.json")
        ? file("$dir/index.json", FILE_IGNORE_NEW_LINES | FILE_SKIP_EMPTY_LINES)
        : [];
    foreach ($lines as $line) {
        $entry = json_decode($line, true);
        if (!is_array($entry) || !isset($entry['url'])) {
            continue;
        }
        foreach ($wanted as $key => [$script]) {
            if (str_contains((string) $entry['url'], $script)) {
                $runs[$key] = $entry;
            }
        }
    }
    if (count($runs) === count($wanted)) {
        break;
    }
    usleep(50 * 1000);
}

foreach ($wanted as $key => [$script, $frames]) {
    $t->assertTrue("index has the $key run", isset($runs[$key]));
    $t->assertSame("$key run has no leaked spans", $runs[$key]['leaked_count'] ?? null, 0);
    $file = $dir . '/' . ($runs[$key]['run_id'] ?? '') . '.collapsed';
    $collapsed = isset($runs[$key]) && is_file($file) ? (string) file_get_contents($file) : '';
    foreach ($frames as $frame) {
        $t->assertTrue("$key run holds $frame", str_contains($collapsed, $frame));
    }
}

$t->done();
