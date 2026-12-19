<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/argument_probe.php';

// A fatal leaves a call that was being passed its arguments pending, and the
// worker releases the arguments passed so far. The engine warns about some
// arguments before it stores them — an undefined variable, a value an array names
// for a by-reference parameter — and counts the one an array names
// before the warning, so a fatal raised from that warning leaves the slot
// holding whatever the stack held there: in each inner request, the object the
// previous call at the same place was passed and has already given back.
// Released as an argument, it loses a reference it does not own, once per such
// fatal, and is freed while others still hold it. The argument stored ahead of
// it is still released: left alone, it keeps a reference for the life of the
// worker.
//
// Other warnings come once the argument is stored, and it is given back too. So is
// what a call holds that the frame no longer names when the fatal comes: one
// reported as deprecated, or one compiled by the tracing JIT, which links a call
// nested in the arguments of another only as it is made — counted for the inner
// call and taken from the outer one's slots, the arguments would include the
// object the outer call was passed on the previous turn. And what a generator
// held, whose frame is not on the stack. A fatal from the opcode that begins a
// call — an autoloader that fatals for `new` — still has the call outside it
// released. A time limit can be noticed on the way to the opcode that passes an
// argument, whose slot is then as the previous call left it.
//
// The fatal can also come from a destructor or a `finally` block that runs as the
// handler of the warning returns. The same runs as an exception takes the call's
// arguments away, so unless the arguments themselves tell, none is given back.

OxphpArgumentProbe::$held ??= new stdClass();
OxphpArgumentProbe::$kept ??= new stdClass();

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

$t = new TestCase('fatal_in_an_argument_warning_leaves_its_slot_alone', 'fibers');

$sends = [
    'undefined', 'array', 'array-list', 'array-gap', 'array-collected', 'named', 'unpack',
    'iterated', 'traced', 'traced-kept', 'autoload', 'value', 'value-internal', 'gap',
    'collected', 'collected-rest', 'reported', 'reported-method', 'generator', 'generator-loop', 'generator-delegating',
    'jump',
];
// What the call was passed is told to be whole.
foreach (['array-list', 'array-gap', 'unpack', 'gap'] as $send) {
    array_push($sends, "{$send}&from=local", "{$send}&from=generator");
}
// It is not told, and can stay on the worker.
$doubtful = [];
foreach (['undefined', 'array', 'value', 'reported'] as $send) {
    array_push($doubtful, "{$send}&from=local", "{$send}&from=generator");
}
array_push($sends, ...$doubtful);
foreach ($sends as $send) {
    $before = OxphpArgumentProbe::refcount();
    $keptBefore = OxphpArgumentProbe::keptRefcount();
    $resp = $get("fixture_argument_warning_fatal.php?send={$send}");
    $after = OxphpArgumentProbe::refcount();
    $keptAfter = OxphpArgumentProbe::keptRefcount();
    // A request that ends normally, so that three fatals in a row do not have
    // the worker — and this request with it — replaced.
    $get('fixture_fatal.php');

    $t->assertTrue("{$send}: the inner request connected", $resp !== null);
    $t->assertContains(
        "{$send}: it fataled in the warning handler, or on its time limit",
        (string) $resp,
        $send === 'jump' ? ' 504 ' : 'OxphpArgumentWarningFatal'
    );
    $t->assertNotContains("{$send}: and nothing past the call ran", (string) $resp, 'NOT-REACHED');
    $t->assertTrue("{$send}: the object was counted before", $before > 0);
    $t->assertSame("{$send}: the object passed before keeps every reference it had", $after, $before);
    $t->assertTrue("{$send}: the argument stored ahead was counted before", $keptBefore > 0);
    if (in_array($send, $doubtful, true)) {
        $t->assertTrue("{$send}: and the call gave back no more than it took", $keptAfter >= $keptBefore);
    } else {
        $t->assertSame("{$send}: and the call gave back the reference it took", $keptAfter, $keptBefore);
    }
}

$t->done();
