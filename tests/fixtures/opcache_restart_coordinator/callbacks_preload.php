<?php

declare(strict_types=1);

// Preloaded for scenarios F to I: code that one thread hands another. A
// restart keeps it, so a thread that started without the cache and runs it
// must not hold the restart, unless it runs in or is called on a class the
// restart drops (scenarios H and I).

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

// The parent whose factory scenario H's pool calls on a class it does not
// preload: the call runs this code with that class as static, which a
// restart drops.
class OpcacheRestartCoordBase
{
    public static function make(): ArrayObject
    {
        error_log('MARK-FACTORY');
        return new ArrayObject();
    }
}

// The trait whose method scenario I's task runs, as a method of a class it does
// not preload, under a name that class gives it.
trait OpcacheRestartCoordTrait
{
    public static function park(float $park): void
    {
        $until = microtime(true) + 0.002;
        while (microtime(true) < $until) {
        }
        oxphp_sleep($park);
    }
}
