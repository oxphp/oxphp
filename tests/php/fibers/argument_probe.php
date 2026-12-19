<?php

declare(strict_types=1);

// The objects the argument fixtures pass before they fatal, held by the class
// across requests so that a test can count their references after the fatal.
// Declared conditionally: the worker keeps the class, and a second declaration
// of it would fail.

if (!class_exists('OxphpArgumentProbe', false)) {
    final class OxphpArgumentProbe
    {
        public static ?object $held = null;

        public static ?object $kept = null;

        /** What the default of a parameter made, where a test asks. */
        public static ?\WeakReference $made = null;

        public static function take(mixed $a): void
        {
        }

        public static function take2(mixed $k, mixed $a): void
        {
        }

        public static function takeRef2(mixed $k, mixed &$a): void
        {
        }

        public static function takeRefFirst(mixed &$a, mixed $b): void
        {
        }

        public static function takeRestRef(mixed &...$rest): void
        {
        }

        public static function take3(mixed $a = null, mixed $b = null, mixed $c = null): void
        {
        }

        public static function takeRest(mixed $k, mixed ...$rest): void
        {
        }

        #[\Deprecated]
        public static function takeOld(mixed $k): void
        {
        }

        public static function refcount(): int
        {
            ob_start();
            debug_zval_dump(self::$held);
            return (int) preg_replace('/^.*?refcount\((\d+)\).*$/s', '$1', (string) ob_get_clean());
        }

        public static function keptRefcount(): int
        {
            ob_start();
            debug_zval_dump(self::$kept);
            return (int) preg_replace('/^.*?refcount\((\d+)\).*$/s', '$1', (string) ob_get_clean());
        }
    }

    final class OxphpArgumentFatalDestructor
    {
        public function __destruct()
        {
            engine_fatal('OxphpArgumentWarningFatal');
        }
    }

    function oxphp_argument_fatal_generator(): \Generator
    {
        try {
            yield 1;
        } finally {
            engine_fatal('OxphpArgumentWarningFatal');
        }
    }

    // Holds nothing: PHP keeps a reference of its own to what it unpacks, which a
    // fatal leaves behind.
    final class OxphpArgumentFatalIterator implements Iterator
    {
        public function current(): object
        {
            return OxphpArgumentProbe::$kept;
        }

        public function key(): int
        {
            return 0;
        }

        public function next(): void
        {
            engine_fatal('OxphpArgumentWarningFatal');
        }

        public function rewind(): void
        {
        }

        public function valid(): bool
        {
            return true;
        }
    }

    // Functions, not static methods: the tracing JIT compiles a function call
    // itself, and leaves a static method call to the interpreter.
    function oxphp_argument_outer(mixed $a, mixed $b): void
    {
    }

    function oxphp_argument_inner(mixed $a, mixed $b, mixed $c): object
    {
        return OxphpArgumentProbe::$held;
    }

    #[\Deprecated]
    function oxphp_argument_old(mixed $k): void
    {
    }

    function oxphp_argument_value(mixed $value): mixed
    {
        return $value;
    }

    // Each generator fatals once resumed past its first yield.
    function oxphp_argument_generator(object $k): \Generator
    {
        yield 1;
        OxphpArgumentProbe::take2($k, $undefined);
    }

    function oxphp_argument_generator_loop(object $k): \Generator
    {
        foreach ([$k] as $v) {
            $v = null;
            yield 1;
            OxphpArgumentProbe::take($undefined);
        }
    }

    // The call it has begun is put away with the yield, and is still away while
    // the iterator it yields from is asked for its next value.
    function oxphp_argument_generator_delegating(object $k): \Generator
    {
        OxphpArgumentProbe::take2($k, yield from new OxphpArgumentIterator([1, 2]));
    }

    final class OxphpArgumentIterator extends ArrayIterator
    {
        public function next(): void
        {
            OxphpArgumentProbe::take($undefined);
        }
    }

    // Named, so that registering it again on a later request adds nothing.
    function oxphp_argument_autoload(string $class): void
    {
        if ($class === 'OxphpArgumentUnloaded') {
            engine_fatal('OxphpArgumentWarningFatal');
        }
    }
}
