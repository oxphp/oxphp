<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fixture_called_method_fatal.php';

// A method PHP itself calls, as a callback for one, does not own its object: whoever
// made the call does. From 8.6 PHP holds a reference of its own for the length of the
// call, which a fatal in the method leaves behind: the object was then kept for as
// long as the worker ran. One more given back than was taken would free it while it is
// still in use.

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

$t = new TestCase('fatal_in_a_called_method_leaves_its_object_alone', 'fibers');

foreach (['callback', 'magic', 'closure', 'shutdown', 'handler', 'default', 'internal'] as $via) {
    $object = $via === 'internal' ? OxphpCalledMethod::$internal : OxphpCalledMethod::$kept;
    $before = OxphpCalledMethod::refcount($object);
    $resp = (string) $get("fixture_called_method_fatal.php?via={$via}");
    if ($via === 'handler') {
        restore_error_handler(); // kept for the worker, as one set by any request is
    }
    $after = OxphpCalledMethod::refcount($object);
    // A request that ends normally, so that three fatals in a row do not have the
    // worker — and this request with it — replaced.
    $get('fixture_called_method_fatal.php');

    $t->assertContains("{$via}: the method fataled", $resp, 'OxphpCalledMethodFatal');
    $t->assertNotContains("{$via}: and nothing past the call ran", $resp, 'NOT-REACHED');
    $t->assertSame("{$via}: its object keeps every reference it had, and no other", $after, $before);
}

$t->done();
