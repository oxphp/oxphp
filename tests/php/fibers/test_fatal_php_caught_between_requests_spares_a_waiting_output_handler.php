<?php

declare(strict_types=1);

// A fatal that PHP catches itself in code the worker runs between two requests is
// nobody's. A request that waits inside its own output handler, and is resumed
// after it, has the handler go on filtering what it writes.
//
// This request is that one: its handler waits for an inner request, which leaves
// the worker an object whose destructor throws. That fatal is raised as the worker
// drops the exception, the last thing it does before it resumes this request.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/destruct_probe.php';

$marks = ['left_destructed', 'compile-failed'];
OxphpDestructProbe::reset($marks);
$t = new TestCase('fatal_php_caught_between_requests_spares_a_waiting_output_handler', 'fibers');

$run = bin2hex(random_bytes(4));
$left = "/tests/fibers/fixture_header_callback_left_fatal.php?do=thrown&run=$run";
set_error_handler(static fn (): bool => true);

$inner = '';
$caught = false;
ob_start();
ob_start(static function (string $buffer) use (&$inner, &$caught, $left): string {
    if ($buffer === 'first ') {
        $inner = fiber_inner_request($left, 10.0);
        $caught = OxphpDestructProbe::destructed('compile-failed');
    }

    return strtoupper($buffer);
});
foreach (['first ', 'second ', 'third'] as $part) {
    echo $part;
    ob_flush();
}
ob_end_flush();
$written = (string) ob_get_clean();
restore_error_handler();

$t->assertContains('the inner request ran', $inner, 'left');
$t->assertTrue('what it left was let go of, and PHP caught the fatal, before this one went on', $caught);
$t->assertSame('the output handler filtered every write', $written, 'FIRST SECOND THIRD');

$file = sys_get_temp_dir() . "/oxphp-left-$run";
if (is_file($file)) {
    unlink($file);
}
OxphpDestructProbe::reset($marks);
$t->done();
