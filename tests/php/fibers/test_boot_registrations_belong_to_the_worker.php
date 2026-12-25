<?php

declare(strict_types=1);

// A shutdown function and a declare(ticks) function the worker's bootstrap
// registers belong to the worker, not to the request it happens to serve first:
// the tick function is called in every request until one unregisters it, and the
// shutdown function runs once, as the worker exits, after the last request rather
// than inside the first, and without that request's last error.
//
// Without an action this arms tests/fixtures/worker/boot_registrations.php and
// retires the worker; ?action=pair is the first request of the worker that
// booted with them, and registers the bootstrap's own tick function and
// unregisters it again, which takes off its own entry and not the bootstrap's,
// and leaves the bootstrap's called ahead of the request's own;
// ?action=first is the request after it, and unregisters the tick function and
// registers one of its own, which the allocator as a rule puts where the one let
// go of was; ?action=second is the request after that, which ends with a last
// error of its own and retires the worker in turn; ?action=probe reads what the
// shutdown function wrote.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/request_tick_probe.php';

$armed = sys_get_temp_dir() . '/oxphp-entry-boot-registrations.armed';
$ran = sys_get_temp_dir() . '/oxphp-entry-boot-registrations.ran';
$action = (string) ($_GET['action'] ?? '');

if ($action === 'pair') {
    $t = new TestCase('boot_registrations_belong_to_the_worker_pair', 'fibers');
    $t->assertFalse('the worker booted with them', is_file($armed));
    $t->assertSame('the bootstrap\'s tick function is called in a request', OxphpRequestTickProbe::called(), ['boot']);
    // One of the request's own, registered first, records the bootstrap's count
    // as it is called: one more than before the tick when the bootstrap's was
    // called ahead of it.
    $seen = [];
    $own = static function () use (&$seen): void {
        $seen[] = $GLOBALS['oxphp_boot_ticks'] ?? 0;
    };
    register_tick_function($own);
    register_tick_function($GLOBALS['oxphp_boot_tick']);
    unregister_tick_function($GLOBALS['oxphp_boot_tick']);
    $before = $GLOBALS['oxphp_boot_ticks'] ?? 0;
    oxphp_tick_probe_run();
    $t->assertSame('the bootstrap\'s tick function is still called ahead of the request\'s', $seen[0] ?? null, $before + 1);
    $t->done();
}

if ($action === 'first') {
    $t = new TestCase('boot_registrations_belong_to_the_worker_first', 'fibers');
    $t->assertSame(
        'the bootstrap\'s tick function is still called after a request registered and unregistered it',
        OxphpRequestTickProbe::called(),
        ['boot']
    );
    // Made first, so that nothing between letting go of the one and registering
    // the other takes the memory the one was in.
    $own = OxphpRequestTickProbe::make('first');
    unregister_tick_function($GLOBALS['oxphp_boot_tick']);
    register_tick_function($own);
    $t->assertSame('a request can unregister it', OxphpRequestTickProbe::called(), ['first']);
    // The shutdown function writes into this response if it runs as this request ends.
    $t->done();
}

if ($action === 'second') {
    $t = new TestCase('boot_registrations_belong_to_the_worker_second', 'fibers');
    $t->assertSame(
        'the request after it calls neither the one it unregistered nor its own',
        OxphpRequestTickProbe::called(),
        []
    );
    // With no handler of the test's in the way, which would take the error
    // before PHP records it as the last one.
    set_error_handler(null);
    @trigger_error('the last request\'s own warning', E_USER_WARNING);
    restore_error_handler();
    $t->assertSame(
        'premise: the request ends with a last error of its own',
        error_get_last()['message'] ?? null,
        'the last request\'s own warning'
    );
    OxPHP\Server\Worker::current()->scheduleExit();
    $t->done();
}

if ($action === 'probe') {
    $t = new TestCase('boot_registrations_belong_to_the_worker_probe', 'fibers');
    $deadline = microtime(true) + 5.0;
    do {
        clearstatcache();
        if (is_file($ran)) {
            break;
        }
        usleep(50_000);
    } while (microtime(true) < $deadline);
    $runs = is_file($ran) ? array_map(
        static fn (string $line): array => json_decode($line, true),
        file($ran, FILE_IGNORE_NEW_LINES | FILE_SKIP_EMPTY_LINES)
    ) : [];
    $t->assertSame('the bootstrap\'s shutdown function ran once', count($runs), 1);
    $t->assertSame('outside any request, with no last error', $runs[0] ?? 'no run', ['uri' => null, 'error' => null]);
    if (is_file($ran)) {
        unlink($ran);
    }
    $t->done();
}

$t = new TestCase('boot_registrations_belong_to_the_worker', 'fibers');
if (is_file($ran)) {
    unlink($ran);
}
touch($armed);
$t->assertTrue('armed', is_file($armed));
OxPHP\Server\Worker::current()->scheduleExit();
$t->done();
