<?php

declare(strict_types=1);

// A fatal in a generator that another yields from, which a third yields from in
// its turn. With ?keep=1 the outermost outlives the request. With ?waiting=alone the
// fatal comes while a generator waits at a yield inside a loop, with ?waiting=from
// while another yields from it, with ?waiting=shared while another yields from one
// that runs in a suspended Fiber, with ?waiting=array or iterator while one yields
// from that. With ?closing= a stream the request held is closed after the fatal, and
// cycle has it collect generators waiting in reference cycles, deep let go of some
// that wait in the arguments of a call, far down a recursion, and resume ask the
// outermost of the three for another value. So do ending, after a fatal as the
// innermost ends, and throwing, after one as an exception is thrown into a generator.
// With none, the request ends normally.
// See test_fatal_in_a_delegated_generator_releases_the_chain.php.

require_once __DIR__ . '/../engine_fatal.php';

if (!class_exists('OxphpDelegationProbe', false)) {
    final class OxphpDelegationProbe
    {
        /** @var array<string, \WeakReference> */
        public static array $made = [];

        public static ?\Generator $kept = null;

        public static bool $finallyRan = false;

        public static function made(string $which, object $object): object
        {
            self::$made[$which] = \WeakReference::create($object);
            return $object;
        }

        public static function next(): string
        {
            try {
                self::$kept->next();
                return 'resumed';
            } catch (\Throwable $e) {
                return $e::class;
            }
        }

        /** @return list<string> */
        public static function standing(): array
        {
            return array_keys(array_filter(self::$made, static fn (\WeakReference $r): bool => $r->get() !== null));
        }
    }

    function oxphp_delegation_inner(): \Generator
    {
        $held = OxphpDelegationProbe::made('inner variable', new stdClass());
        yield 1;
        engine_fatal('OxphpDelegationFatal');
    }

    function oxphp_delegation_middle(): \Generator
    {
        $held = OxphpDelegationProbe::made('middle variable', new stdClass());
        yield from OxphpDelegationProbe::made('inner', oxphp_delegation_inner());
    }

    function oxphp_delegation_waiting(): \Generator
    {
        try {
            foreach ([OxphpDelegationProbe::made('loop subject', new stdClass())] as $value) {
                // Leaves it to the loop alone.
                $value = null;
                yield 1;
            }
        } finally {
            OxphpDelegationProbe::$finallyRan = true;
        }
    }

    function oxphp_delegation_over_waiting(): \Generator
    {
        yield from OxphpDelegationProbe::made('waiting', oxphp_delegation_waiting());
    }

    function oxphp_delegation_shared(): \Generator
    {
        yield 1;
        \Fiber::suspend();
    }

    function oxphp_delegation_over(\Generator $shared): \Generator
    {
        yield from $shared;
    }

    // PHP closes a stream after a fatal too, where it runs no destructor.
    final class OxphpDelegationStream
    {
        public static ?\Closure $closing = null;

        public static mixed $closed = null;

        /** @var resource|null */
        public $context;

        public function stream_open(string $path, string $mode, int $options, ?string &$opened): bool
        {
            return true;
        }

        public function stream_close(): void
        {
            self::$closed = (self::$closing)();
        }
    }

    stream_wrapper_register('oxphpclosing', OxphpDelegationStream::class);

    /** @return resource */
    function oxphp_delegation_stream(\Closure $closing): mixed
    {
        OxphpDelegationStream::$closing = $closing;
        OxphpDelegationStream::$closed = null;
        return fopen('oxphpclosing://', 'r');
    }

    function oxphp_delegation_from_array(): \Generator
    {
        yield from [1, OxphpDelegationProbe::made('delegated', new stdClass())];
    }

    function oxphp_delegation_from_iterator(): \Generator
    {
        yield from OxphpDelegationProbe::made('delegated', new ArrayIterator([1, 2]));
    }

    // Takes more of the stack than a page has left at some level of the recursion.
    function oxphp_delegation_wide(mixed ...$values): int
    {
        return count($values);
    }

    function oxphp_delegation_in_a_call(): \Generator
    {
        oxphp_delegation_wide(
            1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20,
            21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40,
            yield 1
        );
    }

    function oxphp_delegation_let_go(): void
    {
        foreach (oxphp_delegation_in_a_call() as $value) {
            return;
        }
    }

    function oxphp_delegation_deep(int $levels): int
    {
        oxphp_delegation_let_go();
        return $levels === 0 ? 0 : 1 + oxphp_delegation_deep($levels - 1);
    }

    function oxphp_delegation_resumed(): \Generator
    {
        $stream = oxphp_delegation_stream(OxphpDelegationProbe::next(...));
        yield 1;
        engine_fatal('OxphpDelegationFatal');
    }

    // Fatals in a function that holds the stream, so that this is closed before the
    // frames under that function are released.
    final class OxphpDelegationDestructor
    {
        public function __destruct()
        {
            (static function (): void {
                $stream = oxphp_delegation_stream(OxphpDelegationProbe::next(...));
                engine_fatal('OxphpDelegationFatal');
            })();
        }
    }

    function oxphp_delegation_ending(): \Generator
    {
        $ends = new OxphpDelegationDestructor();
        yield 1;
    }

    final class OxphpDelegationIterator extends ArrayIterator
    {
        public ?OxphpDelegationDestructor $ends = null;
    }

    function oxphp_delegation_from_ending_iterator(): \Generator
    {
        $held = OxphpDelegationProbe::made('generator', new stdClass());
        $iterator = new OxphpDelegationIterator([1, 2]);
        $iterator->ends = new OxphpDelegationDestructor();
        yield from (static function (OxphpDelegationIterator &$iterator): OxphpDelegationIterator {
            $from = $iterator;
            $iterator = null;
            return $from;
        })($iterator);
    }

    function oxphp_delegation_from(\Generator $from): \Generator
    {
        $held = OxphpDelegationProbe::made('link ' . count(OxphpDelegationProbe::$made), new stdClass());
        yield from $from;
    }

    function oxphp_delegation_in_a_cycle(object $cycle, ?\Generator $from): \Generator
    {
        if ($from === null) {
            yield 1;
        } else {
            yield from $from;
        }
    }

    function oxphp_delegation_outer(): \Generator
    {
        $held = OxphpDelegationProbe::made('outer variable', new stdClass());
        yield from OxphpDelegationProbe::made('middle', oxphp_delegation_middle());
    }
}

