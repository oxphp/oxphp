<?php

declare(strict_types=1);

// Running out of memory in code the worker runs between two requests is nobody's,
// and is recovered from as the next request resumes, with that request's output
// back on the thread. A request that waits inside its own output handler has the
// handler go on filtering what it writes.
//
// This request is that one: its handler waits for an inner request, which leaves
// the worker an output buffer whose callback runs out of memory as it goes.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/destruct_probe.php';

OxphpDestructProbe::reset(['buffer_released']);
$t = new TestCase('oom_between_requests_spares_a_waiting_output_handler', 'fibers');

$inner = '';
$released = false;
ob_start();
ob_start(static function (string $buffer) use (&$inner, &$released): string {
    if ($buffer === 'first') {
        $inner = fiber_inner_request('/tests/fibers/fixture_output_buffer_oom_on_release.php', 10.0);
        $released = OxphpDestructProbe::destructed('buffer_released');
    }

    return $buffer === '' ? '' : "[$buffer]";
});
echo 'first';
ob_flush();
echo 'second';
ob_end_flush();
$written = (string) ob_get_clean();

$t->assertContains('the inner request ran', $inner, 'buffer left');
$t->assertTrue('what it left was let go of, and ran out of memory, before this one went on', $released);
$t->assertSame('the output handler filtered both writes', $written, '[first][second]');

OxphpDestructProbe::reset(['buffer_released']);
$t->done();
