<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require __DIR__ . '/fixture_decorated_sleepers.php';

$t = new TestCase('decorated_calls_of_two_requests_interleave', 'hooks');

// Two requests on one worker (PHP_WORKERS=1), each suspended inside a decorated
// call, whose calls end in the order they started rather than the reverse: this
// one sleeps 1s, the inner one starts inside that second and sleeps 2s. Each
// call gets after() once, with its own arguments.

HooksSleepProbe::$log = [];

$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
$t->assertTrue('inner socket connected', $sock !== false);
stream_set_timeout($sock, 10);
fwrite($sock, "GET /tests/hooks/fixture_inner_decorated_sleep.php HTTP/1.0\r\n"
    . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");

$t->assertSame('this request\'s call returns', hooks_dec_sleeper(1), 1);
$body = (string) stream_get_contents($sock);
fclose($sock);
$t->assertContains('the inner request finished', $body, 'inner-done');

$t->assertSame(
    'each call gets its own after(), in the order the calls ended',
    HooksSleepProbe::$log,
    [
        'before:hooks_dec_sleeper:1',
        'before:hooks_dec_sleeper:2',
        'after:hooks_dec_sleeper:1',
        'after:hooks_dec_sleeper:2',
    ]
);
$t->done();
