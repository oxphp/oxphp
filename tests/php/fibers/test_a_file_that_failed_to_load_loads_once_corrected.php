<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// A file can fail to load past its own compile, or without a fatal. A class that does not
// fit a parent from another file is found out as the file runs, with its functions and
// its other classes declared by then, and the class itself under its name but not usable:
// no autoloader was asked for it again for as long as the worker lived. The same went for
// a sound file whose parent's file failed, or was still loading as the time limit expired.
// And a file with a parse error stayed on the list of those include_once had loaded.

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

$t = new TestCase('a_file_that_failed_to_load_loads_once_corrected', 'fibers');

$errors = [
    'parse' => 'ParseError',
    'parent' => 'must be compatible with',
    'alone' => 'must be compatible with',
    'interface' => 'must be compatible with',
    'trait' => 'define the same property',
    'base' => 'cannot contain body',
    'limit' => 'Maximum execution time',
    'required' => 'cannot contain body',
    'chained' => 'must be compatible with',
    'alias' => 'must be compatible with',
    'missing' => 'not found',
    'nested' => 'ParseError',
    'direct' => 'not found',
    'warned' => 'OxphpLoadWarned',
    'thrown' => 'OxphpLoadThrown',
];
if (PHP_VERSION_ID < 80500) {
    unset($errors['thrown']); // OPcache sets the error handler aside for a compile there
}
foreach ($errors as $kind => $error) {
    foreach (['once', 'again'] as $load) {
        $broken = (string) $get("fixture_load_error_then_corrected.php?how={$kind}-{$load}&step=broken");
        // So that the fatals do not add up to having the worker replaced.
        $get('fixture_fatal.php');
        $corrected = (string) $get("fixture_load_error_then_corrected.php?how={$kind}-{$load}");
        $get('fixture_fatal.php');

        $name = 'OxphpLoad' . ucfirst($kind) . $load;
        $t->assertContains("{$kind}, {$load}: it fails to load", $broken, $error);
        $t->assertNotContains("{$kind}, {$load}: and the request with it", $broken, 'LOADED:');
        $parent = in_array($kind, ['interface', 'trait'], true) ? 'none' : "{$name}Parent";
        $t->assertContains("{$kind}, {$load}: the corrected file loads", $corrected, "LOADED:2 {$parent} 2");
    }
}

$t->done();
