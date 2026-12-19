<?php

declare(strict_types=1);

// From PHP 8.5 a fatal shows the errors PHP has kept first, with the application's
// error handler deaf to them. A stream whose client has gone is ended by the write
// of one of them, with no error reported, so PHP never says that it is through with
// them. The worker's handler hears again all the same, for the request it takes next
// too, which takes off the handler an output handler had set in there.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/write_cancel_probe.php';
require_once __DIR__ . '/destruct_probe.php';

$t = new TestCase('error_handler_hears_after_a_client_left_while_recorded_errors_show', 'fibers');
if (PHP_VERSION_ID < 80500) {
    $t->assertTrue('PHP 8.4 keeps no errors over a fatal', true);
    $t->done();
}

$marks = ['recorded_shown', 'go_on_1', 'ended_by_write'];
OxphpDestructProbe::reset($marks);

$heard = [];
set_error_handler(static function (int $severity, string $message) use (&$heard): bool {
    $heard[] = $message;

    return true;
});

$next = OxphpDestructProbe::prepareNext('/tests/fibers/fixture_recorded_error_fatal.php?restores=1');
$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
fwrite($sock, "GET /tests/fibers/fixture_recorded_error_fatal.php?goes=gone HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
$shown = write_cancel_wait(static fn (): bool => OxphpDestructProbe::destructed('recorded_shown'));
$open = write_cancel_active_connections();
fclose($sock);
$gone = write_cancel_wait(static fn (): bool => write_cancel_active_connections() === $open - 1);
microtime(true); // spends the interrupt here, as in write_cancel_stage()
OxphpDestructProbe::mark('go_on_1');
// Resumed in between, this request would hide what the next one finds.
$said = OxphpDestructProbe::waitNext($next);
restore_error_handler();

$t->assertTrue('an output handler was showing a kept error', $shown);
$t->assertTrue('the server saw the client leave meanwhile', $gone);
$t->assertTrue('the write of that error ended the request', OxphpDestructProbe::destructed('ended_by_write'));
$t->assertContains('the next one took its handler off', $said, 'restored');
$t->assertSame("the worker's own hears again in that one", $heard, ['after']);

OxphpDestructProbe::reset($marks);
$t->done();
