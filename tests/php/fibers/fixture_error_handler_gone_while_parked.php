<?php

declare(strict_types=1);

// Inner self-request for
// fibers/test_error_handler_that_went_while_a_request_was_parked_is_not_read.
//
// Installs an error handler nothing else holds, and raises an error it hears in a
// Fiber and suspends. Hands the Fiber to the test, parks until the test has
// resumed it, and fatals.

require_once __DIR__ . '/error_handler_fatal_probe.php';

ini_set('display_errors', '0');

$label = 'parked';
set_error_handler(static function () use ($label): bool {
    Fiber::suspend($label);

    return true;
});
OxphpErrorHandlerFatalProbe::$fiber = new Fiber(static fn () => trigger_error('heard', E_USER_WARNING));
OxphpErrorHandlerFatalProbe::$fiber->start();

OxphpDestructProbe::mark('handler_parked');
for ($i = 0; $i < 300 && !OxphpDestructProbe::destructed('go_on_1'); $i++) {
    usleep(10_000);
}
OxphpDestructProbe::mark('left_the_park_1');
oxphp_destruct_probe_fatal();
