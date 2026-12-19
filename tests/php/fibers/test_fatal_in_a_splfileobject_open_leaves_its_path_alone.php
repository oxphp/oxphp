<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fixture_splfileobject_fatal.php';

// A SplFileObject names the path it opens before it holds a reference to it, and
// takes the reference once the stream is open. A fatal in between, in a stream
// wrapper, leaves the worker an object that would give up a reference it never took:
// the path was freed while the application still held it, and the memory it stood in
// was handed out twice. An object PHP held in a variable of its own stays until the
// worker goes, and is given the reference instead.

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

$t = new TestCase('fatal_in_a_splfileobject_open_leaves_its_path_alone', 'fibers');

$cases = ['fopen' => 'open', 'object' => 'open', 'object, in the stat' => 'stat', 'info' => 'open', 'dropped' => 'open', 'callback' => 'open'];
foreach ($cases as $case => $at) {
    $via = explode(',', $case)[0];
    $resp = $get("fixture_splfileobject_fatal.php?via={$via}&at={$at}");
    $after = OxphpSplPathWrapper::refcount();
    // A request that ends normally, so that three fatals in a row do not have
    // the worker — and this request with it — replaced.
    $get('fixture_fatal.php');

    $t->assertContains("{$case}: it fataled in the open", (string) $resp, 'OxphpSplPathFatal');
    $t->assertNotContains("{$case}: and nothing past the open ran", (string) $resp, 'NOT-REACHED');
    // The property's own and the one the call that counts is passed.
    $own = ['dropped' => 2, 'callback' => 1][$via] ?? 0;
    $t->assertSame("{$case}: the path keeps the references to it, and no other", $after, 2 + $own);
}

$t->done();
