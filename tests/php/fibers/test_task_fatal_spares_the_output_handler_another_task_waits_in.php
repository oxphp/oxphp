<?php

declare(strict_types=1);

// An output handler of one oxphp_async() task goes on working after another task
// on its thread did something to output, or failed, while the handler waited.
// Tasks on a thread share PHP's one stack of output buffers.
//
//   (none)      the other task fails with a plain fatal: its recovery is not to
//               take the waiting handler for one the fatal left;
//   ?other=ob   the other task starts a buffer and ends it, which PHP answers,
//               while a handler is noted as running, by freeing every handler.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/../engine_fatal.php';

$buffers = ($_GET['other'] ?? '') === 'ob';
$t = new TestCase('task_fatal_spares_the_output_handler_another_task_waits_in' . ($buffers ? '_ob' : ''), 'fibers');

$base = sys_get_temp_dir() . '/oxphp-task-waits-' . bin2hex(random_bytes(6));
$helper = realpath(__DIR__ . '/../engine_fatal.php');

// The profile has one async thread, so both run on it.
$waiting = oxphp_async(static function () use ($base): string {
    $seen = [];
    ob_start(static function (string $buffer) use ($base, &$seen): string {
        $seen[] = $buffer;
        if ($buffer === 'first') {
            file_put_contents("$base.inside", '1');
            for ($i = 0; $i < 100 && !is_file("$base.ended"); $i++) {
                usleep(20_000);
            }
            $seen[] = is_file("$base.ended") ? 'waited' : 'gave-up';
        }

        return '';
    });
    echo 'first';
    ob_flush();
    echo 'second';
    $held = (string) ob_get_contents();
    ob_end_flush();

    return implode(',', $seen) . "|$held";
});
for ($i = 0; $i < 100 && !is_file("$base.inside"); $i++) {
    usleep(20_000);
}

$other = oxphp_async(static function () use ($base, $buffers, $helper): string {
    if (!$buffers) {
        require_once $helper;
        engine_fatal('OxphpTaskOutputFatal');
    }
    ob_start();
    echo 'other';

    return (string) ob_get_clean();
});
try {
    $answer = oxphp_async_await($other);
} catch (\Throwable $e) {
    $answer = $e->getMessage();
}
file_put_contents("$base.ended", '1');

$t->assertTrue('the first task was inside its output handler', is_file("$base.inside"));
if ($buffers) {
    $t->assertSame('the other task has its own buffer', $answer, 'other');
} else {
    $t->assertContains('the other task failed', $answer, 'cannot contain body');
}
$t->assertSame(
    'the handler waited past the end of the other task, was called for both writes, and the buffer held the second',
    oxphp_async_await($waiting),
    'first,waited,second|second'
);

foreach (glob("$base.*") ?: [] as $file) {
    unlink($file);
}

$t->done();
