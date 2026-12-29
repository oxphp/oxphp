<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// A request that restricts itself while a neighbour is waiting under a
// restriction of its own stays restricted after the neighbour has ended.
//
// The neighbour starts first and ends first; this request sets its own
// directory in between.

$t = new TestCase('open_basedir_outlives_the_neighbour_it_was_refused_over', 'fibers');

$reads = static fn (string $path): bool => @file_get_contents($path) !== false;
set_error_handler(null); // TestCase has one that throws, for @ too

$a = sys_get_temp_dir() . '/ox-basedir-a';
$b = sys_get_temp_dir() . '/ox-basedir-b';
foreach ([$a, $b] as $dir) {
    is_dir($dir) || mkdir($dir);
    file_put_contents($dir . '/f', 'x');
}

$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
stream_set_timeout($sock, 5);
$path = "/tests/fibers/fixture_open_basedir_of_a_neighbour.php?own=$b&other=$a&wait=0.4";
fwrite($sock, "GET $path HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
oxphp_sleep(0.2);

$set = ini_set('open_basedir', $a . ':/var/www/html');
$t->assertSame('its directory is not refused over the neighbour\'s', $set, '');
$raw = (string) stream_get_contents($sock);
$neighbour = json_decode(substr($raw, (int) strpos($raw, "\r\n\r\n") + 4), true);
$t->assertSame('the neighbour was under its own directory', $neighbour['after']['value'] ?? null, $b . ':/var/www/html');

$t->assertSame(
    'this request is still restricted once the neighbour has ended',
    [ini_get('open_basedir'), $reads($a . '/f'), $reads($b . '/f'), $reads('/etc/passwd')],
    [$a . ':/var/www/html', true, false, false]
);

$t->done();
