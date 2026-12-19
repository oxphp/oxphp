<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fixture_delegated_generator_fatal.php';

// Of generators that yield from one another only the innermost runs, and each
// holds the next. A fatal in it leaves that link to the destructor of the one that
// holds it, which PHP does not call after a fatal, and which does nothing for a
// generator it takes to be running in a fiber, as every request of a worker is. So
// the inner ones stayed on the worker. So did the frame of one that waited at a
// yield as the fatal came, with the arrays its loops went over.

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

$t = new TestCase('fatal_in_a_delegated_generator_releases_the_chain', 'fibers');

$t->assertContains('it fataled in the innermost', (string) $get('fixture_delegated_generator_fatal.php?keep=0'), 'OxphpDelegationFatal');
$t->assertCount('each generator was made, and held an object', OxphpDelegationProbe::$made, 6);
$t->assertSame('none of them outlives the request', OxphpDelegationProbe::standing(), []);

$t->assertContains('kept: it fataled in the innermost', (string) $get('fixture_delegated_generator_fatal.php?keep=1'), 'OxphpDelegationFatal');
$t->assertNotNull('kept: the outermost outlives the request', OxphpDelegationProbe::$kept);
$ended = null;
try {
    OxphpDelegationProbe::$kept->next();
} catch (\Throwable $e) {
    $ended = $e::class;
}
$t->assertSame('kept: which is told that what it yields from was aborted', $ended, 'ClosedGeneratorException');
$t->assertFalse('kept: and has ended', OxphpDelegationProbe::$kept->valid());
OxphpDelegationProbe::$kept = null;
$t->assertSame('kept: nothing is left once it goes', OxphpDelegationProbe::standing(), []);

foreach (['alone' => 1, 'from' => 2, 'array' => 1, 'iterator' => 1] as $how => $made) {
    // A request that ends normally, so that three fatals in a row do not have the
    // worker — and this request with it — replaced.
    $get('fixture_delegated_generator_fatal.php');
    $t->assertContains("waiting {$how}: the request fataled", (string) $get("fixture_delegated_generator_fatal.php?waiting={$how}"), 'OxphpDelegationFatal');
    $t->assertCount("waiting {$how}: the generator waited on an object", OxphpDelegationProbe::$made, $made);
    $t->assertSame("waiting {$how}: nothing it held outlives the request", OxphpDelegationProbe::standing(), []);
    $t->assertFalse("waiting {$how}: its finally block did not run", OxphpDelegationProbe::$finallyRan);
}

// Only a debug build of PHP tells: it asserts that the one let go of has a frame.
$get('fixture_delegated_generator_fatal.php');
$t->assertContains('waiting shared: the request fataled', (string) $get('fixture_delegated_generator_fatal.php?waiting=shared'), 'OxphpDelegationFatal');

// PHP closes a stream after the fatal, and calls the wrapper for it. What that lets go
// of or resumes is released with the stack and the frames of the request as it stood:
// the collector frees the generators of a cycle in no order of its own, the one
// yielded from ahead of those that yield from it too; the call one waits in takes a
// new page of the stack under functions that go on calling; and one asked for another
// value changes what its frame is linked to, whether that has been released or not.
foreach (['cycle', 'deep', 'ending', 'throwing', 'resume'] as $closing) {
    if ($closing === 'ending' && PHP_DEBUG) {
        // A debug build of PHP stops at an assertion of its own when a generator is asked
        // for a value as the one it yields from ends, with no worker and no fatal either.
        continue;
    }
    $get('fixture_delegated_generator_fatal.php');
    OxphpDelegationStream::$closed = null;
    $resp = (string) $get("fixture_delegated_generator_fatal.php?closing={$closing}");
    $t->assertContains("closing {$closing}: the request fataled", $resp, 'OxphpDelegationFatal');
    $closed = OxphpDelegationStream::$closed;
    match ($closing) {
        'cycle' => $t->assertTrue('closing cycle: the collector found the generators', $closed >= 40),
        'deep' => $t->assertSame('closing deep: the recursion went all the way down', $closed, 1000),
        'throwing' => $t->assertSame('closing throwing: the one thrown into is running', $closed, 'Error'),
        default => $t->assertSame("closing {$closing}: the outermost went on", $closed, 'resumed'),
    };
    if ($closing === 'ending' || $closing === 'throwing') {
        OxphpDelegationProbe::$kept = null;
        $t->assertCount("closing {$closing}: frames held an object", OxphpDelegationProbe::$made, $closing === 'ending' ? 3 : 2);
        $t->assertSame("closing {$closing}: none of them outlives the request", OxphpDelegationProbe::standing(), []);
    }
    $t->assertContains("closing {$closing}: the worker goes on", (string) $get('fixture_delegated_generator_fatal.php'), ' 200 OK');
}
OxphpDelegationProbe::$kept = null;
$t->assertCount('closing resume: three frames held an object', OxphpDelegationProbe::$made, 3);
$t->assertSame('closing resume: none of them outlives the request', OxphpDelegationProbe::standing(), []);

$t->done();
