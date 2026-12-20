<?php

declare(strict_types=1);

// A request, or an async task, that starts while another one on its thread has
// filled the heap to memory_limit runs out of memory before its own code runs.
// It fails at once and by itself: the request is answered 500, the task's awaiter
// is told why, and the thread serves what comes next.
//
// Only a new fiber takes memory to start. A thread keeps the ones it has for the next
// request or task, so this runs before anything else has run side by side on its threads.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('start_on_a_full_heap_fails_what_started', 'fibers');

$open = static function () {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        throw new \RuntimeException("inner connect failed: $errstr ($errno)");
    }
    stream_set_timeout($sock, 4);
    fwrite($sock, "GET /?action=state_persists HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");

    return $sock;
};

// ── A request ────────────────────────────────────────────────────────────────
// Sent before the heap is filled, and not picked up until this request parks:
// the profile has one worker.
$fill = require __DIR__ . '/fill_the_heap.php';
$sock = $open();
$held = $fill();
$full = memory_get_usage(true) >= 128 << 20;
usleep(500_000);
$held = null;
$refused = (string) stream_get_contents($sock);
fclose($sock);

$sock = $open();
$served = (string) stream_get_contents($sock);
fclose($sock);

$t->assertTrue('premise: the heap was at the limit as this request parked', $full);
$t->assertMatch('the request that started meanwhile is answered 500', $refused, '#^HTTP/\S+ 500 #');
$t->assertNotContains('and its handler did not run', $refused, 'request_count');
$t->assertMatch('the next one is served', $served, '#^HTTP/\S+ 200 .*request_count#s');

// ── A task ───────────────────────────────────────────────────────────────────
// The profile has one async worker: the second task starts on its thread once the
// first has parked there.
$library = __DIR__ . '/fill_the_heap.php';
$first = oxphp_async(static function () use ($library): bool {
    $held = (require $library)();
    usleep(1_000_000);

    return memory_get_usage(true) >= 128 << 20;
});
usleep(500_000);
$second = oxphp_async(static fn (): string => 'ran');
try {
    $outcome = oxphp_async_await($second, 4.0);
} catch (\Throwable $e) {
    $outcome = $e::class . ': ' . $e->getMessage();
}
$firstFull = oxphp_async_await($first, 4.0);
$third = oxphp_async_await(oxphp_async(static fn (): string => 'ran'), 4.0);

$t->assertTrue('premise: the first task held the heap at the limit', $firstFull);
$t->assertContains('the awaiter of the one that started meanwhile is told why', $outcome, 'Allowed memory size of');
$t->assertSame('the next task runs', $third, 'ran');

$t->done();
