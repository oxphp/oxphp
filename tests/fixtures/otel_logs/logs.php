<?php
// One case per request, named by `case`; `id` puts a mark of its own in every
// message the case logs, so that its records can be told apart from the rest.
$id = $_GET['id'] ?? '';
switch ($_GET['case'] ?? '') {
    case 'warning':
        trigger_error("w-$id", E_USER_WARNING);
        break;
    case 'error_log':
        error_log("el-$id");
        break;
    case 'masked':
        error_reporting(E_ALL & ~E_USER_NOTICE);
        trigger_error("m-$id", E_USER_NOTICE);
        break;
    case 'eh_throw':
        // The constructor turns the warning it raises into the exception.
        try {
            new SplFileObject("/nope-$id");
        } catch (RuntimeException) {
        }
        break;
    case 'handled':
        set_error_handler(static function (int $type, string $message): bool {
            error_log("h-$message");
            return true;
        });
        trigger_error("hw-$id", E_USER_WARNING);
        break;
    case 'async':
        oxphp_async_await(oxphp_async(static function (string $id): bool {
            return trigger_error("a-$id", E_USER_WARNING);
        }, $id), 10.0);
        break;
    case 'fatal':
        fatal_in_a_function($id);
        break;
    case 'uncaught':
        throw new LogsBoom("cu-$id");
    case 'profiled':
        warn_in_a_profiled_function($id);
        break;
    case 'repeated':
        ini_set('ignore_repeated_errors', '1');
        for ($i = 0; $i < 3; $i++) {
            trigger_error("r-$id", E_USER_WARNING);
        }
        break;
    case 'fatal_shutdown':
        // PHP writes no line for this fatal, so none comes to take the mark its
        // export puts up for that line; the shutdown function runs before the
        // request ends.
        ini_set('log_errors', '0');
        register_shutdown_function(static function () use ($id): void {
            // Starts the way a line PHP writes for an error does.
            error_log("PHP shutdown-$id");
        });
        trigger_error("fs-$id", E_USER_ERROR);
        break;
    case 'burst':
        // More than a collector takes in one request: a gRPC one, 4 MiB.
        ini_set('display_errors', '0');
        $long = str_repeat('x', 8000);
        for ($i = 0; $i < 600; $i++) {
            trigger_error("big-$id-$i $long", E_USER_NOTICE);
        }
        break;
    case 'flood':
        ini_set('display_errors', '0');
        for ($i = 0; $i < 100000; $i++) {
            trigger_error("f-$id", E_USER_NOTICE);
        }
        break;
}
echo 'ok';

final class LogsBoom extends RuntimeException
{
}

// mark() flushes the profiler's buffered calls, which puts this function's
// span on top of the request's profiling context.
function warn_in_a_profiled_function(string $id): void
{
    OxPHP\Profile\mark('logs');
    trigger_error("p-$id", E_USER_WARNING);
}

function fatal_in_a_function(string $id): void
{
    trigger_error("fatal-$id", E_USER_ERROR);
}
