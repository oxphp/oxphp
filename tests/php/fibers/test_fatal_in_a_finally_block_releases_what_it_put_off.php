<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fixture_finally_fatal.php';

// A `return` or an exception that passes through a `finally` block waits there until
// the block is done. A fatal in the block left the value, or the exception and the
// arguments in its trace, on the worker. Where the engine was already letting go of
// the value as the fatal came, releasing it again would corrupt the heap.

$get = static function (string $path): ?string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return null;
    }
    stream_set_timeout($sock, 30);
    fwrite($sock, "GET /tests/fibers/{$path} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$t = new TestCase('fatal_in_a_finally_block_releases_what_it_put_off', 'fibers');

$puts = [
    'return' => 1,
    'throw' => 1,
    'nested' => 2,
    'generator' => 1,
    'destroyed' => 1,
    'destroyed_directly' => 1,
    'discarded_first' => 1,
    'discarded_in_a_loop' => 1,
    'thrown_in_a_call_in_a_loop' => 1,
];
foreach ($puts as $how => $made) {
    $t->assertContains("{$how}: the request fataled", (string) $get("fixture_finally_fatal.php?how={$how}"), 'OxphpFinallyFatal');
    $t->assertCount("{$how}: something was put off", OxphpFinallyProbe::$made, $made);
    $t->assertSame("{$how}: none of it outlives the request", OxphpFinallyProbe::standing(), []);
    // A request that ends normally, so that three fatals in a row do not have the
    // worker — and this request with it — replaced.
    $get('fixture_finally_fatal.php');
}

$resp = (string) $get('fixture_finally_fatal.php?how=limit');
$t->assertContains('limit: the time limit ended it', $resp, ' 504 ');
$t->assertNotContains('limit: before the function returned', $resp, 'NOT-REACHED');
$t->assertCount('limit: something was put off', OxphpFinallyProbe::$made, 1);
$t->assertSame('limit: it does not outlive the request', OxphpFinallyProbe::standing(), []);
$get('fixture_finally_fatal.php');

for ($i = 0; $i < 5; $i++) {
    $resp = (string) $get('fixture_finally_fatal.php?how=discarded');
    $after = (string) $get('fixture_finally_fatal.php');
}
$t->assertContains('discarded: the request fataled', $resp, 'OxphpFinallyFatal');
$t->assertContains('discarded: the worker goes on', $after, ' 200 OK');

// The engine had let go of the array before the fatal. The slot a loop had it in still
// held the place the loop was at, which reads as that of an iterator in the table.
// So it is where the exception is thrown in the block or in no block at all: PHP then
// takes the function back to the opcode that threw as it runs the destructor.
$lefts = ['left', 'left_by_a_throw', 'destroyed_left', 'loops', 'thrown_in_a_loop', 'thrown_in_a_constructor', 'thrown_under_a_silence'];
$calls = [
    'throw', 'array', 'collected', 'object', 'closure', 'unpack', 'named', 'reference', 'rope', 'named_alone', 'missing',
    'user', 'user_array', 'user_array_reference',
];
foreach ($calls as $by) {
    $lefts[] = "thrown_in_a_call&by={$by}";
}
// PHP runs the `finally` block of a generator or of a Fiber there too. A Fiber leaves
// nothing that tells what the function was at, so an `@` it was under stays in force.
foreach ($lefts as $how) {
    foreach (['generator', 'fiber'] as $last) {
        $lefts[] = "{$how}&last={$last}";
    }
}
foreach ($lefts as $how) {
    $resp = (string) $get("fixture_finally_fatal.php?how={$how}");
    $refcount = OxphpFinallyProbe::refcount();
    $pieceRefcount = OxphpFinallyProbe::refcount('piece');
    $places = OxphpFinallyProbe::places();
    $reporting = OxphpFinallyProbe::$reporting;
    $after = (string) $get('fixture_finally_fatal.php');
    // PHP 8.6 shows no message for a fatal inside a Fiber.
    $t->assertContains("{$how}: the request fataled", $resp, str_ends_with($how, 'fiber') ? ' 500 ' : 'OxphpFinallyFatal');
    $t->assertSame("{$how}: the array belongs to both properties, and to the call that counts", $refcount, 3);
    $t->assertSame("{$how}: and so does the piece of a string", $pieceRefcount, 3);
    $t->assertSame("{$how}: iterators that had nothing to do with it keep their place", $places, [2, 2, 2, 2]);
    if (!str_ends_with($how, 'silence&last=fiber')) {
        $t->assertSame("{$how}: a shutdown function reports what it did before an `@`", $reporting, error_reporting());
    }
    $t->assertContains("{$how}: the worker goes on", $after, ' 200 OK');
}

$t->done();
