<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/write_cancel_probe.php';

// What a destructor run while the worker gives back the frames of a stream its
// client left can do, and what it cannot. Each stage holds an object on such a
// stream, as fibers/test_write_cancel_releases_frames does, and the destructor
// runs in the give-back after the write that ended the stream.
//
// It cannot park: the worker is putting its own state back, and another request
// run in the middle of that would run on it. A sleep there blocks the thread
// instead, and this request, parked on the same worker, does not run until it
// is over.
//
// It cannot hold the thread for ever: its writes go nowhere and are let through
// so that it can finish, but a loop that only a failed write would end has its
// writes fail once it has had a second of them — a loop in C that goes on
// writing with an exception pending too.
//
// What it does to the exception handlers it does to the request's own:
// restore_exception_handler() takes off the handler the request installed.

$t = new TestCase('write_cancel_release_destructors', 'fibers');

// ?stage= runs that stage alone.
$stage = static fn (string $name): bool => ($_GET['stage'] ?? $name) === $name;

if ($stage('sleeping') && write_cancel_stage($t, 'sleeping', '?in=stream-sleeping-destructor')) {
    // Every stage this request sees, read as often as it gets to run.
    $seen = [];
    $done = write_cancel_wait(static function () use (&$seen): bool {
        $seen[] = OxphpWriteCancelProbe::$stage;

        return OxphpWriteCancelProbe::$stage === 'destructed';
    }, 6.0);

    $t->meta('stages seen', array_values(array_unique($seen)));
    $t->assertTrue('sleeping: the destructor ran to its end', $done);
    $t->assertSame('sleeping: in the give-back, after the write', OxphpWriteCancelProbe::$stageAtDestruct, 'before-write');
    $t->assertFalse('sleeping: and this request did not run while it slept', in_array('destructing', $seen, true));
}

// set_exception_handler() answers with what it replaces, so this reads what the
// thread's slot holds and leaves it as it was.
$installed = static function (): mixed {
    $current = set_exception_handler(static function (\Throwable $e): void {
    });
    restore_exception_handler();

    return $current;
};
$before = $installed();
if ($stage('restoring handler') && write_cancel_stage($t, 'restoring handler', '?in=stream-restoring-handler')) {
    $ran = write_cancel_wait(static fn (): bool => OxphpWriteCancelProbe::$handlerRestored, 6.0);
    $t->assertTrue('restoring handler: the destructor ran', $ran);
    $t->assertTrue(
        "restoring handler: the inner request's handler came off the slot, and what it replaced is back",
        $installed() === $before
    );
}

// Last two: where the loop is not cut, it holds the worker until a hard drain.
if ($stage('writing loop') && write_cancel_stage($t, 'writing loop', '?in=stream-writing-loop')) {
    // This request runs again only once the loop is over, so the first reading
    // it gets is the loop's length.
    $ran = write_cancel_wait(static fn (): bool => OxphpWriteCancelProbe::$loopStartedAt !== null, 10.0);
    $took = $ran ? microtime(true) - OxphpWriteCancelProbe::$loopStartedAt : null;

    $t->meta('writes', OxphpWriteCancelProbe::$loopWrites);
    $t->meta('seconds', $took === null ? null : round($took, 3));
    $t->assertTrue('writing loop: the destructor ran', $ran);
    $t->assertSame('writing loop: in the give-back, after the write', OxphpWriteCancelProbe::$stageAtDestruct, 'before-write');
    // A write every 10 ms for a second, less what the thread spends elsewhere.
    $t->assertGreaterThan('writing loop: its writes were let through for a while', OxphpWriteCancelProbe::$loopWrites, 30);
    $t->assertLessThan('writing loop: and then one failed and ended it', $took ?? INF, 2.5);
}

if ($stage('passthru under a throw') && write_cancel_stage($t, 'passthru under a throw', '?in=stream-passthru-under-throw')) {
    $ran = write_cancel_wait(static fn (): bool => OxphpWriteCancelProbe::$loopStartedAt !== null, 10.0);
    $took = $ran ? microtime(true) - OxphpWriteCancelProbe::$loopStartedAt : null;
    if (is_resource(OxphpWriteCancelProbe::$pipe)) {
        pclose(OxphpWriteCancelProbe::$pipe);
    }

    $t->meta('seconds', $took === null ? null : round($took, 3));
    $t->assertTrue('passthru under a throw: the destructor ran', $ran);
    $t->assertSame('passthru under a throw: in the give-back, after the write', OxphpWriteCancelProbe::$stageAtDestruct, 'before-write');
    $t->assertGreaterThan('passthru under a throw: its writes were let through for a while', $took ?? 0.0, 0.9);
    $t->assertLessThan('passthru under a throw: and then one failed and ended it', $took ?? INF, 2.5);
}

$t->done();
