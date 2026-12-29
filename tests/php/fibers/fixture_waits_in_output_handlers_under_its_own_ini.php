<?php

declare(strict_types=1);

// For fibers/test_a_request_a_recycle_ends_keeps_its_own_ini. Waits in its body, then in a
// shutdown function and in three output handlers: once more than a worker that exits has a
// request go on from where it waits. As the Fiber is destroyed, the last handler writes
// the ini it finds and whether it can read a file outside the temporary directory and the
// web root. ?name= names the request, and with ?own=1 it restricts itself to those two and
// sets a user_agent of its own. With ?fatal=1 that handler then fails with a fatal error.

require_once __DIR__ . '/frames_at_recycle_probe.php';

if (!function_exists('oxphp_write_down_its_ini')) {
    function oxphp_write_down_its_ini(string $name): void
    {
        file_put_contents(OxphpFramesAtRecycle::MARKER . "-$name", json_encode([
            'open_basedir' => ini_get('open_basedir'),
            'user_agent' => ini_get('user_agent'),
            'reads outside' => @file_get_contents('/etc/passwd') !== false,
        ]));
    }
}

set_error_handler(null); // the worker can have one of an earlier request standing
$name = (string) $_GET['name'];
if (isset($_GET['own'])) {
    ini_set('open_basedir', sys_get_temp_dir() . ':/var/www/html');
    ini_set('user_agent', "of $name");
}
register_shutdown_function(static function (): void {
    oxphp_sleep(60.0);
});
for ($i = 0; $i < 3; $i++) {
    ob_start(static function () use ($name): string {
        try {
            oxphp_sleep(60.0);
        } finally {
            oxphp_write_down_its_ini($name);
            if (isset($_GET['fatal'])) {
                eval('class OxphpEndedTwice {} class OxphpEndedTwice {}');
            }
        }
        return '';
    });
}
echo 'x';
OxphpFramesAtRecycle::$parked = true;
oxphp_sleep(60.0);
