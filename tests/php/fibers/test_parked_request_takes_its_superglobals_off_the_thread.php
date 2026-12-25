<?php

declare(strict_types=1);

// A request parked at a suspension point leaves the worker's thread to whatever
// PHP the worker runs until it resumes — here the destructor of what an ended
// request's async task held, released between two slices. That PHP belongs to no
// request, and must not find the parked one's query, cookies or headers on the
// thread, any more than PHP run between two requests finds the last one's.
//
// Three rounds: whether the release falls between two slices of this request, or
// right after the inner request ends and before this one runs again, is up to
// when the task stops. One round that finds them is enough to fail.
//
// The suite line gives this request a query and a cookie of its own.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

$t = new TestCase('parked_request_takes_its_superglobals_off_the_thread', 'fibers');

$rounds = [];
for ($round = 0; $round < 3; $round++) {
    $name = 'oxphp-parked-globals-' . bin2hex(random_bytes(6));
    $file = sys_get_temp_dir() . '/' . $name;
    $inner = fiber_inner_request('/tests/fibers/fixture_parked_superglobals_seen_between_slices.php?file=' . $name, 10.0);
    // Parked here, at every turn, while the task stops and its closure is released.
    for ($i = 0; $i < 150 && !is_file($file); $i++) {
        usleep(20_000);
        clearstatcache();
    }
    $seen = is_file($file) ? json_decode((string) file_get_contents($file), true) : null;
    if (is_file($file)) {
        unlink($file);
    }
    $rounds[] = ['inner' => $inner, 'seen' => $seen];
}

$ran = array_filter($rounds, static fn (array $r): bool => is_array($r['seen']));
$t->assertSame('every inner request ran to its end',
    array_column($rounds, 'inner'), ['dispatched', 'dispatched', 'dispatched']);
$t->assertSame('every destructor ran while this request was parked', count($ran), 3);
$t->assertSame('none found any of this request\'s $_GET',
    array_merge(...array_map(static fn (array $r): array => $r['seen']['get'] ?? [], $ran)), []);
$t->assertSame('or of its $_COOKIE',
    array_merge(...array_map(static fn (array $r): array => $r['seen']['cookie'] ?? [], $ran)), []);
$t->assertSame('or of its $_SERVER',
    array_values(array_filter(array_map(static fn (array $r): mixed => $r['seen']['query'] ?? null, $ran))), []);
$t->assertSame('this request has its $_GET back', $_GET['ox_parked'] ?? null, 'outer');
$t->assertSame('its $_COOKIE', $_COOKIE['ox_parked_cookie'] ?? null, 'outer');
$t->assertSame('and its $_SERVER', $_SERVER['QUERY_STRING'] ?? null, 'ox_parked=outer');

$t->done();
