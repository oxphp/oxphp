<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fixture_static_destructor.php';
require_once __DIR__ . '/inner_request.php';

// OPcache keeps one table of static variables per file and thread, and the engine
// destroys it as the include ends. A fatal in a destructor there leaves half of it
// in place: the next include of the file read that half and destroyed it again,
// which ended the server. Without Xdebug PHP frees the file's copy of the code on
// the same way out, and the table with it.

$t = new TestCase('fatal_in_a_static_destructor_as_an_include_ends', 'xdebug');

$t->assertTrue('premise: Xdebug is loaded, in debug mode', extension_loaded('xdebug') && in_array('debug', xdebug_info('mode'), true));
$t->assertSame('the include starts with no static of its own', oxphp_xdebug_static_include(false), 'fresh');
for ($i = 1; $i <= 3; $i++) {
    $resp = oxphp_xdebug_get('fixture_static_destructor.php?fatal=1');
    // A request that ends normally, so that three fatals in a row do not have the
    // worker — and this request with it — replaced.
    oxphp_xdebug_get('fixture_static_destructor.php');
    $t->assertContains("{$i}: the destructor fataled", $resp, 'OxphpXdebugStaticFatal');
    $t->assertNotContains("{$i}: before the include returned", $resp, 'NOT-REACHED');
    $t->assertSame("{$i}: the next include starts afresh", oxphp_xdebug_static_include(false), 'fresh');
    $t->assertSame("{$i}: and so does the one after", oxphp_xdebug_static_include(false), 'fresh');
}

$t->done();
