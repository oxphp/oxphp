<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/inner_request.php';

// An include runs on a copy of the file's code, which the function that started it
// frees as it returns. With Xdebug that function is a C one, which a fatal jumps
// over, and the copy stayed on the worker with the cache that belongs to it.

$t = new TestCase('fatal_in_an_include_gives_back_its_code', 'xdebug');
$t->assertTrue('premise: Xdebug is loaded, in debug mode', extension_loaded('xdebug') && in_array('debug', xdebug_info('mode'), true));

// What one fatal leaves. Two go first: they declare what stays on purpose.
$cost = static function (string $in) use ($t): int {
    $before = 0;
    for ($i = 0; $i < 12; $i++) {
        if ($i === 2) {
            $before = memory_get_usage();
        }
        $resp = oxphp_xdebug_get("fixture_fatal_in_an_include.php?in={$in}");
        // A request that ends normally, so that three fatals in a row do not have
        // the worker — and this request with it — replaced.
        oxphp_xdebug_get('fixture_static_destructor.php');
    }
    $t->assertContains("{$in}: it fataled", $resp, 'Cannot redeclare class OxphpXdebugFatal');
    return intdiv(memory_get_usage() - $before, 10);
};

$script = $cost('script');
$include = $cost('include');
$t->assertLessThan('a fatal inside the include leaves what one after it does', $include - $script, 256);

$t->done();
