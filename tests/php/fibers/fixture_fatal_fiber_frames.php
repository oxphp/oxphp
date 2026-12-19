<?php

declare(strict_types=1);

// Inner request for fibers/test_fatal_gives_back_what_a_fiber_held.
//
// A fatal with a Fiber's frames on the way out of it, each holding an object nothing
// else does. ?form=: raised in the Fiber (fiber), in one that Fiber started (nested),
// in a generator it walks (generator), in one that generator yields from (delegated),
// in a script it includes (included) or PHP runs for it (autoloaded), as the second
// argument of a call is made (pending), or outside, with the Fiber waiting at a suspend:
// waiting, included_waiting, autoloaded_waiting, pending_waiting, or held by nothing but
// a variable of its own (cycle). With displayed, what displays the error starts such
// Fibers, which hold the last reference to their code too: PHP marks every object there
// is then as destructed, so no destructor ends these before the collector frees them.
// With displayed_generator it starts one that waits in a generator, with a call begun.
// collected brings the collector on in the middle of a function, and goes on from there.
// With let_go the Fiber waits in a generator whose begun call fills more than a page of the
// VM stack, and is let go of by PHP code that goes on: the stream_close() of a stream
// the request had in a variable.
//
// Declared conditionally for the reason fixture_closure_fatal.php gives.

