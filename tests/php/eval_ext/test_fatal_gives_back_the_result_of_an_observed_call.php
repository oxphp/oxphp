<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/evaluated_code_probe.php';

// What an internal function had put into its result by the time a fatal ended the request
// goes with the request, when an extension observes that function's calls too. PHP empties
// the place of the result ahead of the observer, so what stands there is the function's.

$get = static function (string $query): string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return '';
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/eval_ext/fixture_fatal_in_observed_call.php{$query} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the one worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$t = new TestCase('fatal_gives_back_the_result_of_an_observed_call', 'eval_ext');
$t->assertSame('premise: the JIT cannot be turned on', strtolower((string) ini_get('opcache.jit')), 'disable');

foreach (['variable', 'spread'] as $in) {
    $seen = oxphp_test_calls_observed();
    $t->assertContains("{$in}: the request fataled", $get("?in={$in}"), 'OxphpEvaluatedFatal');
    $t->assertSame("{$in}: the call was observed", oxphp_test_calls_observed(), $seen + 1);
    $t->assertSame("{$in}: the result held an object", array_keys(OxphpEvaluatedProbe::$made), ['element1']);
    $t->assertSame("{$in}: it does not outlive the request", OxphpEvaluatedProbe::standing(), []);
    // Ends normally, so that fatals in a row do not have the worker replaced.
    $t->assertContains("{$in}: the worker goes on", $get(''), 'left');
}

$t->done();
