<?php

declare(strict_types=1);

// A fatal error raised where no request is running — in a destructor of what a
// task captured, which the worker lets go of between requests once the task a
// finished request left running has stopped — leaves the objects a parked
// request and the worker hold their destructors, as a fatal in a request does.
//
// This request holds an object of its own and one in a static, then parks on
// its inner request, which dispatches such a task, and then on the task's
// stop. The engine flags every object alive on the thread as already
// destructed on its way into that fatal's bailout.
//
// With ?swallowed=1 PHP catches the fatal itself, in the session_destroy() the
// destructor calls, and the destructor returns. With ?swallowed=handler the fatal is
// in the error handler this request set, which stands on the worker after it.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/error_handler_fatal_probe.php';

$swallowed = isset($_GET['swallowed']);
$inHandler = ($_GET['swallowed'] ?? '') === 'handler';
$t = new TestCase(
    'fatal_releasing_a_tasks_closure_keeps_other_destructors'
        . ($swallowed ? '_swallowed' : '') . ($inHandler ? '_handler' : ''),
    'fibers'
);

OxphpDestructProbe::reset(['closure_parked', 'closure_kept', 'close_called', 'destroy_returned']);

$parked = new OxphpDestructProbe('closure_parked');
OxphpDestructProbe::$kept = new OxphpDestructProbe('closure_kept');

$run = bin2hex(random_bytes(6));
$base = sys_get_temp_dir() . '/oxphp-release-left-' . $run;
OxphpErrorHandlerFatalProbe::$heard = [];
$handler = OxphpErrorHandlerFatalProbe::handler('outer', $run);
if ($inHandler) {
    set_error_handler($handler);
}

$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
$t->assertTrue('inner self-request socket connected', $sock !== false);
if ($sock !== false) {
    stream_set_timeout($sock, 20);
    fwrite($sock, "GET /tests/fibers/fixture_fatal_releasing_what_a_request_left.php?step="
        . ($swallowed ? 'started-swallowed' : 'started') . ($inHandler ? '&handler=1' : '') . "&run=$run HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    $t->assertContains('the inner request left a running task holding the object', $resp, 'DISPATCHED');
}

// The closure goes once the cancelled task has stopped; usleep() parks this
// request so the worker can get there. Its destructor writes the marker before
// it fails, and the recovery from that fatal is over before this request runs
// again: nothing parks in between.
for ($i = 0; $i < 100 && !is_file("$base.ran"); $i++) {
    usleep(50_000);
}
$t->assertTrue('the destructor of what the task captured ran', is_file("$base.ran"));
if ($swallowed) {
    $t->assertTrue('and went on after a fatal inside session_destroy()', OxphpDestructProbe::destructed('close_called')
        && OxphpDestructProbe::destructed('destroy_returned'));
}

if ($inHandler) {
    $t->assertSame('the fatal was in the error handler', OxphpErrorHandlerFatalProbe::$heard, ["outer:fatal-$run"]);
    $t->assertTrue('which stands on the worker', OxphpErrorHandlerFatalProbe::standing() === $handler);
    restore_error_handler();
}

unset($parked);
OxphpDestructProbe::$kept = null;

$t->assertTrue("the destructor of this request's object ran", OxphpDestructProbe::destructed('closure_parked'));
$t->assertTrue("the destructor of the worker's object ran", OxphpDestructProbe::destructed('closure_kept'));

foreach (glob("$base.*") ?: [] as $file) {
    unlink($file);
}

$t->done();
