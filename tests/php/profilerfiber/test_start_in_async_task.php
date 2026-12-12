<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// start() called inside an async task. The pool thread runs the task with no
// request of its own around it, so nothing would ever stop a profile started
// there: every later task on that thread would run profiled. start() does
// nothing on a pool thread. ASYNC_WORKERS=1, so both tasks run on one thread.

$t = new TestCase('start_in_async_task', 'profilerfiber');

$first = oxphp_async(static function (): bool {
    OxPHP\Profile\start();
    return OxPHP\Profile\is_active();
});
$t->assertFalse('start() inside a task does not start a profile', oxphp_async_await($first));

$second = oxphp_async(static fn (): bool => OxPHP\Profile\is_active());
$t->assertFalse('the next task on the thread is not profiled', oxphp_async_await($second));

$t->done();
