<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// What a file that did not load declared is taken off the function or class table as the
// request ends, and with another file's declarations behind them that left a gap in the
// table. OPcache tells what a compile declared by how far the table's used part grows;
// a compile that grew the table packed it instead, and the count came out short of what
// the file declared, or below zero, which aborted the server.

// Null when the inner request could not be sent.
$get = static function (string $query): ?string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return null;
    }
    stream_set_timeout($sock, 30);
    fwrite($sock, "GET /tests/fibers/fixture_compile_after_a_failed_load.php?{$query} HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$table = ($_GET['table'] ?? '') === 'functions' ? 'functions' : 'classes';
$t = new TestCase("a_file_compiled_after_a_failed_load_is_cached_whole_{$table}", 'fibers');
$token = bin2hex(random_bytes(4));

$gap = (string) $get("step=gap&table={$table}&token={$token}");
$t->assertContains('the first file did not load', $gap, "OxphpGapNowhere{$token}\" not found");

$compiled = (string) $get("step=compile&table={$table}&token={$token}");
$t->assertContains('the compile was answered', $compiled, '200 OK');
$result = json_decode(substr($compiled, (int) strpos($compiled, "\r\n\r\n") + 4), true);
$t->assertTrue('OPcache compiled and kept the file', ($result['cached'] ?? null) === true);
$t->assertSame('the file declared all it has here', $result['here'] ?? null, [true, true]);
$t->assertSame('the file loaded from OPcache declares all it has', $result['pool'] ?? null, [true, true]);

$t->done();