if (($_GET['waiting'] ?? null) === 'shared') {
    (static function (): void {
        $shared = oxphp_delegation_shared();
        $one = oxphp_delegation_over($shared);
        $other = oxphp_delegation_over($shared);
        $one->current();
        $other->current();
        $fiber = new \Fiber(static fn () => $one->next());
        $fiber->start();
        engine_fatal('OxphpDelegationFatal');
    })();
} elseif (($_GET['closing'] ?? null) === 'cycle') {
    (static function (): void {
        for ($i = 0; $i < 10; $i++) {
            $cycle = new stdClass();
            $inner = oxphp_delegation_in_a_cycle($cycle, null);
            $one = oxphp_delegation_in_a_cycle($cycle, $inner);
            $other = oxphp_delegation_in_a_cycle($cycle, $inner);
            $one->current();
            $other->current();
            $cycle->generators = [$inner, $one, $other];
        }
        $stream = oxphp_delegation_stream(gc_collect_cycles(...));
        unset($cycle, $inner, $one, $other);
        engine_fatal('OxphpDelegationFatal');
    })();
} elseif (($_GET['closing'] ?? null) === 'deep') {
    (static function (): void {
        $stream = oxphp_delegation_stream(static fn (): int => oxphp_delegation_deep(1000));
        engine_fatal('OxphpDelegationFatal');
    })();
} elseif (($_GET['closing'] ?? null) === 'ending') {
    OxphpDelegationProbe::$made = [];
    (static function (): void {
        $held = OxphpDelegationProbe::made('below', new stdClass());
        OxphpDelegationProbe::$kept = oxphp_delegation_from(oxphp_delegation_from(oxphp_delegation_ending()));
        foreach (OxphpDelegationProbe::$kept as $value) {
        }
    })();
} elseif (($_GET['closing'] ?? null) === 'throwing') {
    OxphpDelegationProbe::$made = [];
    (static function (): void {
        $held = OxphpDelegationProbe::made('below', new stdClass());
        OxphpDelegationProbe::$kept = oxphp_delegation_from_ending_iterator();
        OxphpDelegationProbe::$kept->current();
        OxphpDelegationProbe::$kept->throw(new RuntimeException('into the generator'));
    })();
} elseif (($_GET['closing'] ?? null) === 'resume') {
    OxphpDelegationProbe::$made = [];
    (static function (): void {
        $held = OxphpDelegationProbe::made('below', new stdClass());
        OxphpDelegationProbe::$kept = oxphp_delegation_from(oxphp_delegation_from(oxphp_delegation_resumed()));
        foreach (OxphpDelegationProbe::$kept as $value) {
        }
    })();
} elseif (isset($_GET['waiting'])) {
    OxphpDelegationProbe::$made = [];
    OxphpDelegationProbe::$finallyRan = false;
    (static function (string $on): void {
        $waiting = match ($on) {
            'from' => oxphp_delegation_over_waiting(),
            'array' => oxphp_delegation_from_array(),
            'iterator' => oxphp_delegation_from_iterator(),
            default => oxphp_delegation_waiting(),
        };
        $waiting->current();
        engine_fatal('OxphpDelegationFatal');
    })($_GET['waiting']);
} elseif (isset($_GET['keep'])) {
    OxphpDelegationProbe::$made = [];
    (static function (bool $keep): void {
        $outer = OxphpDelegationProbe::made('outer', oxphp_delegation_outer());
        OxphpDelegationProbe::$kept = $keep ? $outer : null;
        foreach ($outer as $value) {
        }
    })($_GET['keep'] === '1');
    echo "NOT-REACHED\n";
}
