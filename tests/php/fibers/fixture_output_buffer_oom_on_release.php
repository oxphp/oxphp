<?php

declare(strict_types=1);

// Inner self-request for fibers/test_oom_between_requests_spares_a_waiting_output_handler:
// leaves an output buffer that cannot be removed, whose callback is the last thing
// holding an object that runs out of memory as it goes. The end of a request ends no
// such buffer, so the worker lets go of it before it resumes another request. The
// destructor leaves a mark first.

require_once __DIR__ . '/destruct_probe.php';

ini_set('display_errors', '0');

// Anonymous: a named class declared here would be declared again by the next
// request on this worker to include this file.
$held = new class () {
    public function __destruct()
    {
        OxphpDestructProbe::mark('buffer_released');
        $s = 'x';
        for (;;) {
            $s .= $s;
        }
    }
};
ob_start(static function (string $buffer) use ($held): string {
    return $buffer;
}, 0, PHP_OUTPUT_HANDLER_FLUSHABLE);
unset($held);

echo 'buffer left';
ob_flush();
