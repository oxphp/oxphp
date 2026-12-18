<?php

declare(strict_types=1);

// A stream ended at a write its client is no longer there for, deep in frames
// that each hold, one right after the other, an object whose destructor leaves by
// ?how=throw, exit, fatal or quiet-fatal, which is a fatal with display_errors
// off, and an object to look for afterwards: in a
// generator's variables, the arguments of an internal call, the arguments of a
// call not made yet, the subjects of two loops, the arguments past the declared
// ones, variables made by extract(), a function's variables and the script's own.
// Some hold an object the test keeps ahead of them, and one a generator that
// waits inside a loop. The destructors leave from inside a Fiber of their own.
// See test_frame_release_goes_on_after_a_destructor_that_bails_out.php.

require_once __DIR__ . '/../engine_fatal.php';
require_once __DIR__ . '/write_cancel_probe.php';
require_once __DIR__ . '/release_probe.php';

if (!class_exists('OxphpReleaseLeaves', false)) {
    final class OxphpReleaseLeaves
    {
        public function __construct(private string $where)
        {
        }

        public function __destruct()
        {
            OxphpReleaseProbe::$left[] = $this->where;
            OxphpReleaseProbe::$found[] = (\Fiber::getCurrent() === null ? 'no fiber' : 'in the fiber')
                . (gc_status()['protected'] ? ', collector off' : ', collector on');
            (new \Fiber(static fn () => match (OxphpReleaseProbe::$how) {
                'exit' => exit(1),
                'fatal', 'quiet-fatal' => engine_fatal('OxphpReleaseFatal'),
                default => throw new \RuntimeException('thrown while the frames are released'),
            }))->start();
        }
    }

    function oxphp_release_waiting(): \Generator
    {
        foreach ([OxphpReleaseProbe::hold('waiting')] as $value) {
            // Leaves it to the loop alone.
            $value = null;
            yield 1;
        }
    }

    function oxphp_release_generator(): \Generator
    {
        $leaves = new OxphpReleaseLeaves('generator');
        $held = OxphpReleaseProbe::hold('generator');
        yield 1;
        OxphpWriteCancelProbe::$stage = 'parked';
        // Hooked: parks this request. The test takes the client away meanwhile.
        sleep(2);
        OxphpWriteCancelProbe::$stage = 'before-write';
        echo "nobody is left to read this\n";
        oxphp_stream_flush();
        OxphpWriteCancelProbe::$stage = 'after-write';
    }

    function oxphp_release_internal(): int
    {
        (new ReflectionFunction(static function (): void {
            foreach (oxphp_release_generator() as $step) {
            }
        }))->invoke(OxphpReleaseProbe::$shared, new OxphpReleaseLeaves('internal'), OxphpReleaseProbe::hold('internal'));
        return 1;
    }

    function oxphp_release_take(object $shared, object $leaves, object $held, int $last): void
    {
    }

    function oxphp_release_extra(int $declared): void
    {
        foreach ([new OxphpReleaseLeaves('loop')] as $leaves) {
            foreach ([OxphpReleaseProbe::hold('loop')] as $held) {
                // Leaves each to its loop alone.
                $leaves = $held = null;
                oxphp_release_take(
                    OxphpReleaseProbe::$shared,
                    new OxphpReleaseLeaves('argument'),
                    OxphpReleaseProbe::hold('argument'),
                    oxphp_release_internal()
                );
            }
        }
    }

    function oxphp_release_symbols(): void
    {
        extract(['leaves' => new OxphpReleaseLeaves('symbol'), 'held' => OxphpReleaseProbe::hold('symbol')]);
        oxphp_release_extra(1, new OxphpReleaseLeaves('extra'), OxphpReleaseProbe::hold('extra'));
    }

    function oxphp_release_locals(): void
    {
        $shared = OxphpReleaseProbe::$shared;
        $leaves = new OxphpReleaseLeaves('local');
        $held = OxphpReleaseProbe::hold('local');
        $waiting = oxphp_release_waiting();
        $waiting->current();
        oxphp_release_symbols();
    }
}

OxphpReleaseProbe::$how = (string) ($_GET['how'] ?? 'throw');
ini_set('display_errors', OxphpReleaseProbe::$how === 'quiet-fatal' ? '0' : '1');
// PHP 8.6 starts a Fiber at level 0 where the directive has no value.
ini_set('error_reporting', (string) E_ALL);

// Runs after the worker has dealt with the abandoned frames.
register_shutdown_function(static function (): void {
    OxphpReleaseProbe::$ended = true;
});

header('Content-Type: text/event-stream');
$oxphpReleaseLeaves = new OxphpReleaseLeaves('script');
$oxphpReleaseHeld = OxphpReleaseProbe::hold('script');
oxphp_release_locals();
