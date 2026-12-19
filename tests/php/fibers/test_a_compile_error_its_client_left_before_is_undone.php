<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/write_cancel_probe.php';

// PHP displays a compile error first and then empties the stacks of its compiler. A
// stream whose client has gone is ended by that display, or by a write of the error
// handler the compiler told of something, so the compiler is left in the loop it was in.
// Whatever the worker compiled next would have the `return` of
// its top level free the subject of that loop: a temporary of its own by then, which
// takes a reference off an object that other code still holds. And of what the compiler was
// building the worker frees only what is in no table yet, so it has to go by where the
// compiler was at that write, and not by where it was at one before.

if (!class_exists('OxphpCompiledNext', false)) {
    final class OxphpCompiledNext
    {
        public static object $held;
        public static ?object $left = null;

        /** @var list<object> the same one, so that a reference too few frees nothing */
        public static array $again = [];

        public static function same(object $object): object
        {
            return $object;
        }

        public static function references(): int
        {
            ob_start();
            debug_zval_dump(self::$held);
            return (int) preg_replace('/^.*?refcount\((\d+)\).*$/s', '$1', (string) ob_get_clean());
        }
    }
}

$t = new TestCase('a_compile_error_its_client_left_before_is_undone', 'fibers');

OxphpCompiledNext::$held = new stdClass();
OxphpCompiledNext::$again = array_fill(0, 4, OxphpCompiledNext::$held);

foreach (['display' => '', 'handler' => '?in=handler', 'class' => '?in=class'] as $by => $query) {
    $used = memory_get_usage();
    if (!write_cancel_stage($t, $by, $query, 'fixture_compile_error_client_left.php')) {
        continue;
    }
    $reported = write_cancel_wait(static fn (): bool => OxphpWriteCancelProbe::$report !== null, 6.0);
    $t->assertTrue("{$by}: the inner request reported from its shutdown function", $reported);
    $t->assertSame("{$by}: it was ended in the compile", OxphpWriteCancelProbe::$report['stage'] ?? null, 'before-write');
    $error = (string) (OxphpWriteCancelProbe::$report['last_error'] ?? '');
    if ($by === 'display') {
        $t->assertContains("{$by}: by the error", $error, "Cannot 'break' 2 levels");
    } else {
        $t->assertNotContains("{$by}: with no error of the compiler's", $error, "Cannot 'break' 2 levels");
    }

    if ($by === 'handler') {
        $t->assertLessThan("{$by}: what was being compiled is given back", memory_get_usage() - $used, 65536);
    }

    $before = OxphpCompiledNext::references();
    $same = eval('return OxphpCompiledNext::same(OxphpCompiledNext::$held);') === OxphpCompiledNext::$held;
    $t->assertTrue("{$by}: code compiled next runs", $same);
    $t->assertFalse("{$by}: and finds no class of the code before", class_exists('OxphpLeftIn', false));
    if ($by === 'class') {
        // Takes the memory of the class, were that given back.
        $taken = array_map(static fn (int $i): string => str_repeat('t', 8 * ($i % 100) + 1), range(1, 4000));
        $t->assertSame("{$by}: which an object made of it still has", OxphpCompiledNext::$left?->name(), 'OxphpLeftIn');
    }
    $t->assertSame("{$by}: and lets go of nothing it does not hold", OxphpCompiledNext::references(), $before);
}

$t->done();
