<?php
final class LogsBoom extends RuntimeException
{
}

// Which boot of a worker this is: the file outlives the worker that writes it.
$boots = sys_get_temp_dir() . '/otel-logs-boots';
$boot = (int) @file_get_contents($boots) + 1;
file_put_contents($boots, (string) $boot);
// Before oxphp_worker(), in no request, and on the first boot before the
// server is ready.
trigger_error("boot-$boot", E_USER_DEPRECATED);

oxphp_worker(static function (): void {
    $id = $_GET['id'] ?? '';
    switch ($_GET['case'] ?? '') {
        case 'warning':
            trigger_error("ww-$id", E_USER_WARNING);
            break;
        case 'fatal':
            // PHP writes no line for this fatal, so none comes to take the mark
            // its export puts up for that line, and the bailout skips the
            // clearing after the engine's callback returns.
            ini_set('log_errors', '0');
            trigger_error("sticky-$id", E_USER_ERROR);
            break;
        case 'after':
            // Starts the way a line PHP writes for an error does, which is what
            // a mark left up takes for that line's echo.
            error_log("PHP after-$id");
            break;
        case 'uncaught':
            throw new LogsBoom("boom-$id");
        case 'apm':
            $span = oxphp_apm_start('logs-child');
            trigger_error("apm-$id", E_USER_WARNING);
            oxphp_apm_end($span);
            break;
        case 'retire':
            OxPHP\Server\Worker::current()->scheduleExit();
            break;
    }
    echo 'ok';
});

// After the worker's last request, in no request.
error_log("retired-$boot");
