<?php

declare(strict_types=1);

// Inner self-request for
// fibers/test_wait_after_a_dropped_out_of_memory_exit_ends_the_request.
//
// Runs out of memory in an error handler that array_sum() calls for an element it
// cannot add. The engine ends the request with the exception exit() raises, and
// array_sum() drops any its addition fails with, so the script runs on.
// ?wait=sleep or ?wait=await is the first wait it then reaches.

header('Content-Type: text/plain');
register_shutdown_function(static function (): void {
    restore_error_handler();
    echo "SHUTDOWN\n";
});
$task = oxphp_async(static fn (): string => 'task');
set_error_handler(static function (): bool {
    static $calls = 0;
    if ($calls++ === 0) {
        for ($all = [];;) {
            // A size no constant folding sees, so that each turn allocates.
            $all[] = str_repeat('x', random_int(4071, 4071));
        }
    }

    return true;
});

echo 'SUM: ', array_sum([1, '5 apples']), "\n";
if (($_GET['wait'] ?? '') === 'await') {
    oxphp_async_await($task, 5.0);
} else {
    oxphp_sleep(0.1);
}
echo "RAN ON\n";
