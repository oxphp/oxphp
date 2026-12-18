<?php

declare(strict_types=1);

// A fatal in a method PHP calls itself, of an object the worker keeps: as a callback
// of array_map() (?via=callback), through __call() (?via=magic), as a closure bound to
// the object (?via=closure), as a shutdown function (?via=shutdown) or as the error
// handler, for a call reported as deprecated (?via=handler), and in the default of a
// parameter such a call skips (?via=default). ?via=internal has an internal method
// called that way, which calls what fatals. With no ?via, the request ends normally.
// See test_fatal_in_a_called_method_leaves_its_object_alone.php.

require_once __DIR__ . '/../engine_fatal.php';

if (!class_exists('OxphpCalledMethod', false)) {
    final class OxphpCalledMethodDefault
    {
        public function __construct()
        {
            engine_fatal('OxphpCalledMethodFatal');
        }
    }

    final class OxphpCalledMethod
    {
        public static ?self $kept = null;

        public static ?\ReflectionFunction $internal = null;

        public function fatal(mixed $value = null): void
        {
            engine_fatal('OxphpCalledMethodFatal');
        }

        /** @param list<mixed> $args */
        public function __call(string $name, array $args): void
        {
            engine_fatal('OxphpCalledMethodFatal');
        }

        public function bound(): \Closure
        {
            return function (): void {
                engine_fatal('OxphpCalledMethodFatal');
            };
        }

        public function skips(object $skipped = new OxphpCalledMethodDefault(), ?int $passed = null): void
        {
        }

        #[\Deprecated]
        public static function old(): void
        {
        }

        public static function refcount(?object $object): int
        {
            ob_start();
            debug_zval_dump($object);
            return (int) preg_replace('/^.*?refcount\((\d+)\).*$/s', '$1', (string) ob_get_clean());
        }
    }
}

OxphpCalledMethod::$kept ??= new OxphpCalledMethod();
OxphpCalledMethod::$internal ??= new ReflectionFunction('engine_fatal');

if (isset($_GET['via'])) {
    match ($_GET['via']) {
        'callback' => array_map([OxphpCalledMethod::$kept, 'fatal'], [1]),
        'magic' => array_map([OxphpCalledMethod::$kept, 'missing'], [1]),
        'closure' => array_map(OxphpCalledMethod::$kept->bound(), [1]),
        'shutdown' => register_shutdown_function([OxphpCalledMethod::$kept, 'fatal']),
        'handler' => [set_error_handler([OxphpCalledMethod::$kept, 'fatal']), OxphpCalledMethod::old()],
        // Not call_user_func_array(), which is compiled to an ordinary call.
        'default' => (new ReflectionMethod(OxphpCalledMethod::$kept, 'skips'))->invokeArgs(OxphpCalledMethod::$kept, ['passed' => 1]),
        'internal' => array_map([OxphpCalledMethod::$internal, 'invoke'], ['OxphpCalledMethodFatal']),
    };
    echo $_GET['via'] === 'shutdown' ? "REGISTERED\n" : "NOT-REACHED\n";
}
