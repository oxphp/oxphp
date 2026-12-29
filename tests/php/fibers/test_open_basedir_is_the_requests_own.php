<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// open_basedir restricts the request that set it and no other, however long
// either waits.
//
// PHP lets a script only tighten the restriction in force. Left on the worker
// while its request waits, one request's directory would have another request's
// refused, and the refused one would go on under the first one's until that one
// ended, and under none from then on.

$t = new TestCase('open_basedir_is_the_requests_own', 'fibers');

$reads = static fn (string $path): bool => @file_get_contents($path) !== false;
set_error_handler(null); // TestCase has one that throws, for @ too

$a = sys_get_temp_dir() . '/ox-basedir-a';
$b = sys_get_temp_dir() . '/ox-basedir-b';
foreach ([$a, $b] as $dir) {
    is_dir($dir) || mkdir($dir);
    file_put_contents($dir . '/f', 'x');
}
$inner = static fn (float $wait): string =>
    "/tests/fibers/fixture_open_basedir_of_a_neighbour.php?own=$b&other=$a&wait=$wait";

$t->assertSame('the worker starts with no restriction', ini_get('open_basedir'), '');

$own = $a . ':/var/www/html';
$t->assertTrue('this request restricts itself', ini_set('open_basedir', $own) !== false);

// A neighbour that starts and ends while this request waits for it.
$whole = json_decode(fiber_inner_request($inner(0.0)), true);
$t->assertSame('a neighbour starts with no restriction', $whole['found'] ?? null, '');
$t->assertTrue('and reads what the worker may', $whole['found_outside'] ?? null);
$t->assertSame('its own directory is not refused over this request\'s', $whole['set'] ?? null, '');
$t->assertSame(
    'it reads its own directory and neither this request\'s nor what is outside',
    $whole['before'] ?? null,
    ['own' => true, 'other' => false, 'outside' => false]
);
$t->assertSame('this request holds its value past that neighbour', ini_get('open_basedir'), $own);
$t->assertSame(
    'and reads its own directory only',
    [$reads($a . '/f'), $reads($b . '/f'), $reads('/etc/passwd')],
    [true, false, false]
);

// A neighbour still waiting when this request goes on, and after it.
$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
stream_set_timeout($sock, 5);
fwrite($sock, 'GET ' . $inner(0.6) . " HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
oxphp_sleep(0.2);
$t->assertSame(
    'this request reads its own directory only while a neighbour waits',
    [$reads($a . '/f'), $reads($b . '/f'), $reads('/etc/passwd')],
    [true, false, false]
);
ini_restore('open_basedir');
$raw = (string) stream_get_contents($sock);
fclose($sock);
$long = json_decode(substr($raw, (int) strpos($raw, "\r\n\r\n") + 4), true);
$t->assertSame(
    'a neighbour that waited past a change here stays under its own',
    $long['after'] ?? null,
    ['value' => $b . ':/var/www/html', 'own' => true, 'other' => false, 'outside' => false]
);

$t->done();
