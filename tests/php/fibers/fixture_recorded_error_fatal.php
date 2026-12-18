<?php

declare(strict_types=1);

// Inner self-request for fibers/test_error_handler_hears_after_a_fatal_while_recorded_errors_show.
//
// Includes a file whose compilation raises a deprecation and then fails. From
// PHP 8.5 the engine shows such a kept error ahead of the fatal, and displaying
// it here runs an output handler that fatals itself — with ?pair=1 after it has
// set an error handler and taken it off again.

require_once __DIR__ . '/destruct_probe.php';

OxphpDestructProbe::reset(['recorded_shown']);
ini_set('display_errors', '1');
ob_start(static function (string $buffer): string {
    if (!OxphpDestructProbe::destructed('recorded_shown') && str_contains($buffer, 'mplicitly')) {
        OxphpDestructProbe::mark('recorded_shown');
        if (isset($_GET['pair'])) {
            set_error_handler(static fn (): bool => true);
            restore_error_handler();
        }
        oxphp_destruct_probe_fatal();
    }

    return $buffer;
}, 1);

include __DIR__ . '/recorded_error_then_fatal.inc.php';

echo 'not reached';
