<?php

declare(strict_types=1);

// Preloaded for scenarios F and G: code that one thread hands another. A
// restart keeps it, so a thread that started without the cache and runs it
// must not hold the restart.

// The pool the workers of scenario F share by name. Its factory runs on each
// worker that acquires from it, and on all but one of them it is another
// worker's.
function opcache_restart_coord_pool(): OxPHP\Shared\Pool
{
    return new OxPHP\Shared\Pool(
        factory: static function (): ArrayObject {
            error_log('MARK-FACTORY');
            return new ArrayObject();
        },
        maxSize: 64,
    );
}

// The task of scenario G. It stays busy briefly before it parks, as a task does
// before its first I/O: the pool thread awake first would otherwise take the
// whole batch and leave the other one idle until the next.
function opcache_restart_coord_task(): Closure
{
    return static function (float $park): void {
        $until = microtime(true) + 0.002;
        while (microtime(true) < $until) {
        }
        oxphp_sleep($park);
    };
}
