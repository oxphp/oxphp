<?php

declare(strict_types=1);

// A fatal error raised while the server builds $_SERVER, read back by
// test_worker_survives_server_vars_fatal.
//
// PHP builds $_SERVER when it compiles the first code that names it, or loads
// that code from OPcache, so this file does not: it sets an error handler first
// and then names it in eval(), which OPcache never compiles — on PHP 8.4 it takes
// the handler away while it compiles a file. The profile's environment holds a
// variable whose name nests deeper than its max_input_nesting_level; registering
// it raises a warning, and the fatal error this handler raises for it unwinds the
// registration by longjmp. Only with display_errors off does PHP raise that
// warning.

ini_set('display_errors', '0');

$marker = '/tmp/oxphp-server-vars-marker.json';
@unlink($marker);
register_shutdown_function(static function () use ($marker): void {
    file_put_contents($marker, json_encode(error_get_last()));
});

set_error_handler(static function (int $severity, string $message): bool {
    trigger_error("from the handler: $message", E_USER_ERROR);
    return true;
}, E_WARNING);

eval('return $_SERVER;');

echo "the fatal error was not raised\n";
