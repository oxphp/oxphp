<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// The worker closes a file that failed to compile before it gives back what the request's
// frames held. The stream of a wrapper written in PHP runs code there, and were another
// request served while that waits, or a fatal in it taken for the one that ended the
// request, those frames would be lost, and stay with the worker. Were it let out of the
// Fiber the file is included in, the request would go on with the worker half way through.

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

$t = new TestCase('the_file_of_a_failed_compile_is_closed_in_one_go', 'fibers');

foreach (['wait' => 'in one go', 'fatal' => 'yes', 'suspend' => 'in one go'] as $form => $closed) {
    $resp = (string) $get("fixture_compile_error_closing_its_file.php?close={$form}");
    // A request that ends normally, so that the fatals here and in the tests
    // around this one do not add up to having the worker replaced.
    $next = (string) $get('fixture_fatal.php');

    $t->assertContains("{$form}: the file failed to compile", $resp, 'OxphpClosingFailed');
    $t->assertContains("{$form}: it was closed", $resp, "CLOSED:{$closed}\n");
    $t->assertContains("{$form}: what the function including it held is given back", $resp, 'HELD:gone');
    $t->assertContains("{$form}: the worker serves the next request", $next, 'FRAMES:');
}

$t->done();
