<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// After a compile error the worker frees the script it was compiling. The attributes of a
// constant are found differently in a script that has been compiled to its end, and
// looking for them that way in this one read memory that was not the script's: the
// server crashed.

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

$t = new TestCase('compile_error_after_a_constant_with_attributes', 'fibers');

$errors = ['class' => 'cannot contain body', 'pass' => 'jump out of a finally block is disallowed'];
foreach ($errors as $form => $error) {
    $resp = (string) $get("fixture_compile_error_after_attributes.php?form={$form}");
    // A request that ends normally, so that the fatals here and in the tests
    // around this one do not add up to having the worker replaced.
    $next = (string) $get('fixture_fatal.php');

    $t->assertContains("{$form}: the compile failed", $resp, $error);
    $t->assertContains("{$form}: the worker serves the next request", $next, 'FRAMES:');
}

$t->done();
