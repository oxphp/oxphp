<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/evaluated_code_probe.php';

// PHP frees code an extension had it evaluate before the worker gets to see the fatal
// that stopped it, so the frame the code ran in, and what it had called, are released
// without a look at it. A stream closed by that release takes the memory first: what is
// read there is then what it wrote. What the code itself held stays with the worker.

$get = static function (string $query): string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return '';
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/eval_ext/fixture_fatal_in_evaluated_code.php{$query} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the one worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$t = new TestCase('fatal_in_evaluated_code_does_not_read_it', 'eval_ext');
$t->assertTrue('premise: an extension evaluates code', extension_loaded('oxphp_test_eval'));

// Where the fatal is => how many objects the frames hold, and whether one held a stream.
$scenes = [
    'function' => [2, true],
    'callback' => [1, true],
    'include' => [2, true],
    'nested' => [2, true],
    'default' => [1, false],
    'method' => [1, false],
    'script' => [1, false],
];
foreach ($scenes as $in => [$made, $closes]) {
    $before = OxphpEvaluatedProbe::refcount();
    $t->assertContains("{$in}: the request fataled", $get("?in={$in}"), 'OxphpEvaluatedFatal');
    $t->assertSame("{$in}: a stream took the memory", OxphpEvaluatedTaker::$ran, $closes ? 1 : 0);
    $t->assertCount("{$in}: frames held an object", OxphpEvaluatedProbe::$made, $made);
    $t->assertSame("{$in}: none of them outlives the request", OxphpEvaluatedProbe::standing(), []);
    $t->assertTrue("{$in}: the kept object has every reference it had", $before > 0 && OxphpEvaluatedProbe::refcount() >= $before);
    // Ends normally, so that fatals in a row do not have the worker replaced.
    $t->assertContains("{$in}: the worker goes on", $get(''), 'left');
}

$t->done();
