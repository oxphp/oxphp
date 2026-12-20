<?php

declare(strict_types=1);

// Inner self-request for fibers/test_shared_closure_fatal_releases,
// fibers/test_shared_pool_destroy_fatal, fibers/test_shared_pool_drop_fatal and
// fibers/test_shared_pool_factory_capture_fatal.
//
// A fatal raised inside a callable that a Shared\* method runs on the caller's
// behalf: the closure of Mutex::withLock and tryWithLock, the factory of
// Once::getOrInit, of a Registry get-or-create and of a Pool, the body of
// Pool::with, the destroy callback Pool::evict runs on each idle slot, the
// callback of Map::forEach. While the callable runs, every one
// of these methods but Map::forEach holds something — the lock, the cell's init
// lock, the key's creation slot, a slot of the pool or the budget for one — and
// it gives that back when the callable returns or throws. A fatal does neither: it ends the request from
// inside the callable, and what the method held has to be given back on the
// fatal's way out, or it stays held for the life of the process. The same goes
// for a fatal just around the callable while the method holds it: from the
// autoloader that resolving a named callable runs, from the destructor of a
// value the callable returned and the method could not store, or from releasing
// the copy of its state a Mutex keeps until it has stored it.
//
// Every primitive is bound in the Registry under the run id the test passes, so
// the test can reach the same ones once this request is over, and a second run
// against the same server starts from fresh ones.
//
// The pool_drop_* cases raise the fatal from the destroy callback a pool's own
// teardown runs, when the last reference to the pool goes away: what that
// teardown was doing has to be finished on the fatal's way out.

use OxPHP\Shared\Counter;
use OxPHP\Shared\Map;
use OxPHP\Shared\Mutex;
use OxPHP\Shared\Once;
use OxPHP\Shared\Once\FailureMode;
use OxPHP\Shared\Pool;
use OxPHP\Shared\Registry;

$run = (string) ($_GET['run'] ?? '');
$case = (string) ($_GET['case'] ?? '');

// A compile error rather than E_USER_ERROR: this worker keeps the error handler
// an earlier request installed, and that handler turns E_USER_ERROR into an
// exception, which is the path a throw takes and not the one under test. No
// handler sees E_COMPILE_ERROR. The compile fails before the class is bound, so
// nothing is declared and the next run can do the same.
$fatal = static function (): void {
    eval('abstract class OxphpSharedClosureFatal { abstract public function f() {} }');
};

// Runs out of memory, which the engine reports and then ends the request for with
// the exception exit() raises rather than by bailing out.
$outOfMemory = static function (): void {
    for ($s = 'x';;) {
        $s .= $s;
    }
};

// A value a callable can return that the method cannot store, and whose
// destructor raises that fatal: the method frees it once the callable has
// returned, with what it holds still held.
$fatalOnDestruct = static fn (): object => new class ($fatal) {
    public function __construct(private \Closure $fatal)
    {
    }

    public function __destruct()
    {
        ($this->fatal)();
    }
};

// The same, with the exception that ends the request dropped: array_sum() drops
// any that its addition fails with, so the code that called it runs on, here to
// an exception of its own.
$outOfMemoryDropped = static function () use ($outOfMemory): void {
    register_shutdown_function(restore_error_handler(...));
    set_error_handler(static function () use ($outOfMemory): bool {
        $outOfMemory();

        return true;
    });
    array_sum([1, '5 apples']);
    throw new \RuntimeException('thrown after the memory ran out');
};

// A pool nothing but the caller holds, with two idle slots this thread parked
// and a $destroy that counts its calls in the Registry counter $name and fatals
// on the older slot — released first, and the first the pool's teardown
// reaches. $destroy calls $first, when given, before anything else, and $end,
// when given, in place of $fatal.
$poolOfTwo = static function (string $name, ?\Closure $first = null, ?\Closure $end = null) use ($fatal): Pool {
    $end ??= $fatal;
    $calls = Registry::counter($name, static fn (): Counter => new Counter());
    $p = new Pool(
        factory: static fn (): \stdClass => new \stdClass(),
        destroy: static function (\stdClass $r) use ($calls, $end, $first): void {
            if ($first !== null) {
                $first();
            }
            $calls->add();
            if ($r->fatal ?? false) {
                $end();
            }
        },
        maxSize: 2,
    );
    $older = $p->tryAcquire();
    $newer = $p->tryAcquire();
    $older->get()->fatal = true;
    $older->release();
    $newer->release();

    return $p;
};

