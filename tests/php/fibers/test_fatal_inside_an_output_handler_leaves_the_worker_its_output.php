<?php

declare(strict_types=1);

// A fatal inside an output handler takes that handler's buffer and no other
// request's output. PHP notes on the thread which handler is running, and a
// fatal inside one leaves the note up: the next buffer ended or started is then
// taken for one used inside a handler, which PHP answers by turning output off
// until the next request startup. A worker has none, so what its requests echo
// would go to the server's own stdout, and they would answer 200 with no body.
//
// This request holds a buffer of its own and parks on the inner request, which
// fails (see fixture_output_handler_fatal.php for ?how=). Then it sends a
// healthy one, and reports through its own body. With the worker's output off,
// that body is empty.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/destruct_probe.php';

$how = (string) ($_GET['how'] ?? '');
$t = new TestCase('fatal_inside_an_output_handler_leaves_the_worker_its_output' . ($how !== '' ? "_$how" : ''), 'fibers');

OxphpDestructProbe::reset(['output_handler_ran']);

ob_start();
echo 'mine';

$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
if ($sock === false) {
    throw new \RuntimeException("inner connect failed: $errstr ($errno)");
}
stream_set_timeout($sock, 10);
fwrite($sock, "GET /tests/fibers/fixture_output_handler_fatal.php?how=$how HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
$failed = (string) stream_get_contents($sock);
fclose($sock);

$healthy = fiber_inner_request('/?action=is_worker');
$mine = ob_get_clean();

$t->assertTrue('the output handler ran', OxphpDestructProbe::destructed('output_handler_ran'));
$t->assertContains('and the request failed inside it', strtok($failed, "\r\n"), $how === 'timeout' ? ' 504' : ' 500');
$t->assertNotContains('which ended it', $failed, 'not reached');
$t->assertNotContains('what the handler was given goes out unfiltered to nobody', $failed, 'unfiltered');
// A request past its time limit is cancelled, and what it writes from then on is
// dropped, with or without an output handler.
if ($how !== 'start' && $how !== 'timeout') {
    $t->assertContains('the buffer below it reaches the client', $failed, 'below');
}
if ($how !== 'end' && $how !== 'timeout') {
    $t->assertContains('and so does what the request writes after', $failed, 'from-shutdown');
}
$t->assertSame("this request's buffer holds what it did", $mine, 'mine');
$t->assertSame('a request served meanwhile has its body', $healthy, '{"is_worker":true}');

$t->done();
