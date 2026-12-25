<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// What an oxphp_async() task sets with putenv() ends with the task, as what a
// request sets ends with the request. A pool thread runs one PHP request for
// its whole life, so without this the variable would stay set for every later
// task and request in the process until that thread exits.

$t = new TestCase('putenv_task_rolled_back', 'async');

$name = 'OX_TASK_ENV';

/** What a child process started now inherits for $name, or null if unset. */
$childSees = static function (string $name): ?string {
    $out = [];
    $rc = -1;
    exec('printenv ' . escapeshellarg($name), $out, $rc);
    return $rc === 0 ? implode("\n", $out) : null;
};

$t->assertSame('the variable is unset before the task', getenv($name), false);

$seen = oxphp_async_await(oxphp_async(static function () use ($name): array {
    $set = putenv("{$name}=task-value");
    return [$set, getenv($name)];
}));
$t->assertSame('the task set the variable and read it back', $seen, [true, 'task-value']);

$t->assertSame('getenv() once the task has ended', getenv($name), false);
$t->assertNull('a child process inherits nothing once the task has ended', $childSees($name));
$t->assertSame(
    'a later task does not read it either',
    oxphp_async_await(oxphp_async(static fn () => getenv($name))),
    false
);
$t->done();
