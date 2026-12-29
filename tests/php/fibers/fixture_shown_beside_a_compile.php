<?php

declare(strict_types=1);

// Inner request for fibers/test_an_error_shown_beside_a_compile_leaves_autoloading_on.
//
// Each displays something through an output handler that waits. With ?of=compile it is a
// deprecation in code being compiled, and the wait is the shorter one; with ?of=warning it
// is a warning of code that runs, and the compile is over by the time that wait is.
// With ?fiber=1 the compile is in a Fiber of its own, which the output handler suspends for
// as long: a request cannot wait in the middle of a compile it runs itself.

$compile = ($_GET['of'] ?? '') === 'compile';
$fiber = ($_GET['fiber'] ?? '') === '1';
$waited = false;
ini_set('display_errors', '1');
set_error_handler(null); // the worker can have one of an earlier request standing
$wait = static function (string $output) use ($compile, $fiber, &$waited): string {
    if (!$waited) {
        $waited = true;
        if ($compile && $fiber) {
            Fiber::suspend();
        } else {
            usleep($compile ? 400000 : 900000); // hooked
        }
    }
    return $output;
};
$code = 'function oxphp_beside_' . bin2hex(random_bytes(4)) . '(stdClass $x = null): void {} return "COMPILED";';
if ($compile && $fiber) {
    $compiling = new Fiber(static function () use ($wait, $code): void {
        ob_start($wait, 1);
        echo eval($code);
        ob_end_flush();
    });
    $compiling->start();
    usleep(400000); // hooked
    $compiling->resume();

    return;
}
ob_start($wait, 1);
if ($compile) {
    echo eval($code);
} else {
    usleep(150000); // hooked: so that the other is in its compile
    $none = [];
    $none['missing'];
    echo 'WARNED';
}
