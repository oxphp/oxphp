<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/stream_probe.php';

// A stream whose request fails after its headers have gone out — an uncaught
// exception, or the time or memory limit running out — is cut short rather
// than ended as a complete response: over HTTP/1.1 the connection closes
// before the terminating chunk (curl error 18), over HTTP/2 the stream is
// reset (curl error 92) and the connection stays up — and so is one that a
// shutdown function then ends with oxphp_finish_request(). Over HTTP/1.1 what
// was written before the failure reaches the client first; over HTTP/2 the
// server holds the reset until the connection has gone quiet, which a busy
// server may not wait for, so the test checks the body there only for a last
// write too large to go out at once, the case the hold is for. A
// failure before the headers went out is answered with 500 instead — and so is
// a stream whose script set more header names than a response may carry,
// without what it streams after: that answer is the whole response, and the
// script, left with nowhere to write, is stopped at the flush that sent it, as
// when its client leaves, unless oxphp_finish_request() made that flush, as it
// does when it closes an output buffer under ob_implicit_flush(); a shutdown
// function's flush after a fatal ended that call is stopped as any other — and
// a script that calls exit() ends its stream as complete. A stream that a
// shutdown function opens after the script failed goes out with 500, and is
// cut short. An exception that a
// set_exception_handler() handler then takes still left the script, so it cuts
// the stream too, though PHP counts it as handled; one that leaves an included
// file and that the script catches does not. Nor does one after which the
// handler can still set the status: its error page goes out with it, unless the
// exception's own unwinding has PHP send the headers first. In worker
// mode that handler is never given an exception that leaves the closure.
// An exception that leaves a shutdown function, or outside worker mode the
// destructor of a global object, once the script has returned, cuts the stream
// as well, even when outside worker mode the handler takes it, whatever kind
// of callable it is, and when the stream opened only in an earlier shutdown
// function; and set_exception_handler() called there still reports the handler
// the script set, though an autoloader it runs sets one of its own. A stream
// that the handler itself opens, taking such an exception, is not cut for it,
// since the handler chose its status, but is for the next one it takes.
//
// The test is the client, so the inner request runs on another worker.

$t = new TestCase('failed_stream_is_cut_short', 'streaming');

$protocols = ['h1' => [CURL_HTTP_VERSION_1_1, 18], 'h2' => [CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE, 92]];
$fixture = '/tests/streaming/fixture_failed_stream.php';

