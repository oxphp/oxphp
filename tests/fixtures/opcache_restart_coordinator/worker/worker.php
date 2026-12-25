<?php

declare(strict_types=1);

// A bootstrap as long as an application's, so that a pool whose workers all
// leave at once serves nothing for that long.
usleep(1000 * (int) (getenv('BOOT_MS') ?: 1500));

oxphp_worker(static function (): void {
    if (($_GET['do'] ?? '') === 'reset') {
        echo 'reset ', var_export(opcache_reset(), true), "\n";
        return;
    }
    if (($_GET['do'] ?? '') === 'busy') {
        // Keeps the worker from taking another request, as a sleep it could
        // park in would not.
        $until = microtime(true) + 3;
        while (microtime(true) < $until) {
        }
    }
    echo "ok\n";
});
