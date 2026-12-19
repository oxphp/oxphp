<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fixture_script_variables_fatal.php';

// A file that spl_autoload() runs shares the variables of the code that led to it, and
// those that code does not name stand in the file's own frame while it runs. Where a
// fatal stopped it, they were still looked up there once the frame was gone: a global
// variable read as whatever another request had put in its place, and what was written
// to it was lost. They now go where PHP puts them as such a file ends: to the globals,
// which a worker keeps, or to the function, which is gone with the request. Those of a
// file another request is paused in are left to it.

/** @return resource */
$send = static function (string $path) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/fibers/{$path} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    return $sock;
};
$get = static function (string $path) use ($send): string {
    $sock = $send($path);
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$t = new TestCase('fatal_in_a_script_run_from_c_keeps_its_variables_whole', 'fibers');

$wait = static function (string $of) use ($send) {
    $before = OxphpScriptVariables::$waiting;
    $sock = $send("fixture_script_variables_fatal.php?of={$of}");
    for ($i = 0; OxphpScriptVariables::$waiting === $before && $i < 500; $i++) {
        usleep(10000);
    }
    return $sock;
};

// The request that fatals takes the stack that the one between these two gives back, for
// one of them to be on either side of it.
$below = $wait('paused');
$paused = OxphpScriptVariables::$made;
$between = $wait('held');
$above = $wait('beside');
$beside = OxphpScriptVariables::$made;
OxphpScriptVariables::$gone['held'] = true;
stream_get_contents($between);
fclose($between);
$t->assertTrue('paused: the files of two other requests wait', $paused !== $beside && $paused?->get() && $beside?->get());

OxphpScriptVariables::$made = null;
$get('fixture_script_variables_fatal.php?of=globals');
// While the other one waits, for this to run where the request that fataled did.
$get('fixture_script_variables_fatal.php');
$t->assertNotNull('globals: the file ran', OxphpScriptVariables::$made?->get());
$t->assertTrue('globals: its variable is there with its own value', ($GLOBALS['oxphpScriptLeft'] ?? null) === OxphpScriptVariables::$made?->get());
$warnings = [];
set_error_handler(static function (int $type, string $message) use (&$warnings): bool {
    $warnings[] = $message;
    return true;
});
$gone = $GLOBALS['oxphpScriptGone'];
restore_error_handler();
$t->assertSame('globals: the one it unset is not', $warnings, ['Undefined global variable $oxphpScriptGone']);
$GLOBALS['oxphpScriptLeft'] = 'written';
$get('fixture_script_variables_fatal.php');
$t->assertSame('globals: what is written to it stays', $GLOBALS['oxphpScriptLeft'] ?? null, 'written');
$t->assertNull('globals: and lets go of the value before it', OxphpScriptVariables::$made?->get());

OxphpScriptVariables::$gone['scripts'] = true;
foreach (['oxphpScriptPaused' => [$below, $paused], 'oxphpScriptBeside' => [$above, $beside]] as $name => [$sock, $made]) {
    stream_get_contents($sock);
    fclose($sock);
    $t->assertNotNull("{$name}: outlives the fatal", $made?->get());
    $t->assertTrue("{$name}: and is a global variable then", ($GLOBALS[$name] ?? null) === $made?->get());
    unset($GLOBALS[$name]);
    $t->assertNull("{$name}: held by nothing else", $made?->get());
}
unset($GLOBALS['oxphpScriptLeft']);

OxphpScriptVariables::$made = null;
$resp = $get('fixture_script_variables_fatal.php?of=function');
$get('fixture_script_variables_fatal.php');
$t->assertContains('function: the file fataled', $resp, 'OxphpScriptVariablesFatal');
$t->assertNotNull('function: and had set its variable', OxphpScriptVariables::$made);
$t->assertNull('function: whose value went with the request', OxphpScriptVariables::$made?->get());

$t->done();
