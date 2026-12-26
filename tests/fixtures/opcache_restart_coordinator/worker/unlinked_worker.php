<?php

declare(strict_types=1);

// Scenario J: a pool the workers share, whose factory is a method of the class
// opcache.preload compiled but could not link. Each request keeps its slot, and
// its worker, busy for a second, so that of two at once one runs the factory
// of the other's worker.
require __DIR__ . '/../unlinked/parent.php';
require __DIR__ . '/../unlinked/child.php';

oxphp_worker(static function (): void {
    if (($_GET['do'] ?? '') !== 'pool') {
        echo "ok\n";
        return;
    }
    $pool = OxPHP\Shared\Registry::pool('unlinked', static fn (): OxPHP\Shared\Pool => new OxPHP\Shared\Pool(
        factory: [OpcacheRestartUnlinkedChild::class, 'make'],
        maxSize: 8,
    ));
    try {
        $pool->with(static function (object $made): void {
            $until = microtime(true) + 1;
            while (microtime(true) < $until) {
            }
            echo 'made ', $made::class, "\n";
        });
    } catch (Error $e) {
        echo $e->getMessage(), "\n";
    }
});
