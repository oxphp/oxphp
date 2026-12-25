<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// A directive that stays on the worker while its request is paused is put back
// as the request that changed it ends, while another request is still in flight
// on the worker too, as long as that one has not changed it. Under steady load a
// worker always has a request in flight, so a change put back only once none is
// would be the setting of every request the worker takes from then on.
//
// This request parks on a read of an inner request, which changes several such
// directives and ends inside the window: the worker's own memory_limit and
// session settings, the time limit set_time_limit() changes, and two whose
// handler does more than store the value. This request, still in flight, must
// find each of them back at the value it started with.
//
// One of them this request changed too, and put back itself with ini_restore()
// before the inner request changed it. A request that has put its change back
// no longer holds the directive, so the inner request's end puts it back as well.
//
// The inner request also changes three session settings that wait instead for
// the worker to have nothing in flight — the save path, which goes with the save
// handler, the serializer, and the trans-sid tags — and those this request must
// find as the inner request left them.

$t = new TestCase('ini_a_request_changed_alone_goes_back_as_it_ends', 'fibers');

$names = ['memory_limit', 'max_execution_time', 'session.name', 'date.timezone', 'error_log'];

$read = static function () use ($names): array {
    $values = [];
    foreach ($names as $name) {
        $values[$name] = ini_get($name);
    }
    return $values;
};

$before = $read();

ini_set('error_log', '/tmp/oxphp-outer-error.log');
ini_restore('error_log');

$body = fiber_inner_request('/tests/fibers/fixture_ini_changed_alone.php');
$inner = json_decode($body, true);

$after = $read();

$waiting = ['session.save_path', 'session.serialize_handler', 'session.trans_sid_tags'];
$standing = [];
foreach ($waiting as $name) {
    $standing[$name] = ini_get($name);
    // Put back before any assertion can end the request, so a failure here is
    // not also a failure of every test after it on this worker.
    ini_restore($name);
}

$t->assertTrue('the inner request answered with JSON', is_array($inner));
if (!is_array($inner)) {
    $t->meta('body', $body);
    $t->done();
}

$t->assertSame(
    'the inner request changed each of them',
    $inner['set'] ?? null,
    ($inner['wanted'] ?? []) + ($inner['waiting'] ?? [])
);
foreach ($names as $name) {
    $t->assertSame("$name is back at the value this request started with", $after[$name], $before[$name]);
}
foreach ($waiting as $name) {
    $t->assertSame("$name stands as the inner request left it", $standing[$name], $inner['waiting'][$name] ?? null);
}

$t->done();
