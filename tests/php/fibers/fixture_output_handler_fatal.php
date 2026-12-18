<?php

declare(strict_types=1);

// Inner self-request for
// fibers/test_fatal_inside_an_output_handler_leaves_the_worker_its_output: fails
// inside an output handler of its own, started over a plain buffer.
//
//   (none)         the handler fatals as the script flushes it;
//   ?how=end       it fatals as the end of the request flushes it;
//   ?how=timeout   it outlives the request's time limit;
//   ?how=start     it starts a buffer, which PHP answers by giving up every
//                  buffer and turning output off before it fatals.

require_once __DIR__ . '/destruct_probe.php';

$how = (string) ($_GET['how'] ?? '');

ini_set('display_errors', '0');
register_shutdown_function(static function (): void {
    echo 'from-shutdown ';
});

ob_start();
echo 'below ';
ob_start(static function (string $buffer) use ($how): string {
    OxphpDestructProbe::mark('output_handler_ran');
    if ($how === 'timeout') {
        set_time_limit(1);
        while (true) {
        }
    }
    if ($how === 'start') {
        ob_start();
    }
    oxphp_destruct_probe_fatal();

    return $buffer;
});
echo 'unfiltered ';
if ($how === 'end') {
    return;
}
ob_end_flush();

echo 'not reached';