if (!class_exists('OxphpFiberFrames', false)) {
    final class OxphpFiberFrames
    {
        /** @var array<string, \WeakReference> */
        public static array $made = [];

        public static ?\Fiber $left = null;

        /** How the code that let go of it went on. */
        public static string $went = '';

        /** What an autoloaded script does. */
        public static ?\Closure $then = null;

        public static function made(string $where): object
        {
            $object = new \stdClass();
            self::$made[$where] = \WeakReference::create($object);
            return $object;
        }

        // As in fixture_fatal.php, and for its reasons.
        public static function fatal(): void
        {
            oxphp_fiber_frames_declare();
            oxphp_fiber_frames_declare();
        }

        public static function function(?\Closure $then = null): void
        {
            $held = self::made('function');
            $then === null ? self::fatal() : $then();
        }

        public static function generator(): \Generator
        {
            $held = self::made('generator');
            foreach ([self::made('subject'), 2] as $value) {
                yield $value;
                self::fatal();
            }
        }

        public static function delegating(): \Generator
        {
            $held = self::made('delegating');
            yield from self::generator();
        }

        public static function walk(\Generator $generator): void
        {
            $held = self::made('function');
            foreach ($generator as $value) {
                unset($value);
            }
        }

        public static function including(\Closure $then): void
        {
            $held = self::made('function');
            include __DIR__ . '/fixture_fatal_fiber_frames_included.inc';
        }

        /** A worker runs a file this finds only once, so there is one for each form. */
        public static function autoloading(string $class, \Closure $then): void
        {
            $held = self::made('function');
            self::$then = $then;
            set_include_path(__DIR__);
            spl_autoload($class);
        }

        private static function take(object $argument, mixed $second): void
        {
        }

        public static function pending(\Closure $then): void
        {
            $held = self::made('function');
            self::take(self::made('argument'), $then());
        }

        public static function cycle(): \Fiber
        {
            $fiber = new \Fiber(static function () use (&$fiber): void {
                $held = self::made('function');
                $text = str_repeat('held', 256);
                \Fiber::suspend();
            });
            return $fiber;
        }

        /**
         * Code of 2 MiB, which is unmapped the moment it is freed, and is what tells the
         * arguments of a begun call. The collector finds it before the Fiber, or after.
         */
        public static function cycleOfCode(bool $codeFirst): \Fiber
        {
            $fiber = null;
            $run = eval('return static function () use (&$fiber): void { $held = \OxphpFiberFrames::made("function"); array_merge([$held], \Fiber::suspend());'
                . str_repeat('$a = 1;', 70000) . '};');
            $fiber = new \Fiber($run);
            $again = $codeFirst ? $run : $fiber;
            unset($again); // a possible root from here on
            return $fiber;
        }

        /** What the generator's call was begun on goes with the Fiber. */
        public static function cycleOfGenerator(): \Fiber
        {
            $fiber = new \Fiber(static function () use (&$fiber): void {
                $generator = (static function (): \Generator {
                    $held = self::made('function');
                    yield array_merge([$held], \Fiber::suspend()); // not a function PHP calls without a frame
                })();
                $generator->current();
            });
            return $fiber;
        }

        public static function collected(): void
        {
            $runs = gc_status()['runs'];
            while (gc_status()['runs'] === $runs) {
                $cycle = new \stdClass();
                $cycle->self = $cycle;
            }
            echo 'COLLECTED:', strlen(self::nested(20)), "\n";
        }

        /** PHP puts the calls a generator had begun back only once what it yields from has gone on. */
        public static function begun(): \Fiber
        {
            return new \Fiber(static function (): void {
                $from = new class ([1, 2]) extends \ArrayIterator {
                    public function next(): void
                    {
                        \Fiber::suspend();
                    }
                };
                $generator = eval('return (static function ($from): \Generator { $held = \OxphpFiberFrames::made("function"); array_merge([$held], '
                    . str_repeat('[], ', 1200) . 'yield from $from); })($from);');
                $generator->current();
                $generator->next();
            });
        }

        public static function letGo(): void
        {
            self::$left = null;
        }

        public static function goOn(): void
        {
            self::$went = (string) strlen(self::nested(300));
        }

        /** Strings of the size of a page of the VM stack, with calls in between. */
        private static function nested(int $depth): string
        {
            $text = str_repeat('x', 16000);
            return $depth === 0 ? $text : substr(self::nested($depth - 1) . $text, 0, 16000);
        }

        public static function displayed(bool $generator): void
        {
            ini_set('display_errors', '1');
            $started = false;
            ob_start(static function (string $output) use (&$started, $generator): string {
                if (!$started && $generator) {
                    $started = true;
                    self::cycleOfGenerator()->start();
                } elseif (!$started) {
                    $started = true;
                    foreach ([true, false, true, false] as $codeFirst) {
                        self::cycleOfCode($codeFirst)->start();
                    }
                }
                return $output;
            }, 1);
        }

        public static function run(string $form): void
        {
            if ($form === 'collected') {
                self::collected();
                return;
            }
            $held = self::made('request');
            if ($form === 'let_go') {
                self::$left = self::begun();
                self::$left->start();
                if (!in_array('oxphpletgo', stream_get_wrappers(), true)) {
                    stream_wrapper_register('oxphpletgo', OxphpFiberLettingGo::class);
                }
                $stream = fopen('oxphpletgo://one', 'r');
                self::fatal();
            }
            if ($form === 'cycle') {
                self::cycle()->start();
                self::fatal();
            }
            if ($form === 'displayed' || $form === 'displayed_generator') {
                self::displayed($form === 'displayed_generator');
                self::fatal();
            }
            $fiber = new \Fiber(match ($form) {
                'nested' => static fn () => self::function(static fn () => (new \Fiber(self::function(...)))->start()),
                'generator' => static fn () => self::walk(self::generator()),
                'delegated' => static fn () => self::walk(self::delegating()),
                'included' => static fn () => self::including(self::fatal(...)),
                'included_waiting' => static fn () => self::including(\Fiber::suspend(...)),
                'autoloaded' => static fn () => self::autoloading('OxphpFiberScriptFatal', self::fatal(...)),
                'autoloaded_waiting' => static fn () => self::autoloading('OxphpFiberScriptWaiting', \Fiber::suspend(...)),
                'pending' => static fn () => self::pending(self::fatal(...)),
                'pending_waiting' => static fn () => self::pending(\Fiber::suspend(...)),
                'waiting' => static fn () => self::function(\Fiber::suspend(...)),
                default => self::function(...),
            });
            $fiber->start();
            self::fatal();
        }
    }

    final class OxphpFiberLettingGo
    {
        public mixed $context = null;

        public function stream_open(string $path, string $mode, int $options, ?string &$opened): bool
        {
            return true;
        }

        public function stream_close(): void
        {
            OxphpFiberFrames::letGo();
            OxphpFiberFrames::goOn(); // on the page the call before it was on
        }
    }

    function oxphp_fiber_frames_declare(): void
    {
        class OxphpFiberFramesFatal
        {
        }
    }
}

OxphpFiberFrames::$made = [];
OxphpFiberFrames::$went = '';
OxphpFiberFrames::$then = null;

// From PHP 8.5 the error keeps a backtrace, and through it the arguments of the calls.
ini_set('fatal_error_backtraces', '0');

// After the worker has dealt with the abandoned frames.
register_shutdown_function(static function (): void {
    $standing = array_filter(OxphpFiberFrames::$made, static fn (\WeakReference $r): bool => $r->get() !== null);
    echo 'ERROR:', error_get_last()['message'] ?? 'none', "\n";
    echo 'MADE:', implode(',', array_keys(OxphpFiberFrames::$made)), "\n";
    echo 'STANDING:', implode(',', array_keys($standing)), "\n";
    echo 'WENT-ON:', OxphpFiberFrames::$went, "\n";
});

OxphpFiberFrames::run($_GET['form'] ?? 'fiber');

echo "NOT-REACHED\n";
