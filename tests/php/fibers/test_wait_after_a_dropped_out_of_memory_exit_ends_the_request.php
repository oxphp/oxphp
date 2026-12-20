<?php

declare(strict_types=1);

// Some of PHP's internal functions drop the exception the engine ends a request
// with for running out of memory, and the script runs on with every callback
// refused. The first wait it reaches ends it: a request that has run out of memory
// cannot park, and one whose wait only returned at once would go on as if it had
// waited.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('wait_after_a_dropped_out_of_memory_exit_ends_the_request', 'fibers');

$get = static function (string $path): string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return "connect failed: $errstr";
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET $path HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    $raw = (string) stream_get_contents($sock);
    fclose($sock);

    return $raw;
};

foreach (['sleep', 'await'] as $wait) {
    $raw = $get("/tests/fibers/fixture_oom_exit_dropped.php?wait=$wait");
    $t->assertMatch("$wait: the request is answered 500", $raw, '#^HTTP/\S+ 500 #');
    $t->assertContains("$wait: premise: array_sum() returned to the script", $raw, "1\n");
    $t->assertContains("$wait: the shutdown function ran", $raw, 'SHUTDOWN');
    $t->assertNotContains("$wait: the script did not run past the wait", $raw, 'RAN ON');
}
$t->assertMatch('the next request is served', $get('/?action=is_worker'), '#^HTTP/\S+ 200 #');

$t->done();
