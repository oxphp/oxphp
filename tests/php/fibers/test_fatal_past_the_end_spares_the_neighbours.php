<?php

declare(strict_types=1);

// What a request leaves past its own end is let go of by the worker, with no
// request on it. A fatal error in a destructor that runs there is nobody's: the
// worker stays, and so do the requests parked on it. This request is the one
// parked: it fails with the worker if the fatal ends that.
//
// ?way= is one of the ways of fixture_fatal_past_the_end.php.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/destruct_probe.php';

$way = (string) ($_GET['way'] ?? '');
$t = new TestCase("fatal_past_the_end_spares_the_neighbours_$way", 'fibers');

$marks = ['past_the_end', 'wrote_all'];
OxphpDestructProbe::reset($marks);

$open = static function (string $path) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        throw new \RuntimeException("inner connect failed: $errstr ($errno)");
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET $path HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");

    return $sock;
};

// Keeps the profile's one async worker busy without parking, so that the task the
// inner request leaves is not started as it ends.
$busy = null;
if ($way === 'promise') {
    $busy = oxphp_async(static function (): bool {
        for ($until = microtime(true) + 1.5; microtime(true) < $until;) {
        }

        return true;
    });
    usleep(300_000);
}

$path = "/tests/fibers/fixture_fatal_past_the_end.php?way=$way";
if ($way === 'promise') {
    $sock = $open($path);
    $raw = (string) stream_get_contents($sock);
    fclose($sock);
    // Its tasks are let go of before its response is sent, which the fatal still
    // makes a 500.
    $t->assertMatch('the inner request is answered 500', $raw, '#^HTTP/\S+ 500 .*HANDLER ENDED#s');
    $t->assertTrue('the destructor that ends in the fatal ran', OxphpDestructProbe::destructed('past_the_end'));
} else {
    // From the async worker's thread, with this request parked all along: letting it
    // run again would have the worker let go of what is left in any case. Nor could
    // the client leave from here, since the inner request does not park as it ends.
    [$raw, $ran] = oxphp_async_await(oxphp_async(static function () use ($path, $way): array {
        require_once __DIR__ . '/destruct_probe.php';
        $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
        stream_set_timeout($sock, 10);
        fwrite($sock, "GET $path HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        $raw = '';
        while (($line = fgets($sock)) !== false) {
            $raw .= $line;
            if ($way === 'client' && str_starts_with($line, ': open')) {
                break;
            }
        }
        fclose($sock);
        for ($i = 0; $i < 60 && !OxphpDestructProbe::destructed('past_the_end'); $i++) {
            usleep(50_000);
        }

        return [$raw, OxphpDestructProbe::destructed('past_the_end')];
    }), 20.0);
    $t->assertMatch(
        'the inner request is answered 200',
        $raw,
        $way === 'client' ? '#^HTTP/\S+ 200 .*: open#s' : '#^HTTP/\S+ 200 .*HANDLER ENDED#s'
    );
    $t->assertTrue('what it left is let go of with no other request running', $ran);
}
if ($way === 'client') {
    $t->assertFalse('premise: the one before it was ended', OxphpDestructProbe::destructed('wrote_all'));
}
if ($busy !== null) {
    $t->assertTrue('premise: the async worker was busy meanwhile', oxphp_async_await($busy, 5.0));
}

$sock = $open('/?action=is_worker');
$t->assertMatch('a request after it is served', (string) stream_get_contents($sock), '#^HTTP/\S+ 200 #');
fclose($sock);

OxphpDestructProbe::reset($marks);
$t->done();
