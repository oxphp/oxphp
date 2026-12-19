<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// PHP holds an object while it runs its __get(), its offsetGet() or a hook of one of
// its properties, and a fatal in there leaves that reference with nobody: the object,
// and all it holds, then stayed with the worker. It also marks the property as being
// read, so that __get() can read it plainly. Left standing on an object the worker
// keeps, that mark had every later request read past __get() for as long as the worker
// lived.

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

$t = new TestCase('fatal_in_magic_access_gives_back_its_object', 'fibers');

$forms = [
    'get', 'variable', 'this', 'nested', 'renamed', 'renamed_variable', 'storage', 'isset', 'empty', 'increment', 'append', 'set', 'unset',
    'offset_get', 'offset_isset', 'offset_set', 'offset_append', 'offset_nested', 'offset_list',
    'offset_coalesce', 'offset_unset', 'offset_unset_in', 'count', 'iterate', 'cursor', 'cursor_valid',
    // Twice: once a hook has run from an opcode, PHP calls it another way.
    'hook_get', 'hook_get', 'hook_set', 'hook_set',
];
foreach ($forms as $form) {
    $resp = (string) $get("fixture_fatal_in_magic_access.php?form={$form}");
    // So that the fatals do not add up to having the worker replaced.
    $get('fixture_fatal.php');
    $t->assertContains("{$form}: the access ended in the fatal", $resp, 'ERROR:Cannot');
    $t->assertContains("{$form}: the object goes with the request", $resp, 'OBJECT:gone');
}

$called = [
    'get' => 'get', 'nested' => 'get', 'renamed' => 'get', 'renamed_variable' => 'get', 'storage' => 'offsetGet',
    'column' => 'get', // once two properties have been marked at a time: PHP then looks the marks up by name 'isset' => 'isset', 'empty' => 'get', 'set' => 'set', 'unset' => 'unset',
    'offset_get' => 'offsetGet', 'count' => 'count', 'iterate' => 'getIterator', 'list' => 'offsetGet',
    'list_count' => 'count', 'cursor' => 'rewind', 'cursor_valid' => 'valid',
];
foreach ($called as $form => $method) {
    $resp = (string) $get("fixture_fatal_in_magic_access.php?form={$form}&kept=1");
    $after = (string) $get("fixture_fatal_in_magic_access.php?form={$form}&after=1");
    $t->assertContains("{$form}, kept: the access ended in the fatal", $resp, 'ERROR:Cannot');
    if ($form !== 'column') { // below an internal function, the one PHP held for the call stays
        $t->assertContains("{$form}, kept: the object has the references it had", $resp, 'KEPT:as before');
    }
    $t->assertContains("{$form}, kept: the next request has {$method}() called again", $after, "CALLED:{$method}\n");
    if (in_array($form, ['nested', 'renamed', 'renamed_variable'], true)) { // the mark of the property whose __get() read the other one
        $t->assertContains("{$form}, kept: for both properties", $after, "CALLED:outer\n");
    }
}

$t->done();
