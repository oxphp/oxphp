<?php

declare(strict_types=1);

// A fatal error PHP catches itself, in the destructor of an object an oxphp_async() task
// left behind: the destructor goes on, its frames are gone by the time the thread looks
// at the fatal, and nothing is to be read out of them: whatever code ran next has written
// over them.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('caught_fatal_between_tasks_spares_the_thread', 'fibers');

$base = sys_get_temp_dir() . '/oxphp-task-leaves-' . bin2hex(random_bytes(6));
file_put_contents("$base.php", '<?php abstract class OxphpTaskLeavesFatal { abstract public function f() {} }');

for ($i = 1; $i <= 3; $i++) {
    // The profile has one async thread, so the second task starts after the release of
    // the first one's leavings.
    $leaves = oxphp_async(static function (string $load, string $base): string {
        static $left = null;
        require_once $load;
        // What opcache_compile_file() warns with goes to it. Not a throwing one.
        set_error_handler(static fn (): bool => true);
        $left = new OxphpTaskLeaves("$base.php", "$base.marker");
        return get_debug_type($left);
    }, __DIR__ . '/task_swallowed_fatal.php', $base);
    $t->assertSame("turn {$i}: a task leaves an object behind", oxphp_async_await($leaves, 10.0), 'OxphpTaskLeaves');

    $next = oxphp_async(static function (): int {
        restore_error_handler();
        return 42;
    });
    $t->assertSame("turn {$i}: the next task on the thread runs", oxphp_async_await($next, 10.0), 42);
    $t->assertSame(
        "turn {$i}: after a fatal that was caught in the destructor",
        is_file("$base.marker") ? file_get_contents("$base.marker") : 'no destructor',
        'caught'
    );
    @unlink("$base.marker");
}

unlink("$base.php");

$t->done();
