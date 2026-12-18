<?php

declare(strict_types=1);

// A request parked inside its own error handler runs on without that handler, as
// PHP has it: an error raised in there is not handed back to it. The worker has
// the handler back meanwhile, and code it runs with no request current — here a
// destructor run just ahead of the resume — can have it hear an error, and then
// have PHP catch a fatal itself. What is put back after such a fatal is the
// handler of a call that it cut short, and that call had returned.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/error_handler_fatal_probe.php';

$marks = ['left_destructed', 'compile-failed'];
OxphpDestructProbe::reset($marks);
$t = new TestCase('fatal_php_caught_between_requests_spares_a_handler_a_request_is_inside', 'fibers');

$run = bin2hex(random_bytes(4));
$heard = [];
$inner = null;
$shown = null;
set_error_handler(static function (int $severity, string $message) use (&$heard, &$inner, &$shown, $run): bool {
    if (str_ends_with($message, $run)) {
        $heard[] = $message;
    }
    if ($message === "outer-$run") {
        // Parks here. The destructor runs as this request is resumed.
        $inner = fiber_inner_request("/tests/fibers/fixture_header_callback_left_fatal.php?do=caught&run=$run", 10.0);
        ob_start();
        trigger_error("inside-$run", E_USER_WARNING);
        $shown = (string) ob_get_clean();
    }

    return true;
});
trigger_error("outer-$run", E_USER_WARNING);
restore_error_handler();

$t->assertContains('the inner request ran to its end', (string) $inner, 'left');
$t->assertTrue('what it left was let go of', OxphpDestructProbe::destructed('left_destructed'));
$t->assertTrue('and PHP went on after the fatal', OxphpDestructProbe::destructed('compile-failed'));
$t->assertSame('the handler heard the error it was called for and the one raised between', $heard, ["outer-$run", "between-$run"]);
$t->assertContains('PHP reported the one raised inside it itself', (string) $shown, "inside-$run");

OxphpDestructProbe::reset($marks);
unlink(sys_get_temp_dir() . "/oxphp-left-$run");
$t->done();
