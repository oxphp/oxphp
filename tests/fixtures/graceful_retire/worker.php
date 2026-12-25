<?php

declare(strict_types=1);

// Worker entry for tests/worker_graceful_retire.sh. Each request names what it
// does in ?do=, and every answer ends with the start time of the worker that
// served it, which is how the script tells a replacement from the worker before.

static $shared = [];

// A bootstrap that takes a while, as a framework's does.
if (($bootMs = (int) getenv('GRACEFUL_BOOT_MS')) > 0) {
    usleep($bootMs * 1000);
}

// A destructor that ends in a fatal error.
if (!class_exists('GracefulRetireBroken', false)) {
    final class GracefulRetireBroken
    {
        public ?self $self = null;

        public function __destruct()
        {
            eval('abstract class GracefulRetireFatal { abstract public function f() {} }');
        }
    }
}

oxphp_worker(static function () use (&$shared): void {
    $worker = sprintf('%.6f', OxPHP\Server\Worker::current()->startTime());
    $ms = (int) ($_GET['ms'] ?? 0);

    switch ($_GET['do'] ?? '') {
        case 'park':
            oxphp_sleep($ms / 1000);
            $w = OxPHP\Server\Worker::current();
            echo 'park done, exit ', $w->exitReason() ?? 'none', ', scheduled ', $w->isExitScheduled() ? 'yes' : 'no', "\n";
            break;

        case 'park_until':
            // Parks in short steps until an exit is scheduled (key=exit) or the
            // worker state under key is set, then a little longer, so that the
            // serve loop has looked at the worker in between.
            $key = $_GET['key'] ?? 'exit';
            $w = OxPHP\Server\Worker::current();
            $until = hrtime(true) + $ms * 1_000_000;
            while (hrtime(true) < $until && !($key === 'exit' ? $w->isExitScheduled() : isset($shared[$key]))) {
                oxphp_sleep(0.02);
            }
            oxphp_sleep(0.05);
            echo 'park done, exit ', $w->exitReason() ?? 'none', ', scheduled ', $w->isExitScheduled() ? 'yes' : 'no', "\n";
            break;

        case 'park_report':
            // Parks for ms; a shutdown function logs what the worker reports
            // then, which for a request the recycle ends is after its loop left.
            register_shutdown_function(static function (): void {
                $w = OxPHP\Server\Worker::current();
                error_log('graceful-retire shutdown: scheduled ' . ($w->isExitScheduled() ? 'yes' : 'no')
                    . ', exit ' . ($w->exitReason() ?? 'none'));
            });
            oxphp_sleep($ms / 1000);
            echo "reported\n";
            break;

        case 'free_hold':
            // Waits for the worker state 'hold' grows past memory_limit, lets it
            // go, and parks on for ms.
            $until = hrtime(true) + 3_000_000_000;
            while (hrtime(true) < $until && !isset($shared['hold'])) {
                oxphp_sleep(0.02);
            }
            unset($shared['hold']);
            oxphp_sleep($ms / 1000);
            echo "freed\n";
            break;

        case 'spin':
            // Holds the thread without parking, so that what arrives meanwhile
            // is taken in the same turn as what comes after it.
            $until = hrtime(true) + $ms * 1_000_000;
            while (hrtime(true) < $until) {
            }
            echo "spun\n";
            break;

        case 'broken':
            // A fatal error inside a cycle collection, which PHP cannot
            // restart afterwards in the same thread.
            $broken = new GracefulRetireBroken();
            $broken->self = $broken;
            unset($broken);
            echo "broken\n";
            gc_collect_cycles();
            break;

        case 'exit':
            OxPHP\Server\Worker::current()->scheduleExit();
            echo "exit scheduled\n";
            break;

        case 'stream':
            header('Content-Type: text/event-stream');
            $until = hrtime(true) + $ms * 1_000_000;
            while (hrtime(true) < $until) {
                echo "data: tick\n\n";
                oxphp_stream_flush();
                oxphp_sleep(0.05);
            }
            echo "data: stream done\n\n";
            break;

        case 'stash':
            // Worker state that outlives the request, for WORKER_MAX_MEMORY_MIB;
            // then holds the thread for ms, as 'spin' does.
            $shared['stash'] = str_repeat('s', ((int) $_GET['mb']) << 20);
            $until = hrtime(true) + $ms * 1_000_000;
            while (hrtime(true) < $until) {
            }
            echo "stashed\n";
            break;

        case 'park_unstash':
            // Waits for the stash, and a little longer, so that the serve loop
            // has looked at the worker in between; lets it go, logs what the
            // worker reports, and parks for ms, past the end of the recycle's
            // grace.
            $until = hrtime(true) + 3_000_000_000;
            while (hrtime(true) < $until && !isset($shared['stash'])) {
                oxphp_sleep(0.02);
            }
            oxphp_sleep(0.05);
            unset($shared['stash']);
            error_log('graceful-retire unstashed, exit ' . (OxPHP\Server\Worker::current()->exitReason() ?? 'none'));
            oxphp_sleep($ms / 1000);
            echo "unstashed\n";
            break;

        case 'hold':
            // Worker state grown past memory_limit. PHP lets the allocation
            // that crosses the limit through and reports the error at the next
            // loop turn; an array that grows its own storage has the larger
            // copy stored by then, where a value built for a later opcode to
            // store is dropped with the error.
            $shared['hold'] = [];
            for ($i = 0;; $i++) {
                $shared['hold'][] = $i;
            }

        case 'closure_hold':
            // The same memory held only by a shutdown function of this request,
            // which parks before the request ends and lets it go.
            $held = [];
            register_shutdown_function(static function () use (&$held): void {
                usleep(600_000);
                $held = [];
            });
            for ($i = 0;; $i++) {
                $held[] = $i;
            }

        case 'oom_plain':
            // Runs out of memory with nothing kept past the request's own
            // frames, then sleeps in a shutdown function.
            register_shutdown_function(static function (): void {
                usleep(600_000);
            });
            $grown = [];
            for ($i = 0;; $i++) {
                $grown[] = $i;
            }

        case 'probe':
            // A few new chunks, grown in place: refused with the usual error
            // where more than memory_limit is still in use on the thread.
            $piece = str_repeat('p', 1 << 20);
            $grown = '';
            for ($i = 0; $i < 8; $i++) {
                $grown .= $piece;
            }
            echo 'probe ok ', strlen($grown), "\n";
            break;

        case 'async':
            echo async_holder_case(), "\n";
            break;

        case 'async_nested':
            echo async_nested_case(), "\n";
            break;

        case 'async_static':
            echo async_static_case(), "\n";
            break;

        default:
            echo "who\n";
    }
    echo "worker: $worker\n";
});

