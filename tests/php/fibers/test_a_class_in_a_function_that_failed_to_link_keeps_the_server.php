<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// A class declared in a function is linked to its parent as the function runs, on a copy of
// the one OPcache holds. A fatal on the way left that copy half built in the class table,
// and the function, run again, went on with it: the third request crashed the server. A
// fatal in an autoloader that linking calls, for the parent or for a type in a method's
// declaration, left a named class under its name besides, so that it was never linked.

// Null when the inner request could not be sent.
$get = static function (string $path): ?string {
    $sock = @stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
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

// Runs the fixture, and a request that ends well behind it: three failures in a row have
// the worker replaced.
$call = static function (string $query) use ($get): string {
    $resp = (string) $get("fixture_class_in_a_function.php?{$query}");
    $get('fixture_fatal.php');
    return $resp;
};

$t = new TestCase('a_class_in_a_function_that_failed_to_link_keeps_the_server', 'fibers');

foreach (['anonymous' => 'must be compatible with', 'trait' => 'define the same property'] as $in => $error) {
    foreach ([1, 2, 3, 4] as $time) {
        $t->assertContains("{$in}, time {$time}: it fails for what is wrong with it", $call("in={$in}"), $error);
    }
}
foreach (['autoloaded', 'named', 'variant', 'named_variant'] as $in) {
    foreach ([1, 2, 3] as $time) {
        $t->assertContains("{$in}, time {$time}: it ends in the autoloader", $call("in={$in}&fail=1"), 'OxphpInFunctionFatal');
    }
    $t->assertContains("{$in}: with that class there it links", $call("in={$in}"), 'MADE:1 2');
}


// Another request runs the function while one waits in the autoloader.
$beside = static function (string $first, string $second) use ($call): array {
    OxphpInFunction::$hold = true;
    OxphpInFunction::$waiting = false;
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/fibers/fixture_class_in_a_function.php?{$first} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    for ($i = 0; !OxphpInFunction::$waiting && $i < 1000; $i++) {
        usleep(5_000);
    }
    $waited = OxphpInFunction::$waiting;
    $other = $call($second);
    OxphpInFunction::$hold = false;
    $one = (string) stream_get_contents($sock);
    fclose($sock);
    return [$waited, $one, $other];
};

[$waited, $one, $other] = $beside('in=shared&wait=1&fail=1', 'in=shared');
$t->assertTrue('shared: one waits in the autoloader', $waited);
$t->assertContains('shared: the other links the class meanwhile', $other, 'MADE:1 2');
$t->assertContains('shared: the one then fails', $one, 'OxphpInFunctionFatal');
$t->assertContains('shared: and leaves the class as the other has it', $call('in=shared'), 'MADE:1 2 SAME');

[$waited, $one, $other] = $beside('in=named_shared&wait=1', 'in=named_shared');
$t->assertTrue('named_shared: one waits in the autoloader', $waited);
$t->assertContains('named_shared: the other finds the name taken', $other, 'Cannot redeclare class');
$t->assertContains('named_shared: and leaves it to the one', $one, 'MADE:1 2');

$t->done();
