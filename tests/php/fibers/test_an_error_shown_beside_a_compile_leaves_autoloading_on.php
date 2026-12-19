<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// PHP loads no class while it compiles, and one flag tells it so for the whole thread.
// Here a request waits in the middle of a compile, while another displays a warning and
// waits longer. The flag was up as that began, and has to be down once both are done: left
// up, no class is loaded on the worker until it next compiles something.

$t = new TestCase('an_error_shown_beside_a_compile_leaves_autoloading_on', 'fibers');

$socks = [];
foreach (['compile', 'warning'] as $of) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue("{$of}: the inner request was sent", $sock !== false);
    if ($sock === false) {
        continue;
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/fibers/fixture_shown_beside_a_compile.php?of={$of} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    $socks[$of] = $sock;
}
$said = [];
$ended = [];
foreach ($socks as $of => $sock) {
    $said[$of] = (string) stream_get_contents($sock); // hooked
    $ended[$of] = hrtime(true);
    fclose($sock);
}

// Asked for by nothing compiled from here on.
$asked = [];
$load = static function (string $class) use (&$asked): void {
    $asked[] = $class;
};
spl_autoload_register($load);
$name = 'OxphpBeside' . count($socks);
class_exists($name);
spl_autoload_unregister($load);

$t->assertContains('compile: ran to its end', $said['compile'] ?? '', 'COMPILED');
$t->assertContains('compile: and had something displayed', $said['compile'] ?? '', 'Deprecated');
$t->assertContains('warning: ran to its end', $said['warning'] ?? '', 'WARNED');
$t->assertContains('warning: and had it displayed', $said['warning'] ?? '', 'Warning');
$t->assertTrue('the compile was over first', ($ended['warning'] ?? 0) - ($ended['compile'] ?? 0) > 200000000);
$t->assertSame('a class is still loaded', $asked, [$name]);

$t->done();
