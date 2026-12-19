<?php

declare(strict_types=1);

// Inner request for fibers/test_an_error_shown_beside_a_compile_leaves_autoloading_on.
//
// Each displays something through an output handler that waits. With ?of=compile it is a
// deprecation in code being compiled, and the wait is the shorter one; with ?of=warning it
// is a warning of code that runs, and the compile is over by the time that wait is.

$compile = ($_GET['of'] ?? '') === 'compile';
$waited = false;
ini_set('display_errors', '1');
set_error_handler(null); // the worker can have one of an earlier request standing
ob_start(static function (string $output) use ($compile, &$waited): string {
    if (!$waited) {
        $waited = true;
        usleep($compile ? 400000 : 900000); // hooked
    }
    return $output;
}, 1);
if ($compile) {
    echo eval('function oxphp_beside_' . bin2hex(random_bytes(4)) . '(stdClass $x = null): void {} return "COMPILED";');
} else {
    usleep(150000); // hooked: so that the other is in its compile
    $none = [];
    $none['missing'];
    echo 'WARNED';
}
