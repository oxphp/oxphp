<?php

declare(strict_types=1);

// A fatal that PHP itself catches, so that the request it was raised in goes on,
// takes no destructor from the objects other requests hold, or the worker does,
// once that request parks.
//
// session_destroy() is such a place: it runs the save handler's close() under a
// guard that swallows a fatal. On its way into one the engine flags every object
// alive on the thread as already destructed, and the flag stands until the
// failed request is let go of, which here comes only once it has gone on and
// ended.
//
// The inner request parks after its session_destroy(). With ?then=fatal it then
// fails for good, beside an object this request makes while it is parked. With
// ?at=flush it does not park: it calls session_destroy() in an output handler that
// runs as the request ends; with ?at=release, in a destructor that runs after that.
// With ?within=1 it has an error handler change handlers inside its call before it
// parks: the handler is not back before its call returns.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/destruct_probe.php';

$thenFatal = ($_GET['then'] ?? '') === 'fatal';
$within = isset($_GET['within']);
$at = in_array($_GET['at'] ?? '', ['flush', 'release'], true) ? $_GET['at'] : '';
$t = new TestCase(
    'fatal_swallowed_by_session_destroy_stays_with_its_request'
        . ($thenFatal ? '_then_fatal' : '') . ($at !== '' ? "_at_$at" : '') . ($within ? '_within' : ''),
    'fibers'
);

$marks = ['close_called', 'destroy_returned_1', 'left_the_park_1', 'go_on_1', 'parked', 'kept', 'late'];
OxphpDestructProbe::reset($marks);

$parked = new OxphpDestructProbe('parked');
OxphpDestructProbe::$kept = new OxphpDestructProbe('kept');

$open = static function (string $path) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
    if ($sock === false) {
        throw new \RuntimeException("inner connect failed: $errstr ($errno)");
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET $path HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");

    return $sock;
};

$sock = $open('/tests/fibers/fixture_session_close_fatal.php'
    . ($thenFatal ? '?then=fatal' : '') . ($at !== '' ? "?at=$at" : '') . ($within ? '?within=1' : ''));
$raw = $at !== '' ? (string) stream_get_contents($sock) : '';
$deadline = microtime(true) + 5.0;
while (!OxphpDestructProbe::destructed('destroy_returned_1') && microtime(true) < $deadline) {
    usleep(10_000);
}
$swallowed = OxphpDestructProbe::destructed('close_called') && OxphpDestructProbe::destructed('destroy_returned_1');

// Made after the swallowed fatal, so the engine's flag can reach it only with
// the second one.
$late = new OxphpDestructProbe('late');

if (!$thenFatal) {
    unset($parked);
    OxphpDestructProbe::$kept = null;
}
$parkedDestructed = OxphpDestructProbe::destructed('parked');
$keptDestructed = OxphpDestructProbe::destructed('kept');

$stillParked = !OxphpDestructProbe::destructed('left_the_park_1');
OxphpDestructProbe::mark('go_on_1');
$raw .= (string) stream_get_contents($sock);
fclose($sock);

$t->assertTrue('the inner request went on after a fatal inside session_destroy()', $swallowed);
if ($within) {
    $t->assertContains('an error raised inside its error handler did not go to that handler', $raw, 'heard once');
}
if ($at === '') {
    $t->assertTrue('and was parked while this one looked', $stillParked);
}
if ($thenFatal) {
    $t->assertNotContains('the inner request then failed', $raw, 'went on');
    unset($parked, $late);
    OxphpDestructProbe::$kept = null;
    $t->assertTrue("the destructor of this request's object ran", OxphpDestructProbe::destructed('parked'));
    $t->assertTrue("the destructor of the worker's object ran", OxphpDestructProbe::destructed('kept'));
    $t->assertTrue('the destructor of the object made between the two fatals ran', OxphpDestructProbe::destructed('late'));
} else {
    $t->assertContains('the inner request reached its end', $raw, 'went on');
    $t->assertTrue("the destructor of this request's object ran", $parkedDestructed);
    $t->assertTrue("the destructor of the worker's object ran", $keptDestructed);
}

OxphpDestructProbe::reset($marks);
$t->done();
