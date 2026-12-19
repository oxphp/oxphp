<?php

declare(strict_types=1);

// A fatal raised while the frames it leaves behind hold values that are not
// variables: the subject of a foreach, the left operand of an expression whose
// right one is still being computed, the arguments already passed to a call that
// has not started, the part of a result an internal function had built, the
// pieces of an interpolated string. The engine gives those back as each finishes,
// so a fatal that stops them first leaves them to whoever releases the frames —
// on a worker, for as long as the worker lives.
//
// Measured by tests/scripts/verify_worker_does_not_grow.sh, one ?form= per
// shape, against ?form=bare: the same fatal with nothing in flight. Each form
// holds about a kilobyte, made at run time so that none is a literal the worker
// keeps anyway — all but rope_init, which fatals before it holds anything and is
// there for the release not to free a piece that was never written.

// Declared conditionally: the worker keeps this process across requests.
if (!function_exists('oxphp_tmp_fatal')) {
    // The fatal, raised with nothing being compiled, as in fixture_fatal.php.
    // Called twice so that it fatals on a worker no earlier request has
    // declared the class on.
    function oxphp_tmp_fatal(): void
    {
        class OxphpTmpProbeFatal
        {
        }
    }

    function oxphp_tmp_fatal_string(): string
    {
        oxphp_tmp_fatal();
        oxphp_tmp_fatal();
        return '';
    }

    function oxphp_tmp_blob(): string
    {
        return bin2hex(random_bytes(500));
    }

    /** @return list<int> */
    function oxphp_tmp_rows(): array
    {
        return range(1, 64 + random_int(0, 0));
    }

    function oxphp_tmp_foreach(): void
    {
        foreach (oxphp_tmp_rows() as $row) {
            oxphp_tmp_fatal_string();
        }
    }

    function oxphp_tmp_operand(): string
    {
        return oxphp_tmp_blob() . oxphp_tmp_fatal_string();
    }

    /** @return array<string, string> */
    function oxphp_tmp_icall(): array
    {
        // String keys: on 8.5 a packed input is filled into slots the array
        // does not count until the call returns, which nothing can release.
        $input = [];
        for ($i = 1; $i <= 9; $i++) {
            $input["k{$i}"] = $i;
        }
        return array_map(static function (int $i): string {
            if ($i === 9) {
                oxphp_tmp_fatal_string();
            }
            return str_repeat('m', 100 + random_int(0, 0));
        }, $input);
    }

    function oxphp_tmp_pending(OxphpTmpTaker $taker): void
    {
        $taker->take(oxphp_tmp_blob(), oxphp_tmp_fatal_string());
    }

    function oxphp_tmp_trampoline(OxphpTmpMagic $magic): void
    {
        $magic->{'m' . oxphp_tmp_blob()}(oxphp_tmp_blob(), oxphp_tmp_fatal_string());
    }

    // One object for every request, so that the rope forms measure the pieces of
    // the string and not the object whose conversion ends in the fatal.
    function oxphp_tmp_fatal_object(): OxphpTmpFatalString
    {
        static $object = null;
        return $object ??= new OxphpTmpFatalString();
    }

    // The fatal while a piece in the middle is added, while the first one is,
    // and while the last one is and the string is put together.
    function oxphp_tmp_rope(): string
    {
        $text = oxphp_tmp_blob();
        $fatal = oxphp_tmp_fatal_object();
        return "<{$text}|{$fatal}>";
    }

    // $joined first: the string it builds is laid out by the optimizer so that
    // its last piece, $text, stays in the slot the interpolation after it starts
    // in. A first piece the release frees without its ever being written is then
    // a reference $text did not give, and the worker frees $text twice.
    function oxphp_tmp_rope_init(): string
    {
        $text = oxphp_tmp_blob();
        $fatal = oxphp_tmp_fatal_object();
        $joined = "{$text}|{$text}";
        return "{$fatal}|{$joined}";
    }

    function oxphp_tmp_rope_end(): string
    {
        $text = oxphp_tmp_blob();
        $fatal = oxphp_tmp_fatal_object();
        return "{$text}|{$fatal}";
    }

    // The fatal in the error handler, which is told that the function is
    // deprecated once the call is ready and no longer the frame's.
    function oxphp_tmp_reported(): void
    {
        set_error_handler('oxphp_tmp_fatal_string');
        oxphp_tmp_old(oxphp_tmp_blob());
    }

    #[\Deprecated]
    function oxphp_tmp_old(string $text): void
    {
    }

    // A generator's frame is an allocation of its own.
    function oxphp_tmp_generator(): \Generator
    {
        $text = oxphp_tmp_blob();
        foreach (oxphp_tmp_rows() as $row) {
            yield $row;
            oxphp_tmp_fatal_string();
        }
    }

    function oxphp_tmp_delegated(int $levels): \Generator
    {
        $text = oxphp_tmp_blob();
        yield from $levels > 1 ? oxphp_tmp_delegated($levels - 1) : oxphp_tmp_generator();
    }

    // Not iterator_count() or another function of the engine's: that holds the
    // iterator, and through it the generator, where nothing can release it.
    function oxphp_tmp_walk(\Generator $generator): void
    {
        foreach ($generator as $value) {
        }
    }

    // The generator at its first yield, held in an object's array, and the fatal
    // outside it.
    function oxphp_tmp_waiting(\Generator $generator): void
    {
        $holder = new \stdClass();
        $holder->list = [$generator];
        $generator->current();
        oxphp_tmp_fatal_string();
    }

    // The object being converted to a string, an operand nothing else holds.
    function oxphp_tmp_converted(): string
    {
        return 'x' . new OxphpTmpFatalString(oxphp_tmp_blob());
    }

    // The frames of a Fiber, and a Fiber that waits while the fatal comes outside.
    function oxphp_tmp_in_fiber(\Closure $then): void
    {
        $text = oxphp_tmp_blob();
        $then();
    }

    function oxphp_tmp_fiber(\Closure $then): void
    {
        $fiber = new \Fiber('oxphp_tmp_in_fiber');
        $fiber->start($then);
        oxphp_tmp_fatal_string();
    }

    final class OxphpTmpTaker
    {
        public function take(string ...$args): void
        {
        }
    }

    final class OxphpTmpMagic
    {
        /** @param list<mixed> $args */
        public function __call(string $name, array $args): void
        {
        }
    }

    final class OxphpTmpFatalString
    {
        public function __construct(private string $text = '')
        {
        }

        public function __toString(): string
        {
            return oxphp_tmp_fatal_string();
        }
    }
}

