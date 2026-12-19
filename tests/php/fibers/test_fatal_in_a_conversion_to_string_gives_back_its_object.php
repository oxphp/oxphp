<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// The engine takes a reference to an object for the call to its __toString(), and a
// fatal in there leaves it, with everything the object holds, to a worker that serves
// on. Given back where an opcode was converting an operand of its own. Not for a
// __toString() the engine called as a function it was given: no reference was taken,
// and one given back for it would free an object still in use.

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

$t = new TestCase('fatal_in_a_conversion_to_string_gives_back_its_object', 'fibers');

$conversions = [
    'variable', 'temporary', 'interpolated', 'comparison', 'echo', 'element', 'named', 'parameter',
    'default', 'return',
];
// How many references more the object is left with. PHP has the header callback in a local
// of its own as it calls it, and that one stays.
$callbacks = ['tick' => 0, 'callback' => 0, 'handler' => 0, 'headers' => 1];
foreach ([...$conversions, ...array_keys($callbacks)] as $form) {
    $resp = (string) $get("fixture_fatal_converting_to_string.php?form={$form}");
    // So that the fatals do not add up to having the worker replaced.
    $get('fixture_fatal.php');

    $t->assertContains("{$form}: the request ended in the fatal", $resp, 'ERROR:Cannot');
    if (in_array($form, $conversions, true)) {
        $t->assertContains("{$form}: the object does not outlive it", $resp, 'OBJECT:gone');
    } else {
        $t->assertContains("{$form}: no reference is given back for it", $resp, "KEPT:{$callbacks[$form]}\n");
    }
}

$t->assertTrue('the worker still serves this request', oxphp_is_worker());

$t->done();