// Named rather than a closure so the test can take it off again: the worker
// keeps an autoloader across requests, and a declared function with it.
if (!function_exists('oxphp_shared_lazy_fatal_autoload')) {
    function oxphp_shared_lazy_fatal_autoload(string $class): void
    {
        if ($class === 'OxphpSharedLazyFatal') {
            eval('abstract class OxphpSharedLazyFatal { abstract public static function make() {} }');
        }
    }
}

// A fatal cannot be caught. One the method swallowed on its way out would come
// back as the exception the method throws instead, and land here.
try {
    switch ($case) {
        case 'with_lock':
            $m = Registry::mutex("closure-fatal-with-lock-$run", static fn (): Mutex => new Mutex('clean'));
            $m->withLock(static function (mixed &$v) use ($fatal): void {
                $v = 'dirty';
                $fatal();
            });
            break;

        case 'with_lock_parked':
            // The time limit runs out while the closure is parked in a native
            // sleep rather than running: the request is ended from there.
            $m = Registry::mutex("closure-fatal-with-lock-parked-$run", static fn (): Mutex => new Mutex('clean'));
            set_time_limit(1);
            $m->withLock(static function (mixed &$v): void {
                $v = 'dirty';
                usleep(3_000_000);
            });
            break;

        case 'with_lock_destructor':
            // The closure writes and returns, and what it returns cannot be
            // stored: the fatal comes from its destructor, after the closure
            // has finished and while the lock is still held.
            $m = Registry::mutex("closure-fatal-with-lock-destructor-$run", static fn (): Mutex => new Mutex('clean'));
            $m->withLock(static function (mixed &$v) use ($fatalOnDestruct): object {
                $v = 'dirty';
                return $fatalOnDestruct();
            });
            break;

        case 'with_lock_retained':
            // The closure finishes. The copy of its state the Mutex keeps
            // until it has stored it holds the last reference to the map the
            // closure created, and releasing the copy, with the lock still
            // held, runs the destructor of the value a WeakMap kept for it.
            $m = Registry::mutex("closure-fatal-with-lock-retained-$run", static fn (): Mutex => new Mutex('clean'));
            $values = new \WeakMap();
            $m->withLock(static function (mixed &$v) use ($values, $fatalOnDestruct): void {
                $v = new Map();
                $values[$v] = $fatalOnDestruct();
            });
            break;

        case 'try_with_lock':
            $m = Registry::mutex("closure-fatal-try-with-lock-$run", static fn (): Mutex => new Mutex('clean'));
            $m->tryWithLock(static function (mixed &$v) use ($fatal): void {
                $v = 'dirty';
                $fatal();
            });
            break;

        case 'once':
            // Poison, because that is the mode in which the cell would otherwise be
            // left terminal: a fatal is not the factory failing, it is the request
            // being ended, and the next caller has to be able to run it again.
            $o = Registry::once("closure-fatal-once-$run", static fn (): Once => new Once(FailureMode::Poison));
            $o->getOrInit($fatal);
            break;

        case 'once_autoload':
            // The factory is named rather than given, and naming it loads its
            // class: the fatal comes from the autoloader, before any factory
            // has run, with the cell's init lock already taken.
            spl_autoload_register('oxphp_shared_lazy_fatal_autoload');
            $o = Registry::once("closure-fatal-once-autoload-$run", static fn (): Once => new Once(FailureMode::Poison));
            $o->getOrInit(['OxphpSharedLazyFatal', 'make']);
            break;

        case 'registry':
            Registry::counter("closure-fatal-registry-$run", $fatal);
            break;

        case 'registry_destructor':
            // The factory returns, and what it returns cannot be stored: the
            // method frees it, and the fatal comes from its destructor, after
            // the factory has finished.
            Registry::counter("closure-fatal-registry-destructor-$run", $fatalOnDestruct);
            break;

        case 'pool_factory':
            // The factory fatals the first time it runs and only then, so the test
            // can have the pool create a slot afterwards.
            $calls = new Counter();
            $p = Registry::pool("closure-fatal-pool-factory-$run", static fn (): Pool => new Pool(
                factory: static function () use ($calls, $fatal): \stdClass {
                    if ($calls->add() === 1) {
                        $fatal();
                    }
                    return new \stdClass();
                },
                destroy: null,
                maxSize: 1,
            ));
            $p->tryAcquire();
            break;

        case 'pool_with':
            $p = Registry::pool("closure-fatal-pool-with-$run", static fn (): Pool => new Pool(
                factory: static fn (): \stdClass => new \stdClass(),
                destroy: null,
                maxSize: 1,
            ));
            $p->with($fatal);
            break;

        case 'pool_destroy':
        case 'pool_destroy_oom':
        case 'pool_destroy_oom_dropped':
        case 'pool_destroy_oom_destructor':
            // Two idle slots, and evict() takes both off the deque before it
            // runs $destroy on the first. $destroy fatals on that one — the
            // older, released first — and only on it, so the test can tell
            // the slot the fatal was destroying from the one never reached. In
            // the last case $destroy returns, and the object in that slot runs
            // out of memory in its destructor as the slot is freed.
            $end = match ($case) {
                'pool_destroy' => $fatal,
                'pool_destroy_oom' => $outOfMemory,
                'pool_destroy_oom_dropped' => $outOfMemoryDropped,
                'pool_destroy_oom_destructor' => static function (): void {
                },
            };
            $calls = Registry::counter("closure-fatal-$case-calls-$run", static fn (): Counter => new Counter());
            $p = Registry::pool("closure-fatal-$case-$run", static fn (): Pool => new Pool(
                factory: static fn (): object => new class () {
                    public ?string $name = null;
                    public bool $fatal = false;
                    public ?\Closure $onDestruct = null;

                    public function __destruct()
                    {
                        $this->onDestruct?->__invoke();
                    }
                },
                destroy: static function (object $r) use ($calls, $end): void {
                    $calls->add();
                    if ($r->fatal) {
                        $end();
                    }
                },
                maxSize: 2,
            ));
            $older = $p->tryAcquire();
            $newer = $p->tryAcquire();
            $older->get()->fatal = true;
            $newer->get()->name = 'newer';
            if ($case === 'pool_destroy_oom_destructor') {
                $older->get()->onDestruct = $outOfMemory;
            }
            $older->release();
            $newer->release();
            $p->evict();
            break;

        case 'pool_evict_oom_pending':
        case 'pool_evict_oom_dropped':
            // Two idle slots, and evict() called with memory out already:
            // before the engine has reported it, which it does once evict() has
            // returned, or after the exception it ends the request with was
            // dropped.
            $calls = Registry::counter("closure-fatal-$case-calls-$run", static fn (): Counter => new Counter());
            $p = Registry::pool("closure-fatal-$case-$run", static fn (): Pool => new Pool(
                factory: static fn (): \stdClass => new \stdClass(),
                destroy: static function () use ($calls): void {
                    $calls->add();
                },
                maxSize: 2,
            ));
            $older = $p->tryAcquire();
            $newer = $p->tryAcquire();
            $older->release();
            $newer->release();
            if ($case === 'pool_evict_oom_dropped') {
                try {
                    $outOfMemoryDropped();
                } catch (\RuntimeException) {
                }
                $p->evict();
                break;
            }
            $s = str_repeat('x', intdiv(ini_parse_quantity(ini_get('memory_limit')) * 3, 5));
            $s .= $s;
            $p->evict();
            break;

        case 'pool_drop_unset':
            // unset() lets go of the pool, and the engine frees the object.
            $p = $poolOfTwo("closure-fatal-pool-drop-unset-calls-$run");
            unset($p);
            break;

        case 'pool_drop_weak':
            // The same with a weak reference to the pool and a WeakMap keyed
            // by it. Both let go of it before $destroy runs: the object is
            // being freed, so $destroy must not get it back through them, and
            // the WeakMap's value is released then, while destructors still
            // run.
            $seen = Registry::counter("closure-fatal-pool-drop-weak-seen-$run", static fn (): Counter => new Counter());
            $released = Registry::counter(
                "closure-fatal-pool-drop-weak-released-$run",
                static fn (): Counter => new Counter()
            );
            $weak = new \stdClass();
            $p = $poolOfTwo(
                "closure-fatal-pool-drop-weak-calls-$run",
                static function () use ($weak, $seen): void {
                    if ($weak->ref->get() !== null) {
                        $seen->add();
                    }
                }
            );
            $weak->ref = \WeakReference::create($p);
            $map = new \WeakMap();
            $map[$p] = new class ($released) {
                public function __construct(private Counter $released)
                {
                }

                public function __destruct()
                {
                    $this->released->add();
                }
            };
            unset($p);
            break;

        case 'pool_drop_map_remove':
            // The pool is held by a Map alone, and remove() lets go of it
            // inside the method.
            $map = Registry::map("closure-fatal-pool-drop-map-remove-$run", static fn (): Map => new Map());
            $map->set('pool', $poolOfTwo("closure-fatal-pool-drop-map-remove-calls-$run"));
            $map->remove('pool');
            break;

        case 'pool_drop_map_clear':
            // The same with clear(), which lets go of the values while it
            // holds the map's lock.
            $map = Registry::map("closure-fatal-pool-drop-map-clear-$run", static fn (): Map => new Map());
            $map->set('pool', $poolOfTwo("closure-fatal-pool-drop-map-clear-calls-$run"));
            $map->clear();
            break;

        case 'pool_drop_destroy_oom':
            // As pool_drop_unset, with $destroy running out of memory.
            $p = $poolOfTwo("closure-fatal-pool-drop-destroy-oom-calls-$run", null, $outOfMemory);
            unset($p);
            break;

        case 'pool_drop_local_oom':
            // Memory runs out in a function that holds the pool in a local: the
            // engine lets go of the pool as it ends the function.
            (static function () use ($poolOfTwo, $outOfMemory, $run): void {
                $p = $poolOfTwo("closure-fatal-pool-drop-local-oom-calls-$run");
                $outOfMemory();
            })();
            break;

        case 'pool_drop_two_oom':
            // clear() lets go of two pools, and the $destroy of the one it
            // reaches first runs out of memory.
            $map = Registry::map("closure-fatal-pool-drop-two-oom-$run", static fn (): Map => new Map());
            foreach (['a', 'b'] as $key) {
                $map->set($key, $poolOfTwo("closure-fatal-pool-drop-two-oom-calls-$run", null, $outOfMemory));
            }
            $map->clear();
            break;

        case 'pool_drop_factory_capture':
            // No slot to destroy: the fatal comes from the destructor of an
            // object the factory captured, which the pool's teardown releases
            // with the factory.
            $p = (static function () use ($fatalOnDestruct): Pool {
                $captured = $fatalOnDestruct();

                return new Pool(
                    factory: static function () use ($captured): \stdClass {
                        return new \stdClass();
                    },
                    destroy: null,
                    maxSize: 1,
                );
            })();
            unset($p);
            break;

        case 'pool_drop_map_use':
            // Raises nothing: uses the map pool_drop_map_clear cleared.
            $map = Registry::map("closure-fatal-pool-drop-map-clear-$run", static fn (): Map => new Map());
            $map->set('pool', 'v');
            echo 'MAP: ', $map->get('pool'), "\n";
            return;

        case 'for_each':
            // Holds nothing across the callback, so there is nothing to read back
            // afterwards; it is here for the fatal itself, which has to end the
            // request the same way from this callable as from the others.
            $map = new Map();
            $map->set('k', 1);
            $map->forEach($fatal);
            break;

        case 'none':
            // Raises nothing and completes: the test sends one of these after each
            // fatal, so the worker does not count the fatals as a run.
            echo "OK\n";
            return;

        default:
            echo "FAIL: unknown case\n";
            return;
    }
} catch (\Throwable $e) {
    echo 'CAUGHT: ', get_class($e), ': ', $e->getMessage(), "\n";
}

echo "NOT-REACHED\n";
