<?php

// Inner request for fibers/test_fatal_in_a_conversion_to_string_gives_back_its_object.
// Not under strict_types, which would refuse the conversions of a parameter and a
// return value.
//
// A fatal in the __toString() of an object, called for the conversion ?form= names, or
// by the engine as a function it was given: tick, callback, handler, headers. Those take
// no reference for the call, and the object they are given stays with the worker. The
// handler hears of a property that same object does not have, and headers is another
// method of it, called as the object is output.
//
// Declared conditionally for the reason fixture_closure_fatal.php gives.

if (!class_exists('OxphpConverted', false)) {
    final class OxphpConverted
    {
        public static ?\WeakReference $made = null;
        public static ?self $kept = null;
        private static bool $fatal = true;

        public static function make(): self
        {
            $object = new self();
            self::$made = \WeakReference::create($object);
            return $object;
        }

        // As in fixture_fatal.php, and for its reasons.
        public function __toString(): string
        {
            if (self::$fatal) {
                oxphp_converted_declare();
                oxphp_converted_declare();
            }
            return 'text';
        }

        public function headers(): void
        {
            self::$fatal = true;
            $this->__toString();
        }

        /** The first output, and so what has headers() called. */
        public static function output(): void
        {
            self::$fatal = false;
            header_register_callback([self::$kept, 'headers']);
            while (ob_get_level() > 0) {
                ob_end_clean();
            }
            $object = self::$kept;
            echo $object;
        }

        /** How many references there are to the kept one. */
        public static function kept(): int
        {
            ob_start();
            debug_zval_dump(self::$kept);
            return (int) preg_replace('/^.*?refcount\((\d+)\).*$/s', '$1', (string) ob_get_clean());
        }
    }

    function oxphp_converted_declare(): void
    {
        class OxphpConvertedFatal
        {
        }
    }

    function oxphp_converted_parameter(string $text): void
    {
    }

    function oxphp_converted_default(string $text = 'none'): void
    {
    }

    function oxphp_converted_return(): string
    {
        return OxphpConverted::make();
    }

    function oxphp_converted_tick(): void
    {
        declare(ticks=1) {
            getmypid(); // a call, since PHP 8.6 runs no tick after an assignment
        }
    }

    function oxphp_converted_run(string $form): void
    {
        $text = 'text';
        switch ($form) {
            case 'variable':
                $object = OxphpConverted::make();
                $text = (string) $object;
                break;
            case 'temporary':
                $text = $text . OxphpConverted::make();
                break;
            case 'interpolated':
                $text = "{$text} " . OxphpConverted::make() . " {$text}";
                break;
            case 'comparison':
                $same = OxphpConverted::make() == $text;
                break;
            case 'echo':
                echo OxphpConverted::make();
                break;
            case 'parameter':
                oxphp_converted_parameter(OxphpConverted::make());
                break;
            case 'element':
                $list = ['text'];
                $list[0] .= OxphpConverted::make();
                break;
            case 'named':
                $name = 'object';
                $object = OxphpConverted::make();
                $$name .= $text;
                break;
            case 'default':
                oxphp_converted_default(OxphpConverted::make());
                break;
            case 'return':
                oxphp_converted_return();
                break;
            case 'tick':
                register_tick_function([OxphpConverted::$kept, '__toString']);
                oxphp_converted_tick();
                break;
            case 'handler':
                $object = OxphpConverted::$kept;
                set_error_handler([$object, '__toString']);
                $missing = $object->missing;
                break;
            case 'headers':
                OxphpConverted::output();
                break;
            case 'callback':
                $mapped = array_map([OxphpConverted::$kept, '__toString'], [1]);
                break;
        }
    }
}

OxphpConverted::$made = null;
OxphpConverted::$kept ??= new OxphpConverted();
$before = OxphpConverted::kept();

// From PHP 8.5 the error keeps a backtrace, and through it the arguments of the calls.
ini_set('fatal_error_backtraces', '0');

// After the worker has dealt with the abandoned frames.
register_shutdown_function(static function () use ($before): void {
    unregister_tick_function([OxphpConverted::$kept, '__toString']);
    restore_error_handler();
    echo 'ERROR:', error_get_last()['message'] ?? 'none', "\n";
    echo 'OBJECT:', OxphpConverted::$made?->get() === null ? 'gone' : 'standing', "\n";
    echo 'KEPT:', OxphpConverted::kept() - $before, "\n";
});

oxphp_converted_run($_GET['form'] ?? 'variable');

echo "NOT-REACHED\n";
