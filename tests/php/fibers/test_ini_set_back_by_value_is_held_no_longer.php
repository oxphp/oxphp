<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// A request that has set a directive back to the value it started with no
// longer holds it, however it set it back. Held, the directive would stand as
// any other request left it for as long as this one is in flight: a stream that
// once set memory_limit back would keep every later request's memory_limit=-1
// on the worker.
//
// This request changes three directives that go back as their request ends, and
// sets each back the way applications do, without ini_restore(): session_name()
// with the name it returned, set_time_limit() with the limit it started with,
// and ini_set() with a copy of the value ini_get() gave. Each of those is a new
// string holding the same value, not the one the directive started with — the
// copy made with substr(), because PHP interns a value php.ini sets and ini_get()
// hands that very string back, where a value the bootstrap set comes back as a
// new one. It then parks on a read of an inner request that changes the same
// three and ends inside the window, and must find them back at the values it
// started with.

$t = new TestCase('ini_set_back_by_value_is_held_no_longer', 'fibers');

$names = ['memory_limit', 'max_execution_time', 'session.name'];

$read = static function () use ($names): array {
    $values = [];
    foreach ($names as $name) {
        $values[$name] = ini_get($name);
    }
    return $values;
};

$before = $read();

ini_set('memory_limit', $before['memory_limit'] === '640M' ? '641M' : '640M');
ini_set('memory_limit', substr($before['memory_limit'] . '_', 0, -1));

set_time_limit($before['max_execution_time'] === '77' ? 78 : 77);
set_time_limit((int) $before['max_execution_time']);

$old = session_name('OXPHPOUTERSID');
session_name($old);

$setBack = $read();

$body = fiber_inner_request('/tests/fibers/fixture_ini_changed_alone.php');
$inner = json_decode($body, true);

$after = $read();

// The inner request also changes settings that wait for the worker to have
// nothing in flight. Put back before any assertion can end the request, so a
// failure here is not also a failure of every test after it on this worker.
foreach (['session.save_path', 'session.serialize_handler', 'session.trans_sid_tags'] as $name) {
    ini_restore($name);
}

$t->assertTrue('the inner request answered with JSON', is_array($inner));
if (!is_array($inner)) {
    $t->meta('body', $body);
    $t->done();
}

$t->assertSame('each was set back to the value this request started with', $setBack, $before);
foreach ($names as $name) {
    $t->assertTrue(
        "the inner request changed $name",
        ($inner['set'][$name] ?? null) !== null && $inner['set'][$name] !== $before[$name]
    );
    $t->assertSame("$name is back at the value this request started with", $after[$name], $before[$name]);
}

$t->done();
