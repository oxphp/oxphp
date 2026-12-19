<?php

declare(strict_types=1);

// Inner self-request for
// fibers/test_error_handler_that_sets_the_next_outlives_a_fatal_inside_it: raises
// nine errors from one statement, each heard by a handler that sets the next one
// inside its call. The ninth fatals instead. With ?closure=1 they are closures.

require_once __DIR__ . '/error_handler_fatal_probe.php';

ini_set('display_errors', '0');

$run = (string) ($_GET['run'] ?? '?');
(new OxphpErrorHandlerRenewed(1, 9, $run, isset($_GET['closure'])))->set();
for ($i = 0; $i < 9; $i++) {
    trigger_error("renew-$run", E_USER_WARNING);
}

echo 'not reached';
