<?php

declare(strict_types=1);

// Shared state for fibers/test_error_handler_outlives_a_fatal_in_a_callback_reached_through_call
// and the request it sends. Pulled in with require_once, so in worker mode it
// outlives a single request and both read and write the same one.

require_once __DIR__ . '/destruct_probe.php';

if (!class_exists('OxphpErrorHandlerMagic', false)) {
    /**
     * Every method of it but impostor() is reached through __call() or
     * __callStatic(): as an error handler, called with four arguments of which
     * the first is the severity, as a stream wrapper's stream_open(), and as a
     * usort() comparator. The first comparison it answers with false, so that
     * usort() raises a deprecation and compares again; a path with "fatal" in
     * it, and that second comparison, fatal. Every other path it fails to open.
     */
    final class OxphpErrorHandlerMagic
    {
        /** @var list<string> "<handler>:<message>" for every call of it as a handler. */
        public static array $heard = [];

        public static int $compared = 0;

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

        private static function answer(string $name, array $arguments): bool
        {
            if (count($arguments) === 4 && is_int($arguments[0])) {
                self::$heard[] = "$name:{$arguments[1]}";

                return true;
            }
            if ($name === 'stream_open') {
                if (str_contains((string) $arguments[0], 'fatal')) {
                    oxphp_destruct_probe_fatal();
                }

                return false;
            }
            if (++self::$compared > 1) {
                oxphp_destruct_probe_fatal();
            }

            return false;
        }

        /**
         * Has array_map() call self::$name() with the four arguments "fatal", 2,
         * 3, 4, which reaches __callStatic() and fatals. Named as "self",
         * the callable makes array_map() raise a deprecation first.
         */
        public static function impostor(string $name): void
        {
            array_map(['self', $name], ['fatal'], [2], [3], [4]);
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
