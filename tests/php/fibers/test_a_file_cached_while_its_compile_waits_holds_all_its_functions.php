<?php

declare(strict_types=1);

// OPcache on PHP 8.4 counts what a file it caches declares as how far the function
// table's used part grew over the compile, and displays the compile's warnings in
// the middle of it. Displaying one can run user code, an output handler here. Had
// that code parked, another request could end meanwhile and the server take a
// failed load's functions off the table, which it packs: the count would come out
// short, and the cached file lack its first functions on every thread that loads
// it from the cache — or below zero, and the server abort. So nothing parks there:
// the other request ends once the compile is over. On 8.5 and later OPcache
// displays such warnings after its count, and the output handler may park.
//
// One inner request loads a file that fails and parks for 0.3 s before it ends.
// Another then includes a new file of five functions, whose compile displays a
// deprecation through an output handler that sleeps 0.4 s. A pool thread then
// loads that file from the cache.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

$t = new TestCase('a_file_cached_while_its_compile_waits_holds_all_its_functions', 'fibers');

$token = bin2hex(random_bytes(4));
$file = "/tmp/oxphp_counted_{$token}.php";
$fixture = '/tests/fibers/fixture_compile_waits_in_its_warning.php';

$sent = microtime(true);
$failing = thread_cell_send("{$fixture}?step=fail&token={$token}", 10.0);
usleep(100_000); // hooked: the failed load is behind it, and its request parked
$compiling = thread_cell_send("{$fixture}?step=compile&token={$token}", 10.0);
$failed = thread_cell_read($failing, 10.0);
$ended = microtime(true) - $sent;
$loaded = thread_cell_read($compiling, 10.0);

$cached = opcache_is_script_cached($file);
$pool = oxphp_async_await(oxphp_async(static function () use ($file, $token): array {
    require $file;
    $declared = [];
    for ($i = 0; $i < 5; $i++) {
        $declared[] = function_exists("oxphp_counted_{$token}_{$i}");
    }

    return $declared;
}));
@unlink($file);

$t->assertContains('the failed load went on to the end of its request', $failed['body'], 'FAILED');
$t->assertContains('the other request loaded the file', $loaded['body'], 'LOADED');
$t->assertTrue('the file is cached', $cached);
$t->assertSame('a thread that loads it from the cache has all five of its functions', $pool, [true, true, true, true, true]);
if (PHP_VERSION_ID < 80500) {
    $t->assertTrue(sprintf('the failed load ended once the compile was over (%.2f s)', $ended), $ended >= 0.45);
}

$t->done();
