<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/write_cancel_probe.php';
require_once __DIR__ . '/fixture_static_destructor_fatal.php';

// OPcache keeps one table of static variables per file and thread, and destroys it
// as the include ends. A worker that ends an include in the middle destroys the
// table itself. A fatal in a destructor stopped either halfway: the next include of
// the file, in any later request, read the half that was left and destroyed it
// again, which ended the server.

$t = new TestCase('fatal_in_a_static_destructor_leaves_the_include_usable', 'fibers');

$t->assertSame('the include starts with no static of its own', oxphp_static_include(false), 'fresh');
if (write_cancel_stage($t, 'stream', '?end=stream', 'fixture_static_destructor_fatal.php')) {
    $ran = write_cancel_wait(static fn (): bool => OxphpStaticDestructs::$ran, 6.0);
    $t->assertTrue('the destructor ran, and fataled', $ran);
    $t->assertSame('after the write had ended the request', OxphpWriteCancelProbe::$stage, 'before-write');
    foreach (['next', 'one after'] as $which) {
        $t->assertSame("the {$which} include starts afresh", oxphp_static_include(false), 'fresh');
    }
}

$get = static function (string $query): string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return '';
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/fibers/fixture_static_destructor_fatal.php{$query} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

foreach (['include', 'thrown', 'loaded'] as $end) {
    // A request that ends normally, so that three fatals in a row do not have the
    // worker — and this request with it — replaced.
    $get('');
    $resp = $get("?end={$end}");
    $t->assertContains("{$end}: the destructor fataled", $resp, 'OxphpStaticDestructorFatal');
    $t->assertNotContains("{$end}: as PHP ended the include", $resp, 'NOT-REACHED');
    $t->assertSame("{$end}: the array belongs to both properties, and to the call that counts", OxphpStaticDestructs::refcount(), 3);
    foreach (['next', 'one after'] as $which) {
        $t->assertSame("{$end}: the {$which} one starts afresh", oxphp_static_include(false), 'fresh');
    }
}

$t->done();
