<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// An error handler reached in the middle of a compile can have another compile
// on the same thread fail, and the first one then goes on: opcache_compile_file()
// catches the compile error and returns false, and a compile in a Fiber the handler
// suspended goes on after the worker has served a request that failed to compile. The
// compile that goes on destroys its syntax tree when it ends, so the failed one
// must leave it pointing at that tree, not at its own, whose memory has been
// given back and handed out again by then. Pointing at the wrong one, it frees
// what other code owns, and the server goes down with it. And it needs what it knew of the
// class, the loop and the `?->` it was in, all of which PHP drops as a compile fails.

// Null when the inner request could not be sent.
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

$t = new TestCase('compile_error_during_a_compile_leaves_its_syntax_tree', 'fibers');

foreach (['opcache', 'request', 'shown'] as $inner) {
    $resp = $get("fixture_compile_nested_bailout.php?inner={$inner}");
    // A request that ends normally, so that the fatals here and in the tests
    // around this one do not add up to having the worker replaced.
    $next = $get('fixture_fatal.php');

    $t->assertTrue("{$inner}: the request connected", $resp !== null);
    $t->assertContains("{$inner}: the compile in the handler failed", (string) $resp, 'INNER:fataled');
    $t->assertContains("{$inner}: the loop in what it interrupted runs to its end", (string) $resp, 'LOOPED:2');
    $t->assertContains("{$inner}: and what it assigns to", (string) $resp, 'INTO:2');
    $t->assertContains("{$inner}: and its function is declared", (string) $resp, 'DECLARED');
    if ($inner === 'shown') { // the next thing the compiler had to say, with no handler to take it
        $t->assertContains("{$inner}: what else it has to say is of its own code", (string) $resp, "eval()'d code:3");
    }
    $t->assertContains("{$inner}: the worker serves the next request", (string) $next, 'FRAMES:');
}

// A compile that is over has destroyed its tree already, and what it has to report comes
// after. That one ends in a fatal then must not have it destroyed again, along with what
// took its memory meanwhile. Nothing of that fatal is shown: it was in an output handler.
$resp = (string) $get('fixture_compile_nested_bailout.php?inner=header');
$next = (string) $get('fixture_compile_nested_bailout.php?inner=kept');
$t->assertContains('header: the interrupted compile does not go on', $resp, '500 Internal Server Error');
$t->assertNotContains('header: nor the script', $resp, 'LOOPED:');
$t->assertContains('header: and what the handler kept is whole', $next, 'KEPT:whole');

$t->done();