/**
 * A task in flight that waits on a task only the same thread can take, queued
 * after that thread has stopped taking tasks to be replaced.
 */
function async_nested_case(): string
{
    $outer = oxphp_async(static function (): string {
        oxphp_sleep(0.4);
        $inner = oxphp_async_await(oxphp_async(static function (): string {
            return 'inner done';
        }));
        return "outer done after $inner";
    });
    usleep(50_000);
    try {
        oxphp_async_await(oxphp_async(static function (): void {
            $GLOBALS['graceful_retire_hold'] = [];
            for ($i = 0;; $i++) {
                $GLOBALS['graceful_retire_hold'][] = $i;
            }
        }));
    } catch (Throwable $e) {
    }
    return 'outer: ' . oxphp_async_await($outer);
}

/**
 * One async thread: a task holds the thread past memory_limit while another
 * is still parked on it, and a third comes after. Each answers with a token
 * that is new on a new thread.
 */
function async_holder_case(): string
{
    // Closures sent to the pool carry no captured closures, so each task
    // reads the thread's token itself.
    $long = oxphp_async(static function (): string {
        oxphp_sleep(0.6);
        return 'long done on ' . ($GLOBALS['graceful_retire_thread'] ??= bin2hex(random_bytes(4)));
    });
    usleep(50_000);
    $before = oxphp_async_await(oxphp_async(static function (): string {
        return $GLOBALS['graceful_retire_thread'] ??= bin2hex(random_bytes(4));
    }));
    try {
        oxphp_async_await(oxphp_async(static function (): void {
            $GLOBALS['graceful_retire_hold'] = [];
            for ($i = 0;; $i++) {
                $GLOBALS['graceful_retire_hold'][] = $i;
            }
        }));
        $hold = 'hold returned';
    } catch (Throwable $e) {
        $hold = 'hold failed';
    }
    try {
        $probe = oxphp_async_await(oxphp_async(static function (): string {
            $piece = str_repeat('p', 1 << 20);
            $grown = '';
            for ($i = 0; $i < 8; $i++) {
                $grown .= $piece;
            }
            return 'probe ok on ' . ($GLOBALS['graceful_retire_thread'] ??= bin2hex(random_bytes(4)));
        }));
    } catch (Throwable $e) {
        $probe = 'probe failed: ' . $e->getMessage();
    }
    $longResult = oxphp_async_await($long);
    return "before: $before\nhold: $hold\nprobe: $probe\nlong: $longResult";
}

/**
 * A task that runs out of memory in its closure's own static variable, which
 * goes with the closure once the task has ended, and a probe after it: on the
 * same thread, with memory_limit back in force.
 */
function async_static_case(): string
{
    $before = oxphp_async_await(oxphp_async(static function (): string {
        return $GLOBALS['graceful_retire_thread'] ??= bin2hex(random_bytes(4));
    }));
    try {
        oxphp_async_await(oxphp_async(static function (): void {
            static $rows = [];
            for ($i = 0;; $i++) {
                $rows[] = $i;
            }
        }));
    } catch (Throwable $e) {
    }
    try {
        $after = oxphp_async_await(oxphp_async(static function (): string {
            $piece = str_repeat('p', 1 << 20);
            $grown = '';
            for ($i = 0; $i < 8; $i++) {
                $grown .= $piece;
            }
            return 'probe ok on ' . ($GLOBALS['graceful_retire_thread'] ??= bin2hex(random_bytes(4)));
        }));
    } catch (Throwable $e) {
        $after = 'probe failed: ' . $e->getMessage();
    }
    return "before: $before\nafter: $after";
}
