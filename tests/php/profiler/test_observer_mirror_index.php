<?php
declare(strict_types=1);
require_once __DIR__ . '/../test_helper.php';

// Reads back the runs of profiler/test_userland_fiber_profiled,
// profiler/test_userland_fiber_started and profiler/test_stop_in_recursion.
// Untriggered, so it adds no run of its own.

$t = new TestCase('observer_mirror_index', 'profiler');

$dir = '/tmp/oxphp-profiles';
$wanted = [
    'fiber' => 'test_userland_fiber_profiled.php',
    'started' => 'test_userland_fiber_started.php',
    'recursion' => 'test_stop_in_recursion.php',
];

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
        foreach ($wanted as $key => $script) {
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

$read = static function (string $key) use ($runs, $dir): string {
    $file = $dir . '/' . ($runs[$key]['run_id'] ?? '') . '.collapsed';
    return isset($runs[$key]) && is_file($file) ? (string) file_get_contents($file) : '';
};

// The fiber run. _uf_outer returns while the fiber it started is suspended
// inside _uf_inner: its return closes its own span, not the fiber's top frame,
// so nothing is left open for finalize to force-close.
$t->assertTrue('index has the fiber run', isset($runs['fiber']));
$t->assertSame('fiber run has no leaked spans', $runs['fiber']['leaked_count'] ?? null, 0);
$fiber = $read('fiber');
// A call made beside a suspended fiber is the child of the frame that made it,
// not of the fiber's top frame.
$t->assertMatch('_uf_helper is a child of _uf_outer', $fiber, '/;_uf_outer;_uf_helper \d+$/m');
$t->assertFalse('_uf_helper is not under the suspended fiber', str_contains($fiber, '_uf_inner;_uf_helper'));
$t->assertMatch('_uf_after is outside _uf_outer and the fiber', $fiber, '/^(?!.*_uf_(outer|inner)).*;_uf_after \d+$/m');
$t->assertMatch('_uf_tail stays in the fiber', $fiber, '/;_uf_inner;_uf_tail \d+$/m');
// The first call of a fiber started beside the suspended one hangs under the
// call that started it, which the first fiber's open frames sit above.
$t->assertMatch('second fiber runs under _uf_second', $fiber,
    '/;_uf_second;\{closure[^;\n]*\};_uf_in_second \d+$/m');

// The run that start() began inside the top-level frame. _ufs_after has no
// recorded caller: it hangs under the request's root span, main(), not under
// the suspended fiber's _ufs_inner.
$t->assertTrue('index has the started run', isset($runs['started']));
$t->assertSame('started run has no leaked spans', $runs['started']['leaked_count'] ?? null, 0);
$started = $read('started');
$t->assertMatch('_ufs_after is under the root span', $started, '/^main\(\);_ufs_after \d+$/m');
$t->assertFalse('_ufs_after is not under the suspended fiber', str_contains($started, '_ufs_inner;_ufs_after'));

// The recursion run. stop() is called on entry to the second-outermost call, so
// that call and the outermost one are recorded and the two below are not. The
// returns of the two unrecorded calls must leave the recorded ones open: each
// recorded call has 40 ms of its own sleeps after its callee returns.
// Recorded call 2 has no recorded callee, so its line carries its whole
// ~80 ms; closed by the return of an unrecorded call it reads ~40 ms.
$t->assertTrue('index has the recursion run', isset($runs['recursion']));
$t->assertSame('recursion run has no leaked spans', $runs['recursion']['leaked_count'] ?? null, 0);
$recursion = $read('recursion');
$inner_us = preg_match('/;_sr_rec;_sr_rec (\d+)$/m', $recursion, $m) ? (int) $m[1] : -1;
$t->assertGreaterThan('recorded inner call keeps its full duration', $inner_us, 70000);
$t->assertFalse('no unrecorded call is in the tree', str_contains($recursion, '_sr_rec;_sr_rec;_sr_rec'));

$t->done();
