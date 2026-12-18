<?php

declare(strict_types=1);

// PHP counts the serialize() calls in progress on the thread, and one made inside
// another numbers its values after the outer call's. A fatal inside one that PHP
// catches itself, in a destructor the worker runs between two requests, leaves it
// counted: the next serialize() made there would refer to values by the wrong
// number, and what it wrote would not read back.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/destruct_probe.php';

$marks = ['destroy_returned'];
OxphpDestructProbe::reset($marks);
$name = 'oxphp-serialized-' . bin2hex(random_bytes(6));
$file = sys_get_temp_dir() . "/$name";
$fixture = '/tests/fibers/fixture_tick_fatal_between_requests.php';
$t = new TestCase('fatal_php_caught_in_serialize_between_requests_ends_the_call', 'fibers');

fiber_inner_request("$fixture?in=serialize", 10.0);
for ($i = 0; $i < 100 && !OxphpDestructProbe::destructed('destroy_returned'); $i++) {
    usleep(20_000);
}
$t->assertTrue('PHP went on after the fatal', OxphpDestructProbe::destructed('destroy_returned'));

fiber_inner_request("$fixture?then=number&file=$name", 10.0);
for ($i = 0; $i < 100 && !is_file($file); $i++) {
    usleep(20_000);
    clearstatcache();
}
$written = is_file($file) ? (string) file_get_contents($file) : null;
$t->assertSame(
    'the next serialize() there counts from its own first value',
    $written,
    'a:2:{i:0;O:8:"stdClass":0:{}i:1;r:2;}'
);

if ($written !== null) {
    unlink($file);
}
OxphpDestructProbe::reset($marks);
$t->done();