header('Content-Type: text/plain');

// Dispatched on a variable: a switch or a match on the expression itself would
// hold its value in a temporary while a case runs, a second value in flight in
// every form below.
$form = $_GET['form'] ?? '';
if ($form === 'bare') {
    oxphp_tmp_fatal_string();
} elseif ($form === 'foreach') {
    oxphp_tmp_foreach();
} elseif ($form === 'top') {
    // The same as foreach, but in the included file's own code rather than in
    // a function it calls.
    foreach (oxphp_tmp_rows() as $row) {
        oxphp_tmp_fatal_string();
    }
} elseif ($form === 'operand') {
    oxphp_tmp_operand();
} elseif ($form === 'icall') {
    oxphp_tmp_icall();
} elseif ($form === 'pending') {
    oxphp_tmp_pending(new OxphpTmpTaker());
} elseif ($form === 'trampoline') {
    oxphp_tmp_trampoline(new OxphpTmpMagic());
} elseif ($form === 'reported') {
    oxphp_tmp_reported();
} elseif ($form === 'generator') {
    oxphp_tmp_walk(oxphp_tmp_generator());
} elseif ($form === 'waiting') {
    oxphp_tmp_waiting(oxphp_tmp_generator());
} elseif ($form === 'waiting_delegated') {
    oxphp_tmp_waiting(oxphp_tmp_delegated(2));
} elseif ($form === 'delegated') {
    oxphp_tmp_walk(oxphp_tmp_delegated(2));
} elseif ($form === 'rope') {
    oxphp_tmp_rope();
} elseif ($form === 'rope_init') {
    oxphp_tmp_rope_init();
} elseif ($form === 'rope_end') {
    oxphp_tmp_rope_end();
} elseif ($form === 'converted') {
    oxphp_tmp_converted();
} elseif ($form === 'fiber') {
    oxphp_tmp_fiber(oxphp_tmp_fatal_string(...));
} elseif ($form === 'fiber_delegated') {
    oxphp_tmp_fiber(static fn () => oxphp_tmp_walk(oxphp_tmp_delegated(2)));
} elseif ($form === 'fiber_waiting') {
    oxphp_tmp_fiber(\Fiber::suspend(...));
}

echo "NOT-REACHED\n";
