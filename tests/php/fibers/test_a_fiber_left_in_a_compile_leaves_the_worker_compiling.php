<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// An error handler can suspend the Fiber it is called in, in the middle of a compile. After
// a fatal nothing resumes that Fiber, and the compile never ends. The worker must not take
// the compiler's state, part of which went with the Fiber's stack, for a compile in
// progress, nor keep what the file had declared. One that is kept can still go on.

// Null when the inner request could not be sent.
$get = static function (string $query): ?string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return null;
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/fibers/fixture_fiber_left_in_a_compile.php?{$query} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$t = new TestCase('a_fiber_left_in_a_compile_leaves_the_worker_compiling', 'fibers');

// 'file' comes last of those that include it: ?step=next then declares its functions for good.
foreach (['text', 'both', 'file', 'inner'] as $of) {
    $left = (string) $get("step=leave&of={$of}");
    $t->assertContains("{$of}: the Fiber waits in the middle of a compile", $left, 'LEFT:in the compile');
    $t->assertContains("{$of}: and a fatal ends the request", $left, 'OxphpLeftInACompileFatal');
    if ($of === 'both') {
        $t->assertSame("{$of}: two Fibers wait", substr_count($left, 'LEFT:in the compile'), 2);
        $t->assertContains("{$of}: the file holds the first", $left, 'HELD:by nothing else');
    }
    if ($of === 'inner') {
        $t->assertContains("{$of}: the one that was kept goes on", (string) $get('step=resume'), 'FIBER:compiled');
    }
    $next = (string) $get("step=next&of={$of}");
    $t->assertContains("{$of}: the next request compiles", $next, 'TEXT:compiled');
    if ($of === 'file') {
        $t->assertContains("{$of}: the same file too", $next, 'FILE:included');
    }
    $t->assertContains("{$of}: the next error is shown", (string) $get('step=fatal'), 'OxphpLeftFatal');
    $t->assertContains("{$of}: and the worker goes on", (string) $get('step=next&of=text'), 'TEXT:compiled');
}

$t->done();
