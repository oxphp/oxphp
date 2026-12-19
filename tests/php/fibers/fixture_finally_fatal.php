<?php

declare(strict_types=1);

// A fatal while a `finally` block holds back the value of a return or an exception.
// With ?how=limit the time limit is noticed as the block ends: the comparison of
// fixture_trampoline_time_limit.php takes seconds. With no ?how, the request ends
// normally.
// See test_fatal_in_a_finally_block_releases_what_it_put_off.php.

require_once __DIR__ . '/../engine_fatal.php';
require_once __DIR__ . '/fixture_trampoline_time_limit.php';

if (!class_exists('OxphpFinallyProbe', false)) {
    final class OxphpFinallyProbe
    {
        /** @var array<string, \WeakReference> */
        public static array $made = [];

        /** Gone over by a loop, or put off by a return. Made at run time to have a
         *  count, and held twice so that a reference too many given back does not
         *  free it. */
        public static array $subject = [];

        public static array $subjectToo = [];

        /** A piece of an interpolated string, made and held the same way. */
        public static string $piece = '';

        public static string $pieceToo = '';

        /** Each on its second element, a place PHP keeps in a table of the thread's.
         *  @var list<\ArrayIterator<int, int>> */
        public static array $iterators = [];

        /** The errors reported in the request's shutdown functions. */
        public static int $reporting = 0;

        /** What fatals as PHP lets go of it: an object, a generator or a Fiber. */
        public static string $last = '';

        public static function share(): void
        {
            self::$subject = [random_int(1, 9)];
            self::$subjectToo = self::$subject;
            self::$piece = bin2hex(random_bytes(8));
            self::$pieceToo = self::$piece;
            self::$iterators = [];
            for ($i = 0; $i < 4; $i++) {
                self::$iterators[$i] = new ArrayIterator([1, 2]);
                self::$iterators[$i]->next();
            }
        }

        /** @return list<int|null> */
        public static function places(): array
        {
            // Takes the first free place in the table, so one given up by mistake shows.
            $taken = new ArrayIterator([1, 2]);
            $taken->rewind();
            return array_map(static fn (\ArrayIterator $i): ?int => $i->current(), self::$iterators);
        }

        public static function refcount(string $of = 'subject'): int
        {
            ob_start();
            debug_zval_dump(self::$$of);
            return (int) preg_replace('/^.*?refcount\((\d+)\).*$/s', '$1', (string) ob_get_clean());
        }

        public static function made(string $which, object $object): object
        {
            self::$made[$which] = \WeakReference::create($object);
            return $object;
        }

        /** @return list<string> */
        public static function standing(): array
        {
            return array_keys(array_filter(self::$made, static fn (\WeakReference $r): bool => $r->get() !== null));
        }
    }

    final class OxphpFinallyFatalDestructor
    {
        public function take(mixed ...$args): void
        {
        }

        public function __destruct()
        {
            engine_fatal('OxphpFinallyFatal');
        }
    }

    // PHP runs the `finally` block of a generator, or of a Fiber, that waits inside
    // `try` as it lets go of it, with no __destruct() called.
    function oxphp_finally_started(): \Generator
    {
        try {
            yield 1;
        } finally {
            engine_fatal('OxphpFinallyFatal');
        }
    }

    function oxphp_finally_last(): object
    {
        switch (OxphpFinallyProbe::$last) {
            case 'generator':
                $generator = oxphp_finally_started();
                $generator->current();
                return $generator;
            case 'fiber':
                $fiber = new Fiber(static function (): void {
                    try {
                        Fiber::suspend();
                    } finally {
                        engine_fatal('OxphpFinallyFatal');
                    }
                });
                $fiber->start();
                return $fiber;
        }
        return new OxphpFinallyFatalDestructor();
    }

    function oxphp_finally_return(): object
    {
        try {
            return OxphpFinallyProbe::made('returned', new stdClass());
        } finally {
            engine_fatal('OxphpFinallyFatal');
        }
    }

    function oxphp_finally_throw(): void
    {
        try {
            throw OxphpFinallyProbe::made('thrown', new RuntimeException('put off'));
        } finally {
            engine_fatal('OxphpFinallyFatal');
        }
    }

    function oxphp_finally_nested(): object
    {
        try {
            return OxphpFinallyProbe::made('returned', new stdClass());
        } finally {
            try {
                throw OxphpFinallyProbe::made('thrown', new RuntimeException('put off'));
            } finally {
                engine_fatal('OxphpFinallyFatal');
            }
        }
    }

    /** @param array<mixed> $a @param array<mixed> $b */
    function oxphp_finally_limit(array $a, array $b): object
    {
        try {
            return OxphpFinallyProbe::made('returned', new stdClass());
        } finally {
            $same = $a == $b;
        }
    }

    function oxphp_finally_generator(): \Generator
    {
        try {
            yield 1;
            return OxphpFinallyProbe::made('returned', new stdClass());
        } finally {
            yield 2;
        }
    }

    // Destroyed at its yield, it runs the inner block with nothing put off there, and
    // the outer one still holds the value back.
    function oxphp_finally_destroyed(): \Generator
    {
        try {
            return OxphpFinallyProbe::made('returned', new stdClass());
        } finally {
            try {
                yield 1;
            } finally {
                engine_fatal('OxphpFinallyFatal');
            }
        }
    }

    // PHP 8.6 reports a return inside a `finally` block as deprecated as the code is
    // loaded, to an error handler too, `@` or not.
    set_error_handler(static fn (): bool => true);
    eval(<<<'PHP'
        // The fatal as a return inside the block gives up the value it held back.
        function oxphp_finally_discarded(): array
        {
            try {
                return [oxphp_finally_last(), str_repeat('x', 100)];
            } finally {
                return [];
            }
        }

        // The same, as an exception leaves every block: the engine lets go of the
        // array the inner one held back, then of the object, which fatals.
        function oxphp_finally_left(): mixed
        {
            try {
                return oxphp_finally_last();
            } finally {
                try {
                    return OxphpFinallyProbe::$subject;
                } finally {
                    try {
                        throw new RuntimeException('leaves them all');
                    } finally {
                        strlen((string) getmypid());
                    }
                }
            }
        }

        // Thrown in the last of them, with no block of its own to leave.
        function oxphp_finally_left_by_a_throw(): mixed
        {
            try {
                return oxphp_finally_last();
            } finally {
                try {
                    return OxphpFinallyProbe::$subject;
                } finally {
                    throw new RuntimeException('leaves them both');
                }
            }
        }

        // The return gives up what the inner block held back first, and fatals there.
        function oxphp_finally_discarded_first(): array
        {
            try {
                return [OxphpFinallyProbe::made('returned', new stdClass())];
            } finally {
                try {
                    return [oxphp_finally_last()];
                } finally {
                    return [];
                }
            }
        }

        // It has given that up, and fatals as it ends the loop it leaves.
        function oxphp_finally_discarded_in_a_loop(): array
        {
            foreach ([oxphp_finally_last()] as $value) {
                $value = null;
                try {
                    throw new RuntimeException('discarded');
                } finally {
                    return [OxphpFinallyProbe::made('returned', new stdClass())];
                }
            }
        }

        // And as that happens in a generator being destroyed.
        function oxphp_finally_destroyed_left(): \Generator
        {
            try {
                return oxphp_finally_last();
            } finally {
                try {
                    return OxphpFinallyProbe::$subject;
                } finally {
                    try {
                        yield 1;
                    } finally {
                        try {
                            throw new RuntimeException('leaves them all');
                        } finally {
                            strlen((string) getmypid());
                        }
                    }
                }
            }
        }
        PHP);
    restore_error_handler();

    /** @return array<mixed> */
    function oxphp_finally_args(mixed ...$args): array
    {
        return $args;
    }

    function oxphp_finally_two(mixed $shared, mixed $last): void
    {
    }

    function oxphp_finally_by_ref(mixed $shared, mixed &$last): void
    {
    }

    function oxphp_finally_three(mixed $shared, mixed $missing, mixed $last): void
    {
    }

    function oxphp_finally_closure(object $held): \Closure
    {
        return static fn (mixed ...$args): object => $held;
    }

    function oxphp_finally_closure_of_none(object $held): \Closure
    {
        return static fn (): object => $held;
    }

    function oxphp_finally_unpacked(): \Generator
    {
        yield OxphpFinallyProbe::$subject;
        yield oxphp_finally_last();
        throw new RuntimeException('stops the unpacking');
    }

    // Thrown with the arguments of a call passed: the engine lets go of the array, then
    // of what fatals: another argument, or what else the call holds. By the opcode
    // passing the last one, too.
    function oxphp_thrown_in_a_call(string $by): void
    {
        $args = 'oxphp_finally_args';
        $two = 'oxphp_finally_two';
        $byRef = 'oxphp_finally_by_ref';
        $three = 'oxphp_finally_three';
        $piece = static fn (): string => OxphpFinallyProbe::$piece;
        $throws = new OxphpFinallyThrowsAsString();
        match ($by) {
            'throw' => $args(OxphpFinallyProbe::$subject, oxphp_finally_last(), throw new RuntimeException('not called')),
            'array' => $args(OxphpFinallyProbe::$subject, [oxphp_finally_last()], throw new RuntimeException('not called')),
            'collected' => $args(OxphpFinallyProbe::$subject, last: oxphp_finally_last(), none: throw new RuntimeException('not called')),
            'object' => (new OxphpFinallyFatalDestructor())->take(OxphpFinallyProbe::$subject, throw new RuntimeException('not called')),
            'closure' => oxphp_finally_closure(oxphp_finally_last())(OxphpFinallyProbe::$subject, throw new RuntimeException('not called')),
            'unpack' => $args(...oxphp_finally_unpacked()),
            'named' => $two(OxphpFinallyProbe::$subject, oxphp_finally_last(), nope: 1),
            'reference' => $byRef(OxphpFinallyProbe::$subject, (static fn () => oxphp_finally_last())()),
            'named_alone' => oxphp_finally_closure_of_none(oxphp_finally_last())(nope: 1),
            'missing' => $three(OxphpFinallyProbe::$subject, last: oxphp_finally_last()),
            'user' => call_user_func($byRef, OxphpFinallyProbe::$subject, oxphp_finally_last()),
            'user_array' => call_user_func_array($two, [OxphpFinallyProbe::$subject, oxphp_finally_last(), 'nope' => 1]),
            'user_array_reference' => call_user_func_array($byRef, [OxphpFinallyProbe::$subject, 'last' => oxphp_finally_last()]),
            'rope' => $args(OxphpFinallyProbe::$subject, oxphp_finally_last(), "{$piece()} {$throws}"),
        };
    }

    final class OxphpFinallyThrowsAsString
    {
        public function __toString(): string
        {
            throw new RuntimeException('no string');
        }
    }

    // As the object goes, the loop the call is in is still whole.
    function oxphp_thrown_in_a_call_in_a_loop(): void
    {
        foreach ([1, OxphpFinallyProbe::made('looped', new stdClass())] as $value) {
            oxphp_thrown_in_a_call('throw');
        }
    }

    final class OxphpFinallyThrowsInConstructor
    {
        private array $shared;

        private object $last;

        // Not passed in: the trace of the exception holds the arguments.
        public function __construct()
        {
            $this->shared = OxphpFinallyProbe::$subject;
            $this->last = oxphp_finally_last();
            throw new RuntimeException('not constructed');
        }
    }

    // The engine gives up the piece of the string, then the object, and with that the
    // array and what fatals.
    function oxphp_thrown_in_a_constructor(): string
    {
        $piece = static fn (): string => OxphpFinallyProbe::$piece;
        $name = static fn (object $object): string => $object::class;
        return "{$piece()} {$name(new OxphpFinallyThrowsInConstructor())}";
    }

    // It gets to the operand before it gets to put back what `@` had changed.
    function oxphp_thrown_under_a_silence(): mixed
    {
        return [OxphpFinallyProbe::$subject, oxphp_finally_last()] + @oxphp_finally_args(throw new RuntimeException('silent'));
    }

    function oxphp_thrown_in_a_loop(): void
    {
        foreach (OxphpFinallyProbe::$subject as $outer) {
            foreach ([oxphp_finally_last()] as $inner) {
                $inner = null;
                throw new RuntimeException('leaves both');
            }
        }
    }

    // No call of the block's own stands above it as it fatals.
    function oxphp_finally_destroyed_directly(): \Generator
    {
        try {
            return OxphpFinallyProbe::made('returned', new stdClass());
        } finally {
            try {
                yield 1;
            } finally {
                eval('abstract class OxphpFinallyFatal { abstract public function f() {} }');
            }
        }
    }

    // The exception leaves both loops from the block: the engine lets go of what the
    // outer one goes over, then of what the inner one does, which fatals.
    function oxphp_finally_loops(): void
    {
        foreach (OxphpFinallyProbe::$subject as $outer) {
            foreach ([oxphp_finally_last()] as $inner) {
                $inner = null;
                try {
                    throw new RuntimeException('leaves both');
                } finally {
                    strlen((string) getmypid());
                }
            }
        }
    }
}

