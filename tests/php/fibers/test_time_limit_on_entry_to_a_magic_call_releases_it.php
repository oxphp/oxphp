<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fixture_trampoline_time_limit.php';

// PHP enters a call through __call() or __callStatic() twice: first a frame of its
// own, which turns the arguments into an array, then the method. A time limit
// noticed on entry to the first finds a frame that owns its arguments and the
// name it was called by. The worker gives both back.

$get = static function (string $path): ?string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return null;
    }
    stream_set_timeout($sock, 30);
    fwrite($sock, "GET /tests/fibers/{$path} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$t = new TestCase('time_limit_on_entry_to_a_magic_call_releases_it', 'fibers');

foreach (['object', 'class'] as $via) {
    $resp = (string) $get("fixture_trampoline_time_limit.php?via={$via}");

    $t->assertContains("{$via}: its time limit ended it", $resp, ' 504 ');
    $t->assertNotContains("{$via}: before the call returned", $resp, 'NOT-REACHED');
    $t->assertFalse("{$via}: and before the magic method ran", OxphpTrampolineProbe::$called);
    $t->assertNull("{$via}: the argument went with the request", OxphpTrampolineProbe::$argument?->get());
    // The property's own and the one the call that counts is passed.
    $t->assertSame("{$via}: nothing else holds the name", OxphpTrampolineProbe::nameRefcount(), 2);
}

$t->done();
