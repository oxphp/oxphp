<?php

declare(strict_types=1);

// Included by worker_entry.php at boot once
// fibers/test_boot_registrations_belong_to_the_worker has armed it: a shutdown
// function and a declare(ticks) function the bootstrap registers, as an
// application that flushes its logs at exit or keeps a watchdog on ticks does.
// The shutdown function records error_get_last(), as one that reports a crash
// at exit reads it.

register_shutdown_function(static function (): void {
    file_put_contents(
        sys_get_temp_dir() . '/oxphp-entry-boot-registrations.ran',
        json_encode([
            'uri' => $_SERVER['REQUEST_URI'] ?? null,
            'error' => error_get_last()['message'] ?? null,
        ]) . "\n",
        FILE_APPEND
    );
    echo '[boot shutdown output]';
});

// Kept where a request can reach it, to unregister it.
$GLOBALS['oxphp_boot_tick'] = static function (): void {
    $GLOBALS['oxphp_boot_ticks'] = ($GLOBALS['oxphp_boot_ticks'] ?? 0) + 1;
};
register_tick_function($GLOBALS['oxphp_boot_tick']);
