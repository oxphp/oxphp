<?php

declare(strict_types=1);

// A time limit that runs out while the arguments of a call are computed, and is
// noticed as the call is entered: comparing two deeply nested arrays takes seconds
// and looks for no time limit meanwhile. The method called is not there, so the call
// goes through __call() (?via=object) or __callStatic() (?via=class), and the
// frame entered is the one the engine makes to turn it into that.
// See test_time_limit_on_entry_to_a_magic_call_releases_it.php.

if (!class_exists('OxphpTrampolineProbe', false)) {
    final class OxphpTrampolineProbe
    {
        /** The method's name, made at run time and kept to count its references. */
        public static string $name = '';

        public static ?\WeakReference $argument = null;

        public static bool $called = false;

        /** @param list<mixed> $args */
        public function __call(string $name, array $args): void
        {
            self::$called = true;
        }

        /** @param list<mixed> $args */
        public static function __callStatic(string $name, array $args): void
        {
            self::$called = true;
        }

        public static function nameRefcount(): int
        {
            ob_start();
            debug_zval_dump(self::$name);
            return (int) preg_replace('/^.*refcount\((\d+)\).*$/s', '$1', (string) ob_get_clean());
        }
    }

    // Each level doubles the time it takes to compare two of them.
    /** @return array<mixed> */
    function oxphp_trampoline_tree(int $levels): array
    {
        $tree = [1];
        for ($i = 0; $i < $levels; $i++) {
            $tree = [$tree, $tree];
        }
        return $tree;
    }

    // Enough levels for one comparison to take from two seconds to four here.
    function oxphp_trampoline_levels(): int
    {
        $a = oxphp_trampoline_tree(18);
        $b = oxphp_trampoline_tree(18);
        $took = PHP_INT_MAX;
        // The shortest of them: one the system interrupted would give too few levels.
        for ($i = 0; $i < 8; $i++) {
            $from = hrtime(true);
            $same = $a == $b;
            $took = min($took, hrtime(true) - $from);
        }
        return 18 + (int) ceil(log(2_000_000_000 / $took, 2));
    }
}

if (isset($_GET['via'])) {
    OxphpTrampolineProbe::$called = false;
    OxphpTrampolineProbe::$name = 'm' . bin2hex(random_bytes(8));
    $name = OxphpTrampolineProbe::$name;
    $held = new stdClass();
    OxphpTrampolineProbe::$argument = \WeakReference::create($held);
    $levels = oxphp_trampoline_levels();
    $a = oxphp_trampoline_tree($levels);
    $b = oxphp_trampoline_tree($levels);
    $on = new OxphpTrampolineProbe();
    set_time_limit(1);
    if ($_GET['via'] === 'class') {
        OxphpTrampolineProbe::$name($held, $a == $b);
    } else {
        $on->$name($held, $a == $b);
    }
    echo "NOT-REACHED\n";
}
