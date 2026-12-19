<?php

declare(strict_types=1);

// A request can leave a header callback registered, and the worker lets go of it
// once the request is over: ahead of the next request, or as a paused one
// resumes. A fatal in a destructor that runs then is nobody's. The worker goes on
// with what the fatal raised over it taken back: here it comes out of a
// declare(ticks) function, for the length of which PHP blocks fiber switching.
//
// The callback is let go of as this request resumes. With ?action=admit, as the
// worker takes another request while this one is paused. ?action=leave leaves one
// with nothing paused on the worker, and ?action=after is the request after it,
// whose response has nothing of the fatal in it.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/tick_probe.php';

$action = (string) ($_GET['action'] ?? '');
$marks = ['left_destructed', 'left_beside', 'fiber_ran', 'kept', 'next_ran'];
$calls = OxphpTickProbe::$calls;

if ($action === 'leave') {
    OxphpDestructProbe::reset($marks);
    OxphpDestructProbe::$kept = new OxphpDestructProbe('kept');
    $sharedState['tick_calls'] = $calls;
    $_GET['do'] = 'tick';
    include __DIR__ . '/fixture_header_callback_left_fatal.php';

    return;
}

$t = new TestCase(
    'tick_fatal_letting_go_of_a_header_callback_spares_the_worker' . ($action === '' ? '' : "_$action"),
    'fibers'
);
if ($action === 'after') {
    $calls = $sharedState['tick_calls'] ?? 0;
} elseif ($action === 'admit') {
    OxphpDestructProbe::reset($marks);
    OxphpDestructProbe::$kept = new OxphpDestructProbe('kept');
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
    fwrite($sock, "GET /tests/fibers/fixture_header_callback_left_fatal.php?do=tick&then=1 HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // On a timer and once, so that this request does not resume in between.
    usleep(500_000);
    $t->assertTrue('the next request was taken while this one was paused', OxphpDestructProbe::destructed('next_ran'));
    $next = (string) stream_get_contents(OxphpTickProbe::$next);
    OxphpTickProbe::$next = null;
    fclose($sock);
    $t->assertContains('and answered', $next, ' 200 ');
    $t->assertTrue('with nothing but its own body', str_ends_with($next, "\r\n\r\nserved"));
} else {
    OxphpDestructProbe::reset($marks);
    OxphpDestructProbe::$kept = new OxphpDestructProbe('kept');
    $inner = fiber_inner_request('/tests/fibers/fixture_header_callback_left_fatal.php?do=tick', 10.0);
    $t->assertContains('the inner request ran to its end', $inner, 'left');
}

$error = null;
try {
    (new Fiber(static fn () => OxphpDestructProbe::mark('fiber_ran')))->start();
} catch (FiberError $e) {
    $error = $e->getMessage();
}
$stuck = null;
try {
    unregister_tick_function([OxphpTickProbe::class, 'tick']);
} catch (Error $e) {
    $stuck = $e->getMessage();
}
OxphpDestructProbe::$kept = null;

$t->assertTrue('what the request left was let go of', OxphpDestructProbe::destructed('left_destructed'));
$t->assertTrue('and so was the rest, past the fatal in it', OxphpDestructProbe::destructed('left_beside'));
$t->assertTrue('the tick function was called in it', OxphpTickProbe::$calls > $calls);
$t->assertTrue('and fatalled', !OxphpTickProbe::$armed);
$t->assertSame('a Fiber starts on the worker after that', $error, null);
$t->assertTrue('and runs', OxphpDestructProbe::destructed('fiber_ran'));
$t->assertSame('the tick function can be taken off', $stuck, null);
$t->assertTrue('an object the worker held has its destructor run', OxphpDestructProbe::destructed('kept'));

OxphpDestructProbe::reset($marks);
$t->done();
