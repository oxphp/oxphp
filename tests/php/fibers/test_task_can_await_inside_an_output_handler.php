<?php

declare(strict_types=1);

// An output handler of an oxphp_async() task can await another task. The profile
// has one async thread, so the awaited task runs only if the one that waits in the
// handler leaves the thread to it.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('task_can_await_inside_an_output_handler', 'fibers');

$task = oxphp_async(static function (): string {
    $answer = 'the handler was not called';
    ob_start(static function (string $buffer) use (&$answer): string {
        try {
            $answer = (string) oxphp_async_await(oxphp_async(static fn (): string => 'nested'), 2.0);
        } catch (\Throwable $e) {
            $answer = get_class($e) . ': ' . $e->getMessage();
        }

        return '';
    });
    echo 'x';
    ob_end_flush();

    return $answer;
});

$t->assertSame('the handler got the answer of the task it awaited', oxphp_async_await($task, 6.0), 'nested');

$t->done();
