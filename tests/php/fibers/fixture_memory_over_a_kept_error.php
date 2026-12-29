<?php

declare(strict_types=1);

// Inner request for fibers/test_recorded_errors_leave_no_list_when_their_display_fails.
//
// Has PHP link a class with an error it keeps until that is done, and says how many errors
// that was and what the worker's memory grew by.

$errors = 0;
set_error_handler(static function () use (&$errors): bool {
    $errors++;

    return true;
});
$class = 'OxphpKeptError' . bin2hex(random_bytes(4));
$before = memory_get_usage();
eval("class {$class} implements IteratorAggregate { function getIterator() { return new ArrayIterator([]); } }");
$grown = memory_get_usage() - $before;
restore_error_handler();

echo json_encode(['errors' => $errors, 'grown' => $grown]);