OxphpFinallyProbe::$made = [];
OxphpFinallyProbe::$last = (string) ($_GET['last'] ?? '');
register_shutdown_function(static function (): void {
    OxphpFinallyProbe::$reporting = error_reporting();
});
switch ($_GET['how'] ?? '') {
    case 'return':
        oxphp_finally_return();
        break;
    case 'throw':
        oxphp_finally_throw();
        break;
    case 'nested':
        oxphp_finally_nested();
        break;
    case 'generator':
        (static function (): void {
            $generator = oxphp_finally_generator();
            $generator->current();
            $generator->next();
            engine_fatal('OxphpFinallyFatal');
        })();
        break;
    case 'destroyed':
    case 'destroyed_directly':
    case 'destroyed_left':
        OxphpFinallyProbe::share();
        (static function (\Generator $generator): void {
            $generator->current();
            unset($generator);
        })("oxphp_finally_{$_GET['how']}"());
        break;
    case 'limit':
        $levels = oxphp_trampoline_levels();
        $a = oxphp_trampoline_tree($levels);
        $b = oxphp_trampoline_tree($levels);
        set_time_limit(1);
        oxphp_finally_limit($a, $b);
        echo "NOT-REACHED\n";
        break;
    case 'discarded':
    case 'discarded_first':
    case 'discarded_in_a_loop':
    case 'left':
    case 'left_by_a_throw':
    case 'loops':
        OxphpFinallyProbe::share();
        "oxphp_finally_{$_GET['how']}"();
        break;
    case 'thrown_in_a_constructor':
    case 'thrown_under_a_silence':
    case 'thrown_in_a_loop':
    case 'thrown_in_a_call_in_a_loop':
        OxphpFinallyProbe::share();
        "oxphp_{$_GET['how']}"();
        break;
    case 'thrown_in_a_call':
        OxphpFinallyProbe::share();
        // Where the warning about a value passed by reference comes, with the argument
        // stored or not, PHP stores it and throws after.
        set_error_handler(static fn () => throw new RuntimeException('by reference'));
        try {
            oxphp_thrown_in_a_call((string) $_GET['by']);
        } finally {
            restore_error_handler();
        }
        break;
}
