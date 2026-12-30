<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/ini_probe_state.php';

// An ini directive a request changes belongs to that request, including while
// the worker is running another one beside it.
//
// The engine keeps ini values per thread, and a worker runs every request it
// multiplexes on one thread. So unless the values travel with the request, a
// request that parks hands what it set to whatever the worker runs in the
// window, and comes back to whatever that one set. ignore_user_abort() is the
// directive where this costs most: read by a neighbour, it decides whether that
// neighbour is stopped when its own client leaves.
//
// This request changes two directives and parks on a read of an inner request,
// which changes two of its own — one of the same and one this request never
// touched — and finishes inside the window. Each half is read from where it
// lands:
//
//   - the inner request must start from the values the worker booted with;
//   - this one must come back to exactly its own values, which also means the
//     directive only the inner request changed is back at the boot value.
//
// Both requests also change date.timezone, which is not one of the directives
// that travel: it stays on the worker while a request that changed it is in
// flight, so the inner request's end leaves it to this one, and
// fibers/test_ini_the_worker_keeps_goes_back_with_the_last_request reads it
// once this request, the last of the two, has ended. This request leaves a task
// it does not await behind for that one: a worker still reclaiming a task's
// promise is not idle, so the next request is taken without the reset an idle
// worker runs first, and what it finds is what this request's own end left.
//
// The inner request also changes pcre.backtrack_limit, which does not travel
// and does not go back as the request that changed it ends: its handler acts as
// it stores, so it stands while any other request is in flight. That test reads
// it too.

if (!isset($iniBoot) || !is_array($iniBoot)) {
    http_response_code(500);
    echo "FAIL: \$iniBoot is not in scope — this test needs the worker entry file"
        . " at tests/fixtures/worker/worker_entry.php\n";
    return;
}

$t = new TestCase('ini_is_the_requests_own', 'fibers');

// Not in the boot capture; what this request finds on entry is the baseline for
// it. A request reaching here the ordinary way has just been through the reset
// between requests, which is what makes that reading one.
$iuaEntry = ini_get('ignore_user_abort');
// Likewise.
OxphpIniProbeState::$timezoneBaseline = ini_get('date.timezone');
OxphpIniProbeState::$backtrackBaseline = ini_get('pcre.backtrack_limit');
ini_set('date.timezone', 'Europe/Paris');

$mine = [
    'precision'         => $iniBoot['precision'] === '3' ? '4' : '3',
    'ignore_user_abort' => $iuaEntry === '1' ? '0' : '1',
];

ini_set('precision', $mine['precision']);
ignore_user_abort($mine['ignore_user_abort'] === '1');

$t->assertSame('precision took before the park', ini_get('precision'), $mine['precision']);
$t->assertSame('ignore_user_abort took before the park', ini_get('ignore_user_abort'), $mine['ignore_user_abort']);

$body = fiber_inner_request('/tests/fibers/fixture_ini_probe.php');
$inner = json_decode($body, true);

$after = [
    'precision'         => ini_get('precision'),
    'user_agent'        => ini_get('user_agent'),
    'ignore_user_abort' => ini_get('ignore_user_abort'),
    'date.timezone'     => ini_get('date.timezone'),
    'pcre.backtrack_limit' => ini_get('pcre.backtrack_limit'),
];

// Put back before any assertion can end the request, so a failure here is not
// also a failure of every test after it on this worker.
ini_restore('precision');
ini_restore('ignore_user_abort');

$t->assertTrue('the inner request answered with JSON', is_array($inner));
if (!is_array($inner)) {
    $t->meta('body', $body);
    $t->done();
}

$t->assertSame(
    'the inner request changed its own values',
    $inner['set'] ?? null,
    [
        'precision' => '11',
        'user_agent' => 'oxphp-inner-ini-probe',
        'date.timezone' => 'Asia/Tokyo',
        'pcre.backtrack_limit' => '1000007',
    ]
);
$t->assertTrue(
    'the worker does not start with the backtrack limit the inner request set',
    OxphpIniProbeState::$backtrackBaseline !== '1000007'
);

$t->assertSame(
    'the request served in the window starts with the boot precision, not the parked request\'s',
    $inner['seen']['precision'] ?? null,
    $iniBoot['precision']
);
$t->assertSame(
    'and with ignore_user_abort as a request starts with it, not as the parked request set it',
    $inner['seen']['ignore_user_abort'] ?? null,
    $iuaEntry
);
$t->assertSame(
    'and with the boot user_agent',
    $inner['seen']['user_agent'] ?? null,
    $iniBoot['user_agent']
);

$t->assertSame(
    'this request resumes with the precision it set, not the neighbour\'s',
    $after['precision'],
    $mine['precision']
);
$t->assertSame(
    'and with the ignore_user_abort it set',
    $after['ignore_user_abort'],
    $mine['ignore_user_abort']
);
$t->assertSame(
    'and a directive only the neighbour changed is back at the boot value',
    $after['user_agent'],
    $iniBoot['user_agent']
);
$t->assertSame(
    'and a directive that does not travel, which this request changed too, stands as the neighbour left it',
    $after['date.timezone'],
    'Asia/Tokyo'
);
$t->assertSame(
    'and one that waits for the last request in flight stands as the neighbour left it',
    $after['pcre.backtrack_limit'],
    '1000007'
);

// The task the next test relies on; see the header. is_file before unlink, not
// the silence operator: a registered error handler still runs under @.
$started = OxphpIniProbeState::TASK_STARTED;
$done = OxphpIniProbeState::TASK_DONE;
foreach ([$started, $done] as $marker) {
    if (is_file($marker)) {
        unlink($marker);
    }
}
// The end of this request cancels the task, which unwinds as the sleep returns;
// the marker is written in `finally` so that it records the task ending either way.
// The paths are captured: the thread the task runs on has not loaded the class.
oxphp_async(static function () use ($started, $done): void {
    try {
        file_put_contents($started, 'started');
        time_nanosleep(2, 0);
    } finally {
        file_put_contents($done, 'done');
    }
});
// Cancelled before it sleeps, the task would end at once and leave the worker idle.
for ($i = 0; $i < 200 && !is_file($started); $i++) {
    usleep(10_000);
}
$t->assertTrue('the task it leaves behind has started', is_file($started));
// From the marker into the sleep, which nothing outside the task can see.
usleep(20_000);

$t->done();
