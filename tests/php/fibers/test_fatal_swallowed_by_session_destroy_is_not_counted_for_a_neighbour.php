<?php

declare(strict_types=1);

// A fatal that PHP itself catches, so that the request it was raised in goes on,
// is not counted for a request that ends while that one is parked.
//
// session_destroy() is such a place: it runs the save handler's close() under a
// guard that swallows a fatal, and the thread stays marked as shutting down
// uncleanly, which is how the worker tells that a request came apart. Three
// failed requests in a row retire a worker.
//
// The inner request does it three times and parks after each, and each time a
// request of its own ends meanwhile, answered by this worker and at fault for
// nothing. Were each taken for the one that failed, the third would retire the
// worker, and this request with it.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/destruct_probe.php';
require_once __DIR__ . '/../breaker/breaker_probe.php';

$t = new TestCase('fatal_swallowed_by_session_destroy_is_not_counted_for_a_neighbour', 'fibers');

$rounds = 3;
$marks = ['close_called'];
for ($round = 1; $round <= $rounds; $round++) {
    array_push($marks, "destroy_returned_$round", "left_the_park_$round", "go_on_$round");
}
OxphpDestructProbe::reset($marks);

$before = breaker_recycles();

$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
if ($sock === false) {
    throw new \RuntimeException("inner connect failed: $errstr ($errno)");
}
stream_set_timeout($sock, 15);
fwrite($sock, 'GET /tests/fibers/fixture_session_close_fatal.php?rounds=' . $rounds
    . " HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");

$neighbours = [];
$parked = 0;
for ($round = 1; $round <= $rounds; $round++) {
    $deadline = microtime(true) + 5.0;
    while (!OxphpDestructProbe::destructed("destroy_returned_$round") && microtime(true) < $deadline) {
        usleep(10_000);
    }
    $returned = OxphpDestructProbe::destructed("destroy_returned_$round");
    $neighbours[] = fiber_inner_request('/?action=is_worker');
    $parked += (int) ($returned && !OxphpDestructProbe::destructed("left_the_park_$round"));
    OxphpDestructProbe::mark("go_on_$round");
}
$raw = (string) stream_get_contents($sock);
fclose($sock);
$after = breaker_recycles();

$t->assertSame('the inner request went on after each fatal and was parked while a neighbour ended', $parked, $rounds);
$t->assertSame('each neighbour was answered', $neighbours, array_fill(0, $rounds, '{"is_worker":true}'));
$t->assertContains('the inner request reached its end', $raw, 'went on');
$t->assertNotNull('the recycles were read before', $before);
$t->assertSame('no worker was retired for failed requests', $after['error'] ?? null, $before['error'] ?? -1);

OxphpDestructProbe::reset($marks);
$t->done();
