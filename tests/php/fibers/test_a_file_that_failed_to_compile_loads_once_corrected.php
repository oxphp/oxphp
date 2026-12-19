<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// A file that fails to compile leaves nothing of itself on the worker: not the
// functions and classes it had declared by then, with which the corrected file could
// never be loaded by that worker, "Cannot redeclare" for as long as it lives, and not
// its place among the files include_once has loaded, with which it would never be
// looked at again. An object user code made of one of those classes meanwhile keeps its
// class, and what that code loaded itself stays.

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

$t = new TestCase('a_file_that_failed_to_compile_loads_once_corrected', 'fibers');

foreach (['include', 'include_once', 'eval', 'nested', 'deep', 'warned', 'shown', 'header', 'reported'] as $how) {
    $file = sys_get_temp_dir() . "/oxphp_corrected_{$how}.php";
    if (is_file($file)) {
        unlink($file); // an earlier run in the same container
    }

    $broken = $get("fixture_compile_error_then_corrected.php?step=broken&how={$how}");
    // So that the fatals do not add up to having the worker replaced.
    $get('fixture_fatal.php');
    $corrected = $get("fixture_compile_error_then_corrected.php?how={$how}");
    $get('fixture_fatal.php');

    if ($how !== 'header') {
        $t->assertContains("{$how}: the file was not on the worker yet", (string) $broken, 'BEFORE:[false,false,false,false]');
    }
    $t->assertContains("{$how}: it fails to compile", (string) $broken, ' 500 ');
    $t->assertNotContains("{$how}: and stops the request", (string) $broken, 'AFTER:');
    $t->assertContains("{$how}: the worker has nothing of it", (string) $corrected, 'BEFORE:[false,false,false,false]');
    $t->assertContains("{$how}: the corrected file loads", (string) $corrected, 'AFTER:loaded1');
    if (in_array($how, ['warned', 'shown', 'header', 'reported'], true)) {
        $t->assertContains("{$how}: a handler that ran meanwhile keeps what it made and loaded", (string) $corrected, 'MEANWHILE:1kept');
    }
    if ($how === 'warned') {
        $t->assertContains("{$how}: the name of a class it used there now stands for the corrected one", (string) $corrected, 'ACCEPTS:yes');
    }
}

$t->done();
