<?php

declare(strict_types=1);

// The output buffers an oxphp_async() task opens are its own: another task on its
// thread that writes, opens a buffer or ends one while it waits does nothing to them.
// On one stack for all, PHP would take another task's buffer off it for a task that woke
// up inside its output handler, and free that task's own, still on the stack: the next
// output on the thread would crash the server.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/task_turns.php';

$t = new TestCase('tasks_keep_their_output_buffers_apart', 'fibers');

$load = __DIR__ . '/task_turns.php';
$base = sys_get_temp_dir() . '/oxphp-task-buffers-' . bin2hex(random_bytes(6));

// The profile has one async thread, so both tasks of a pair run on it.

// One wakes up inside its handler, at the end of its buffer, with the other's open.
$first = oxphp_async(static function () use ($load, $base): array {
    require_once $load;
    $turns = new TaskTurns($base);
    $seen = [];
    ob_start(static function (string $buffer) use ($turns, &$seen): string {
        $turns->reach('inside');
        $seen[] = $buffer . ' ' . $turns->await('opened');
        return '';
    });
    echo 'first';
    ob_end_flush();
    $seen[] = ob_get_level();
    $turns->reach('ended');
    return $seen;
});
$second = oxphp_async(static function () use ($load, $base): array {
    require_once $load;
    $turns = new TaskTurns($base);
    $met = $turns->await('inside');
    $level = ob_get_level();
    ob_start();
    echo 'second, ';
    $turns->reach('opened');
    $met .= ' ' . $turns->await('ended');
    echo str_repeat('more ', 3);
    return [$met, $level, ob_get_clean(), ob_get_level()];
});
$t->assertSame('a task ends its buffer', oxphp_async_await($first, 10.0), ['first met', 0]);
$t->assertSame(
    'another has its own, whole',
    oxphp_async_await($second, 10.0),
    ['met met', 0, 'second, more more more ', 0]
);

// Both write in turns, two buffers deep, and each ends its own.
$writes = static function (string $name, string $other) use ($load, $base): array {
    require_once $load;
    $turns = new TaskTurns($base);
    ob_start();
    echo "$name 1 ";
    ob_start(static fn (string $buffer): string => strtoupper($buffer));
    echo "$name 2 ";
    $turns->reach("$name.1");
    $met = $turns->await("$other.1");
    echo "$name 3 ";
    ob_end_flush();
    echo "$name 4";
    $turns->reach("$name.2");
    $met .= ' ' . $turns->await("$other.2");
    return [$met, ob_get_clean()];
};
$left = oxphp_async($writes, 'left', 'right');
$right = oxphp_async($writes, 'right', 'left');
$t->assertSame(
    'tasks that write in turns: the first',
    oxphp_async_await($left, 10.0),
    ['met met', 'left 1 LEFT 2 LEFT 3 left 4']
);
$t->assertSame(
    'tasks that write in turns: the second',
    oxphp_async_await($right, 10.0),
    ['met met', 'right 1 RIGHT 2 RIGHT 3 right 4']
);

// What a task leaves open ends with it, through its handler, and not with the thread's
// next moment without a task.
$leaves = oxphp_async(static function () use ($load, $base): string {
    require_once $load;
    $turns = new TaskTurns($base);
    $met = $turns->await('waits');
    ob_start(static function (string $buffer) use ($turns): string {
        $turns->reach('flushed', $buffer);
        return $buffer;
    });
    echo 'left open, ';
    ob_start(null, 0, 0); // which ob_end_clean() and its like refuse to end
    echo 'this one too';
    return $met;
});
$stays = oxphp_async(static function () use ($load, $base): array {
    require_once $load;
    $turns = new TaskTurns($base);
    $turns->reach('waits');
    return [$turns->await('flushed'), $turns->said('flushed'), ob_get_level()];
});
$t->assertSame('a task leaves a buffer open', oxphp_async_await($leaves, 10.0), 'met');
$t->assertSame(
    'which has ended while the thread still has a task',
    oxphp_async_await($stays, 10.0),
    ['met', 'left open, this one too', 0]
);

// Nor does an exception keep that handler from running, thrown as what the task's shutdown
// functions held goes ahead of the buffers.
$throws = oxphp_async(static function () use ($load, $base): string {
    require_once $load;
    ob_start(static function (string $buffer) use ($base): string {
        (new TaskTurns($base))->reach('after', $buffer);
        return '';
    });
    echo 'left open as well';
    $held = new TaskThrowsAsItGoes();
    register_shutdown_function(static fn () => $held);
    return 'done';
});
$t->assertSame('a task leaves one open, and what throws', oxphp_async_await($throws, 10.0), 'done');
$next = oxphp_async(static fn (): int => ob_get_level());
$t->assertSame('no buffer is left for the next task', oxphp_async_await($next, 10.0), 0);
// The report of the exception can be in there too.
$t->assertContains('its handler was called', (new TaskTurns($base))->said('after'), 'left open as well');

(new TaskTurns($base))->forget();

$t->done();