foreach ($protocols as $proto => [$version, $cut]) {
    foreach (['throw', 'timeout', 'memory', 'finish', 'handled'] as $mode) {
        $r = stream_probe_fetch("$fixture?mode=$mode", $version);
        $label = "$mode over $proto";
        $t->assertSame("$label: the transfer is cut short", $r['errno'], $cut);
        if ($proto === 'h1') {
            $t->assertSame("$label: with the status the stream went out with", $r['status'], 201);
            $t->assertSame("$label: after all that was written before the failure", $r['body'], "a\nb\n");
        }
    }

    // Lengths and a comparison, not the bodies: a failure message holding two
    // 400 KiB strings is not one the runner can report.
    $r = stream_probe_fetch("$fixture?mode=large", $version);
    $large = "a\nb\n" . str_repeat('z', 400 * 1024);
    $t->assertSame("large over $proto: the transfer is cut short", $r['errno'], $cut);
    $t->assertSame(
        "large over $proto: after all of a last write too large to go out at once",
        strlen($r['body']),
        strlen($large),
    );
    $t->assertTrue("large over $proto: as it was written", $r['body'] === $large);

    $r = stream_probe_fetch("$fixture?mode=exit", $version);
    $t->assertSame("exit over $proto: ends the stream as complete", $r['errno'], 0);
    $t->assertSame("exit over $proto: with all it wrote", $r['body'], "a\nb\n");

    $r = stream_probe_fetch("$fixture?mode=caught", $version);
    $t->assertSame("caught over $proto: an exception caught in the script does not cut it", $r['errno'], 0);
    $t->assertSame("caught over $proto: with all it wrote", $r['body'], "a\nb\n");

    if (!oxphp_is_worker()) {
        $r = stream_probe_fetch("$fixture?mode=rendered", $version);
        $t->assertSame("rendered over $proto: the handler's error page is not cut", $r['errno'], 0);
        $t->assertSame("rendered over $proto: with its status", $r['status'], 500);
        $t->assertSame("rendered over $proto: and its body", $r['body'], "a\nb\nerror page\n");

        $late_cases = [
            'stuck' => 'PHP sent the headers',
            'early' => 'the stream sent the headers',
            'unwound' => 'the unwinding sent the headers',
        ];
        foreach ($late_cases as $late => $why) {
            $r = stream_probe_fetch("$fixture?mode=$late", $version);
            $t->assertSame("$late over $proto: cut short, since $why before the handler ran", $r['errno'], $cut);
        }
    }

    // A worker keeps its global objects past the request, so their
    // destructors do not run at its end, and gives a shutdown function's
    // exception to no handler.
    $after = ['shutdown' => "a\nb\nthe handler\n", 'internal' => "a\nb\n", 'late' => "a\nb\n"];
    if (!oxphp_is_worker()) {
        $after = [
            'shutdown' => "a\nb\nthe handler\ntaken: a shutdown function failed\n",
            'destructor' => "a\nb\ntaken: a destructor failed\n",
            'internal' => "a\nb\n",
            'late' => "a\nb\ntaken: a shutdown function failed\n",
        ];
    }
    foreach ($after as $mode => $body) {
        $r = stream_probe_fetch("$fixture?mode=$mode", $version);
        $label = "$mode over $proto";
        $t->assertSame("$label: the handler's exception cuts the transfer", $r['errno'], $cut);
        if ($proto === 'h1') {
            $t->assertSame("$label: after all that was written before it", $r['body'], $body);
        }
    }

    $r = stream_probe_fetch("$fixture?mode=unsent", $version);
    $t->assertSame("unsent over $proto: a failure before the headers is not cut", $r['errno'], 0);
    $t->assertSame("unsent over $proto: it is answered with 500", $r['status'], 500);

    $r = stream_probe_fetch("$fixture?mode=names", $version);
    $t->assertSame("names over $proto: too many header names are not a cut", $r['errno'], 0);
    $t->assertSame("names over $proto: they are answered with 500", $r['status'], 500);
    $t->assertSame("names over $proto: and nothing the stream wrote", $r['body'], '500 Internal Server Error');

    $token = bin2hex(random_bytes(8));
    $marker = stream_probe_marker($token);
    $r = stream_probe_fetch("$fixture?mode=endless&token=$token", $version);
    $t->assertSame(
        "endless over $proto: a stream writing on is answered with 500 too",
        [$r['errno'], $r['status'], $r['body']],
        [0, 500, '500 Internal Server Error'],
    );
    $t->assertSame(
        "endless over $proto: as a whole response, not as a stream",
        $r['headers']['content-length'] ?? null,
        '25',
    );
    $seen = stream_probe_wait_for($marker, 3.0);
    $t->assertSame(
        "endless over $proto: the script stops at that flush, its connection aborted",
        $seen ? file_get_contents($marker) : null,
        '1 1',
    );
    if (is_file($marker)) {
        unlink($marker);
    }

    foreach (['finishing', 'implicit'] as $mode) {
        $token = bin2hex(random_bytes(8));
        $marker = stream_probe_marker($token);
        $r = stream_probe_fetch("$fixture?mode=$mode&token=$token", $version);
        $t->assertSame(
            "$mode over $proto: an answer oxphp_finish_request() sends is the 500 too",
            [$r['errno'], $r['status'], $r['body']],
            [0, 500, '500 Internal Server Error'],
        );
        $seen = stream_probe_wait_for($marker, 3.0);
        $t->assertSame(
            "$mode over $proto: and the script goes on past it",
            $seen ? file_get_contents($marker) : null,
            'went on 0',
        );
        if (is_file($marker)) {
            unlink($marker);
        }
    }

    $token = bin2hex(random_bytes(8));
    $marker = stream_probe_marker($token);
    $r = stream_probe_fetch("$fixture?mode=bailed&token=$token", $version);
    $t->assertSame(
        "bailed over $proto: a shutdown function's flush gets the 500",
        [$r['errno'], $r['status'], $r['body']],
        [0, 500, '500 Internal Server Error'],
    );
    $seen = stream_probe_wait_for($marker, 3.0);
    $t->assertSame(
        "bailed over $proto: and stops its script, as oxphp_finish_request() a fatal ended did not make it",
        $seen ? file_get_contents($marker) : null,
        '1 1',
    );
    if (is_file($marker)) {
        unlink($marker);
    }

    if (!oxphp_is_worker()) {
        $r = stream_probe_fetch("$fixture?mode=opened", $version);
        $t->assertSame("opened over $proto: a stream the handler opens is not cut", $r['errno'], 0);
        $t->assertSame("opened over $proto: and carries what it wrote", $r['body'], "taken: a shutdown function failed\n");
        $r = stream_probe_fetch("$fixture?mode=reopened", $version);
        $t->assertSame("reopened over $proto: but is cut by the next exception it takes", $r['errno'], $cut);
        if ($proto === 'h1') {
            $t->assertSame("reopened over $proto: after both messages", $r['body'], "taken: a shutdown function failed\ntaken: another shutdown function failed\n");
        }
    }

    $r = stream_probe_fetch("$fixture?mode=thrown", $version);
    $t->assertSame("thrown over $proto: a stream opened after the script failed is cut", $r['errno'], $cut);
    $t->assertSame("thrown over $proto: with the failure's status", $r['status'], 500);
}

// The reset ends one stream, not the connection: the next request on the same
// handle goes out without connecting again.
$ch = curl_init("http://127.0.0.1$fixture?mode=throw");
curl_setopt_array($ch, [
    CURLOPT_HTTP_VERSION => CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE,
    CURLOPT_RETURNTRANSFER => true,
    CURLOPT_TIMEOUT => 15,
]);
curl_exec($ch);
$first = curl_errno($ch);
curl_setopt($ch, CURLOPT_URL, "http://127.0.0.1$fixture?mode=exit");
$body = curl_exec($ch);
$t->assertSame('h2: the failed stream is reset', $first, 92);
$t->assertSame('h2: the next request on the handle succeeds', curl_errno($ch), 0);
$t->assertSame('h2: with its own response', [curl_getinfo($ch, CURLINFO_RESPONSE_CODE), $body], [201, "a\nb\n"]);
$t->assertSame('h2: over the same connection', curl_getinfo($ch, CURLINFO_NUM_CONNECTS), 0);

$t->done();
