<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/stream_open_probe.php';

// While a userland wrapper opens a stream, PHP keeps its name on the thread, to
// refuse an open of the same one from inside as a recursion, and under an include
// through a wrapper registered as a local one it keeps a mark that refuses every
// remote stream. Both were the thread's: an open that fatals takes neither back, save
// the name on PHP 8.4 after a stream_open(), and one that parks leaves them to the
// requests served meanwhile. The name was then read from memory the failed request had
// freed.

$send = static function (string $query) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return null;
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/fibers/fixture_stream_being_opened.php{$query} HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    return $sock;
};
$read = static function ($sock): string {
    // Hooked: parks this request while the worker serves the inner one.
    return $sock === null ? '' : (string) stream_get_contents($sock);
};

$t = new TestCase('stream_being_opened_is_named_for_its_own_request', 'fibers');
$both = 'same opened, remote opened';

$t->assertSame('both streams open to begin with', OxphpStreamOpenWrapper::opens(), $both);

foreach (['fatal', 'construct'] as $do) {
    foreach (['open', 'include'] as $as) {
        $resp = $read($send("?do={$do}&as={$as}"));
        $t->assertContains("{$do}, {$as}: the open fataled", $resp, 'OxphpStreamOpenFatal');
        $t->assertContains("{$do}, {$as}: the next request opens both", $read($send('')), "OPENS: {$both}\n");
        $t->assertSame("{$do}, {$as}: and so does this one", OxphpStreamOpenWrapper::opens(), $both);
    }
}

// The open that parks, and what it is refused itself: its own stream, until an open
// inside it has ended, and under an include every remote one. Under include_once: an
// include opens its file in the middle of the compile, where nothing parks.
$parks = [
    ['park', 'open', 'same refused, remote opened'],
    ['park', 'include_once', 'same refused, remote refused'],
    ['nest', 'include_once', 'same opened, remote refused'],
];
foreach ($parks as [$do, $as, $inside]) {
    OxphpStreamOpenWrapper::$inside = '';
    $sock = $send("?do={$do}&as={$as}");
    $until = hrtime(true) + 1_500_000_000;
    while (!OxphpStreamOpenWrapper::$parked && hrtime(true) < $until) {
        oxphp_usleep(5_000);
    }
    $t->assertTrue("{$do}, {$as}: a request is parked inside its open", OxphpStreamOpenWrapper::$parked);
    $opens = OxphpStreamOpenWrapper::opens();
    $parked = OxphpStreamOpenWrapper::$parked;
    $t->assertSame("{$do}, {$as}: this one opens both meanwhile", $opens, $both);
    $t->assertTrue("{$do}, {$as}: while it is still there", $parked);
    $t->assertContains("{$do}, {$as}: and its own open ends", $read($sock), "OPENED\n");
    $t->assertSame("{$do}, {$as}: which was refused what it was before", OxphpStreamOpenWrapper::$inside, $inside);
}

// The open of an include holds the thread instead, and is refused the same.
OxphpStreamOpenWrapper::$inside = '';
$sock = $send('?do=park&as=include');
$until = hrtime(true) + 1_500_000_000;
while (!OxphpStreamOpenWrapper::$parked && hrtime(true) < $until) {
    oxphp_usleep(5_000);
}
$t->assertFalse('park, include: the request does not park inside its open', OxphpStreamOpenWrapper::$parked);
$t->assertContains('park, include: its open ends', $read($sock), "OPENED\n");
$t->assertSame('park, include: refused what an include is', OxphpStreamOpenWrapper::$inside, 'same refused, remote refused');

// In a Fiber started inside the open, the mark of an include holds as well.
foreach (['open' => 'same opened, remote opened', 'include' => 'same opened, remote refused'] as $as => $inside) {
    OxphpStreamOpenWrapper::$inside = '';
    $t->assertContains("fiber, {$as}: the open ends", $read($send("?do=fiber&as={$as}")), "OPENED\n");
    $t->assertSame("fiber, {$as}: what a Fiber started in it is refused", OxphpStreamOpenWrapper::$inside, $inside);
    $t->assertSame("fiber, {$as}: and not the next request", OxphpStreamOpenWrapper::opens(), $both);
}

// It holds for as long as the open is what resumed the Fiber, and no longer.
$fibers = ['fiber_after' => "{$both}\n", 'fiber_before' => "same opened, remote refused\n{$both}\n"];
foreach ($fibers as $do => $inside) {
    OxphpStreamOpenWrapper::$inside = '';
    $t->assertContains("{$do}: the open ends", $read($send("?do={$do}&as=include")), "OPENED\n");
    $t->assertSame("{$do}: what the Fiber is refused, each time it goes on", OxphpStreamOpenWrapper::$inside, $inside);
}

$t->done();
