<?php

declare(strict_types=1);

// Inner request for fibers/test_oom_gives_back_what_a_waiting_generator_held.
//
// Goes over its memory limit with a generator waiting at a yield in a loop over an
// object's list, in a call it had begun, and behind one that yields from it. With
// ?after=1 says which of those objects are still there.
//
// Declared conditionally for the reason fixture_closure_fatal.php gives.

if (!class_exists('OxphpOomGenerator', false)) {
    final class OxphpOomGenerator
    {
        /** @var array<string, \WeakReference> */
        public static array $made = [];

        private static function made(string $where): object
        {
            $object = new \stdClass();
            self::$made[$where] = \WeakReference::create($object);
            return $object;
        }

        private static function take(object $argument, mixed $value): void
        {
        }

        private static function walk(): \Generator
        {
            foreach ([self::made('subject'), 2] as $key => $value) {
                unset($value);
                self::take(self::made('argument'), yield $key);
            }
        }

        private static function delegating(): \Generator
        {
            $held = self::made('variable');
            yield from self::walk();
        }

        public static function run(): void
        {
            $generator = self::delegating();
            $generator->current();
            ini_set('memory_limit', (string) (memory_get_usage(true) + (4 << 20)));
            $text = str_repeat('x', 8 << 20);
            usleep(1);
        }
    }
}

header('Content-Type: text/plain');
if (isset($_GET['after'])) {
    $standing = array_filter(OxphpOomGenerator::$made, static fn (\WeakReference $r): bool => $r->get() !== null);
    echo 'MADE:', implode(',', array_keys(OxphpOomGenerator::$made)), "\n";
    echo 'STANDING:', implode(',', array_keys($standing)), "\n";
    return;
}

OxphpOomGenerator::$made = [];

// From PHP 8.5 the error keeps a backtrace, and through it the arguments of the calls.
ini_set('fatal_error_backtraces', '0');

OxphpOomGenerator::run();

echo "NOT-REACHED\n";
