<?php

declare(strict_types=1);

// An included file whose static variable holds an object with a destructor that
// fatals: with ?end=include as PHP ends the include, with ?end=thrown as an exception
// does, with ?end=loaded as PHP ends one made by a file spl_autoload() runs, with
// ?end=stream as the worker releases its frame, the stream having ended
// inside it at a write its client was no longer there for.
// See test_fatal_in_a_static_destructor_leaves_the_include_usable.php.

require_once __DIR__ . '/../engine_fatal.php';
require_once __DIR__ . '/write_cancel_probe.php';

if (!class_exists('OxphpStaticDestructs', false)) {
    final class OxphpStaticDestructs
    {
        public static bool $ran = false;

        /** Held twice, so that a reference too many given back does not free it. */
        public static array $shared = [];

        public static array $sharedToo = [];

        public static function shared(): array
        {
            return self::$shared;
        }

        public static function refcount(): int
        {
            ob_start();
            debug_zval_dump(self::$shared);
            return (int) preg_replace('/^.*?refcount\((\d+)\).*$/s', '$1', (string) ob_get_clean());
        }

        public function __destruct()
        {
            self::$ran = true;
            engine_fatal('OxphpStaticDestructorFatal');
        }
    }

    function oxphp_static_include(
        bool $oxphpStaticDestructs,
        bool $oxphpStaticStreams = false,
        bool $oxphpStaticThrows = false,
    ): string {
        return include __DIR__ . '/static_destructor_body.php';
    }
}

if (isset($_GET['end'])) {
    $streams = $_GET['end'] === 'stream';
    OxphpStaticDestructs::$ran = false;
    if ($streams) {
        header('Content-Type: text/event-stream');
    }
    OxphpStaticDestructs::$shared = [random_int(1, 9)];
    OxphpStaticDestructs::$sharedToo = OxphpStaticDestructs::$shared;
    if ($_GET['end'] === 'loaded') {
        set_include_path(__DIR__);
        spl_autoload('OxphpStaticDestructorLoaded');
    } else {
        oxphp_static_include(true, $streams, $_GET['end'] === 'thrown');
    }
    echo "NOT-REACHED\n";
}
