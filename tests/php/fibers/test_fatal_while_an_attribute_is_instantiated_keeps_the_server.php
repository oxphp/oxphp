<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// While ReflectionAttribute::newInstance() creates an attribute's object, PHP has a frame
// on the stack that stands for the place the attribute is written at. It is marked as a
// call made through __call(), and has no function behind it. Taken for such a call after a
// fatal in the constructor or in an argument, it crashed the server.

// Null when the inner request could not be sent.
$get = static function (string $path): ?string {
    $sock = @stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return null;
    }
    stream_set_timeout($sock, 15);
    fwrite($sock, "GET /tests/fibers/{$path} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$t = new TestCase('fatal_while_an_attribute_is_instantiated_keeps_the_server', 'fibers');

$ends = [
    'constructor' => 'OxphpAttributeFatal',
    'fiber' => '500 Internal Server Error', // PHP 8.6 displays no compile error raised in a Fiber
    'argument' => 'OxphpAttributeFatal',
    'limit' => 'Maximum execution time',
    'async' => 'OxphpAttributeFatal',
];
foreach ($ends as $how => $error) {
    $t->assertContains("{$how}: the request is ended on the way", (string) $get("fixture_fatal_in_an_attribute.php?how={$how}"), $error);
    $t->assertContains("{$how}: and the next has the object made", (string) $get('fixture_fatal_in_an_attribute.php'), 'MADE:held');
}

$t->done();
