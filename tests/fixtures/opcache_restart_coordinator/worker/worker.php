<?php

declare(strict_types=1);

// A bootstrap as long as an application's, so that a pool whose workers all
// leave at once serves nothing for that long.
usleep(1000 * (int) (getenv('BOOT_MS') ?: 1500));

$childPool = null;
if (getenv('POOL') === 'child') {
    // Scenario H: once a request has bound the pool, a worker makes a slot as
    // it boots, through the factory of the worker that bound it while that one
    // runs. A worker that binds it again while the restart waits does so with
    // a child class of its own memory.
    require __DIR__ . '/child.php';
    $childPool = static fn (): OxPHP\Shared\Pool => new OxPHP\Shared\Pool(
        factory: [OpcacheRestartCoordChild::class, 'make'],
        maxSize: 64,
    );
    if (is_file('/tmp/coord-bound')) {
        try {
            OxPHP\Shared\Registry::pool('coordchild', $childPool)->with(static fn (): null => null);
        } catch (Throwable $e) {
            error_log('MARK-REFUSED ' . $e->getMessage());
        }
    }
} elseif (getenv('POOL')) {
    // A slot of the pool every worker shares, made as the worker boots: a
    // replacement runs the factory of the worker that bound the pool.
    OxPHP\Shared\Registry::pool('coord', 'opcache_restart_coord_pool')->with(static fn (): null => null);
}

oxphp_worker(static function () use ($childPool): void {
    if (($_GET['do'] ?? '') === 'reset') {
        echo 'reset ', var_export(opcache_reset(), true), "\n";
        return;
    }
    if (($_GET['do'] ?? '') === 'bind') {
        // Scenario H: this worker binds the pool and stays busy while others
        // are replaced. It booted with the cache, so the restart then makes it
        // leave as well.
        OxPHP\Shared\Registry::pool('coordchild', $childPool)->with(static fn (): null => null);
        touch('/tmp/coord-bound');
        $until = microtime(true) + (float) ($_GET['s'] ?? 4);
        while (microtime(true) < $until) {
        }
        error_log('MARK-UNBUSY');
        echo "bound\n";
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
