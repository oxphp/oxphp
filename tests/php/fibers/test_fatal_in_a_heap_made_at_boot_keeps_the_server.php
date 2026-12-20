<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// What test_fatal_while_a_heap_is_put_in_order_keeps_the_server holds of the heaps a
// request makes, for those the application makes as the worker starts, as a queue in a
// container is: they are the ones requests share. PHP moves the elements in C, and a
// fatal in compare() on the way leaves one of them in two places.

$get = static function (string $path): ?string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return null;
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/fibers/{$path} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$t = new TestCase('fatal_in_a_heap_made_at_boot_keeps_the_server', 'fibers');

$fixture = 'fixture_fatal_in_a_boot_heap.php';
$t->assertSame(
    'the worker has its heaps, which a run of this test uses up',
    array_map(count(...), $sharedState['boot_heaps'] ?? []),
    ['used' => 8, 'freed' => 8, 'cloned' => 8]
);

$t->assertContains('used: a fatal ends a comparison', (string) $get("{$fixture}?heap=used&at=3"), 'OxphpBootHeapFatal');
$get('fixture_fatal.php'); // so that the fatals do not add up to having the worker replaced
$t->assertContains(
    'used: the heap gives out what is left, each element once',
    (string) $get("{$fixture}?heap=used"),
    "HELD:corrupted 30 40 60 80 90 110 150\n"
);

$t->assertContains('cloned: a fatal ends a comparison', (string) $get("{$fixture}?heap=cloned&clone=1&at=3"), 'OxphpBootHeapFatal');
$get('fixture_fatal.php');
$t->assertContains(
    'cloned: the copy gives out what is left, each element once',
    (string) $get("{$fixture}?heap=cloned&clone=1"),
    "HELD:corrupted 30 40 60 80 90 110 150\n"
);
$t->assertContains(
    'cloned: and the heap it was made of has them all',
    (string) $get("{$fixture}?heap=cloned"),
    "HELD:whole 20 30 40 60 80 90 110 150\n"
);

$t->assertContains('freed: a fatal ends a comparison', (string) $get("{$fixture}?heap=freed&at=3"), 'OxphpBootHeapFatal');
$get('fixture_fatal.php');
$t->assertContains('freed: the heap can be let go of', (string) $get("{$fixture}?heap=freed&free=1"), "FREED\n");
$t->assertContains('and the worker goes on', (string) $get('fixture_next_request.php'), '200 OK');

$t->done();
