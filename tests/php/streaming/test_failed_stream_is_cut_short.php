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
// reset drops what the stream still has queued, which on a busy server can be
// its headers as well, so only the cut is certain there. A failure before the
// headers went out is answered with 500 instead, and a script that calls
// exit() ends its stream as complete. So does one whose exception a
// set_exception_handler() handler takes, outside worker mode: PHP counts that
// exception as handled. In worker mode it still leaves the oxphp_worker()
// closure, and the server sees it.
//
// The test is the client, so the inner request runs on another worker.

$t = new TestCase('failed_stream_is_cut_short', 'streaming');

$protocols = ['h1' => [CURL_HTTP_VERSION_1_1, 18], 'h2' => [CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE, 92]];
$fixture = '/tests/streaming/fixture_failed_stream.php';

foreach ($protocols as $proto => [$version, $cut]) {
    foreach (['throw', 'timeout', 'memory', 'finish'] as $mode) {
        $r = stream_probe_fetch("$fixture?mode=$mode", $version);
        $label = "$mode over $proto";
        $t->assertSame("$label: the transfer is cut short", $r['errno'], $cut);
        if ($proto === 'h1') {
            $t->assertSame("$label: with the status the stream went out with", $r['status'], 201);
            $t->assertSame("$label: after all that was written before the failure", $r['body'], "a\nb\n");
        }
    }

    $r = stream_probe_fetch("$fixture?mode=exit", $version);
    $t->assertSame("exit over $proto: ends the stream as complete", $r['errno'], 0);
    $t->assertSame("exit over $proto: with all it wrote", $r['body'], "a\nb\n");

    $r = stream_probe_fetch("$fixture?mode=unsent", $version);
    $t->assertSame("unsent over $proto: a failure before the headers is not cut", $r['errno'], 0);
    $t->assertSame("unsent over $proto: it is answered with 500", $r['status'], 500);

    $r = stream_probe_fetch("$fixture?mode=handled", $version);
    $t->assertSame(
        "handled over $proto: " . (oxphp_is_worker() ? 'cut short in worker mode' : 'complete outside worker mode'),
        $r['errno'],
        oxphp_is_worker() ? $cut : 0,
    );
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
