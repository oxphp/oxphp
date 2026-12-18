<?php

declare(strict_types=1);

// A fatal inside an output handler of an oxphp_async() task leaves output working
// for the other tasks on its thread. A handler that starts a buffer makes PHP turn
// output off for the thread, and the pool turns it on again only with no task left
// on it: a task paused meanwhile would then have a buffer it starts stay empty.
//
// With ?waited=1 the handler has waited before it starts the buffer: PHP still knows
// it for the one that is running.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

$waits = isset($_GET['waited']);
$t = new TestCase('task_fatal_inside_an_output_handler_leaves_the_next_its_output' . ($waits ? '_waited' : ''), 'fibers');

$base = sys_get_temp_dir() . '/oxphp-task-output-' . bin2hex(random_bytes(6));

// The profile has one async thread, so both run on it, the second while the first
// is paused.
$neighbour = oxphp_async(static function () use ($base): string {
    file_put_contents("$base.parked", '1');
    for ($i = 0; $i < 100 && !is_file("$base.failed"); $i++) {
        usleep(20_000);
    }
    ob_start();
    echo 'captured';

    return (string) ob_get_clean();
});
for ($i = 0; $i < 100 && !is_file("$base.parked"); $i++) {
    usleep(20_000);
}

$failing = oxphp_async(static function () use ($base, $waits): string {
    ob_start(static function (string $buffer) use ($base, $waits): string {
        file_put_contents("$base.handler", '1');
        if ($waits) {
            usleep(50_000);
        }
        ob_start();

        return $buffer;
    });
    echo 'x';
    ob_end_flush();

    return 'went on';
});

$message = null;
try {
    $message = 'returned ' . oxphp_async_await($failing);
} catch (\Throwable $e) {
    $message = $e->getMessage();
}
file_put_contents("$base.failed", '1');

$t->assertTrue('the output handler of the failing task ran', is_file("$base.handler"));
$t->assertContains('and the task failed in it', $message, 'Cannot use output buffering in output buffering display handlers');
$t->assertSame('a buffer the paused one starts then holds what it wrote', oxphp_async_await($neighbour), 'captured');

foreach (glob("$base.*") ?: [] as $file) {
    unlink($file);
}

$t->done();
