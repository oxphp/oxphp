<?php

declare(strict_types=1);

// Shared state for fibers/test_error_handler_outlives_a_fatal_in_a_callback_reached_through_call
// and the request it sends. Pulled in with require_once, so in worker mode it
// outlives a single request and both read and write the same one.

require_once __DIR__ . '/destruct_probe.php';

if (!class_exists('OxphpErrorHandlerMagic', false)) {
    /**
     * stream_open(), stream_opened() and compare() it has through __call() and
     * __callStatic() alone, hear() as a method: an error handler, called with
     * four arguments of which the first is the severity, a stream wrapper's
     * stream_open(), and a usort() comparator. The first comparison it answers
     * with false, so that usort() raises a deprecation and compares again; a path
     * with "fatal" in it, and that second comparison, fatal. For the path
     * "raises" it raises an error of its own, under which the handler fatals.
     * Every other path it fails to open.
     */
    final class OxphpErrorHandlerMagic
    {
        /** @var list<string> "<handler>:<message>" for every call of it as a handler. */
        public static array $heard = [];

        public static int $compared = 0;

        /** @var Closure|null What the handler sets in its place in call $nextAt of it. */
        public static ?Closure $next = null;

        public static int $nextAt = 2;

        /** @var resource|null Set by PHP on every wrapper instance. */
        public $context;

        public function __call(string $name, array $arguments): bool
        {
            return self::answer($name, $arguments);
        }

        public static function __callStatic(string $name, array $arguments): bool
        {
            return self::answer($name, $arguments);
        }

        public static function hear(mixed ...$arguments): bool
        {
            return self::answer('hear', $arguments);
        }

        private static function answer(string $name, array $arguments): bool
        {
            if (count($arguments) === 4 && is_int($arguments[0])) {
                if ($arguments[1] === 'raised in the callback') {
                    oxphp_destruct_probe_fatal();
                }
                self::$heard[] = "$name:{$arguments[1]}";
                if (self::$next !== null && count(self::$heard) === self::$nextAt) {
                    set_error_handler(self::$next);
                }

                return true;
            }
            if ($name !== 'compare') {
                if (str_contains((string) $arguments[0], 'fatal')) {
                    oxphp_destruct_probe_fatal();
                }
                if ($arguments[0] === 'raises') {
                    trigger_error('raised in the callback', E_USER_WARNING);
                }

                return false;
            }
            if (++self::$compared > 1) {
                oxphp_destruct_probe_fatal();
            }

            return false;
        }

        /**
         * Has array_map() call self::$name() with the four arguments $path, a
         * string where the handler has the message, 3 and 4. Named as "self", the
         * callable makes array_map() raise a deprecation first.
         */
        public static function impostor(string $name, string $path): void
        {
            array_map(['self', $name], [$path], ['no message'], [3], [4]);
        }

        /** How many references the handler has, as debug_zval_dump() counts them. */
        public static function references(mixed $handler): int
        {
            ob_start();
            debug_zval_dump($handler);
            preg_match('/refcount\((\d+)\)/', (string) ob_get_clean(), $m);

            return (int) ($m[1] ?? -1);
        }
    }

    /** Another class, whose methods are reached through __callStatic(). */
    final class OxphpErrorHandlerMagicOther
    {
        public static function __callStatic(string $name, array $arguments): bool
        {
            OxphpErrorHandlerMagic::$heard[] = "other-$name:" . ($arguments[1] ?? '');

            return true;
        }
    }
}
if (!in_array('oxehmagic', stream_get_wrappers(), true)) {
    stream_wrapper_register('oxehmagic', OxphpErrorHandlerMagic::class);
}
