<?php

declare(strict_types=1);

// A fatal in a script PHP runs from C, with a variable in it the code it shares its
// variables with does not name: the worker's entry script with ?of=globals, where a
// shutdown function runs it and no PHP code of the request is left, and a function with
// ?of=function. ?of=paused and ?of=beside end normally, and wait in such a script until
// the test lets the 'scripts' go; ?of=held waits with none, until it lets 'held' go. With
// no ?of, the request ends normally, and writes over what was left of the stack. A file
// each, since a worker runs one that spl_autoload() finds only once.
// See test_fatal_in_a_script_run_from_c_keeps_its_variables_whole.php.

require_once __DIR__ . '/../engine_fatal.php';

if (!class_exists('OxphpScriptVariables', false)) {
    final class OxphpScriptVariables
    {
        public static ?\WeakReference $made = null;

        /** How many requests have begun to wait. */
        public static int $waiting = 0;

        /** @var array<string, true> What no longer waits. */
        public static array $gone = [];

        public static function make(): object
        {
            $object = new stdClass();
            self::$made = \WeakReference::create($object);
            return $object;
        }

        public static function waitFor(string $what): void
        {
            for ($i = 0; !isset(self::$gone[$what]) && $i < 500; $i++) {
                usleep(10000);
            }
        }
    }

    function oxphp_script_variables_in_a_function(): void
    {
        spl_autoload('OxphpScriptLocal');
    }

    function oxphp_script_variables_spread(int $depth): void
    {
        $a = $b = $c = $d = $e = $f = $g = $h = "another request's, {$depth}";
        if ($depth > 0) {
            oxphp_script_variables_spread($depth - 1);
        }
    }
}

set_include_path(__DIR__);
switch ($_GET['of'] ?? '') {
    case 'globals':
        register_shutdown_function('spl_autoload', 'OxphpScriptGlobal');
        break;
    case 'paused':
        register_shutdown_function('spl_autoload', 'OxphpScriptPaused');
        break;
    case 'beside':
        register_shutdown_function('spl_autoload', 'OxphpScriptBeside');
        break;
    case 'held':
        OxphpScriptVariables::$waiting++;
        OxphpScriptVariables::waitFor('held');
        break;
    case 'function':
        oxphp_script_variables_in_a_function();
        echo "NOT-REACHED\n";
        break;
    default:
        oxphp_script_variables_spread(50);
}
