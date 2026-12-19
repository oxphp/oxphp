<?php

declare(strict_types=1);

// Inner request for fibers/test_a_file_that_failed_to_compile_loads_once_corrected.
//
// ?step=broken loads a file that declares a function and classes and then fails to
// compile; any other step loads the corrected one. ?how= says by what: include,
// include_once or eval. With nested the error is in a closure in a closure in a method,
// past a function declared in there, with deep in the innermost of twenty closures. With
// warned, which is eval'd, the compiler has
// something to say about the code first, to an error handler; with shown the error is
// displayed through an output handler, and with header its display is the first output,
// which a header callback goes ahead of. With reported the file itself compiles, and the
// error handler told of something in it ends in a fatal: from PHP 8.5 that is after the
// compile of a file OPcache leaves to the engine. Each of them makes an object of one of
// the classes and loads something of its own, and both outlive the request.

require_once __DIR__ . '/../engine_fatal.php';

$how = in_array($_GET['how'] ?? '', ['include_once', 'eval', 'nested', 'deep', 'warned', 'shown', 'header', 'reported'], true) ? $_GET['how'] : 'include';
$broken = ($_GET['step'] ?? '') === 'broken';
$name = 'OxphpCorrected' . str_replace('_', '', $how);
$file = sys_get_temp_dir() . "/oxphp_corrected_{$how}.php";

$code = "function {$name}(): string { return 'loaded'; }\n"
    . "class {$name}A { public const V = 1; public function v(): int { return self::V; } }\n"
    . "class {$name}B extends {$name}A {}\n"
    . ($how === 'warned' || ($how === 'reported' && $broken) ? "function {$name}Old(\$a = 1, \$b) {}\n" : '');
if ($how === 'nested') {
    $code .= "class {$name}C { public function f(): \\Closure {\n"
        . "    function {$name}Inner(): \\Closure { return static fn (): int => 1; }\n"
        . '    return static function (): \\Closure { return static function (): void { ' . ($broken ? 'break;' : '') . " }; };\n"
        . "} }\n";
} elseif ($how === 'deep') {
    $code .= "function {$name}C(): mixed { " . str_repeat('return static function (): mixed { ', 20)
        . ($broken ? 'break;' : 'return 1;') . str_repeat(' };', 20) . " }\n";
} elseif ($broken && $how !== 'reported') {
    $code .= "abstract class {$name}C { abstract public function f() {} }\n";
}

if (!class_exists('OxphpCorrectedMeanwhile', false)) {
    final class OxphpCorrectedMeanwhile
    {
        /** @var array<string, object> */
        public static array $made = [];

        public static function take(string $name): void
        {
            if (!isset(self::$made[$name]) && class_exists("{$name}A", false)) {
                self::$made[$name] = new ("{$name}A")();
                eval("function {$name}Meanwhile(): string { return 'kept'; }");
                if ($name === 'OxphpCorrectedwarned') {
                    self::remembers(self::$made[$name]);
                }
            }
        }

        // The engine remembers which class the name in a type stood for: with the name,
        // and up to PHP 8.4 with the function as well, which is why there are two.
        private static function remembers(OxphpCorrectedwarnedA $object): void
        {
        }

        public static function accepts(OxphpCorrectedwarnedA $object): string
        {
            return 'yes';
        }
    }
}

header('Content-Type: text/plain');
ob_start();
echo 'BEFORE:', json_encode([
    function_exists($name),
    class_exists("{$name}A", false),
    class_exists("{$name}B", false),
    in_array(realpath($file), get_included_files(), true),
]), "\n";
if (!$broken && isset(OxphpCorrectedMeanwhile::$made[$name])) {
    echo 'MEANWHILE:', OxphpCorrectedMeanwhile::$made[$name]->v(), "{$name}Meanwhile"(), "\n";
}

$how === 'header' && $broken ? ob_end_clean() : ob_end_flush();

if ($how === 'warned') {
    set_error_handler(static function () use ($name): bool {
        OxphpCorrectedMeanwhile::take($name);
        return true;
    });
} elseif ($how === 'reported' && $broken) {
    set_error_handler(static function (int $type) use ($name): bool {
        if ($type === E_DEPRECATED) {
            OxphpCorrectedMeanwhile::take($name);
            engine_fatal('OxphpCorrectedReportedFatal');
        }
        return true;
    });
} elseif ($how === 'shown' && $broken) {
    ini_set('display_errors', '1');
    ob_start(static function (string $output) use ($name): string {
        OxphpCorrectedMeanwhile::take($name);
        return $output;
    }, 1);
} elseif ($how === 'header' && $broken) {
    ini_set('display_errors', '1');
    header_register_callback(static fn () => OxphpCorrectedMeanwhile::take($name));
    while (ob_get_level() > 0) {
        ob_end_clean();
    }
}

if ($how === 'eval' || $how === 'warned') {
    eval($code);
} else {
    file_put_contents($file, "<?php\n" . $code);
    opcache_invalidate($file, true);
    clearstatcache();
    if ($how === 'include_once') {
        include_once $file;
    } elseif ($how === 'reported') {
        include "php://filter/read=string.rot13|string.rot13/resource={$file}";
    } else {
        include $file;
    }
}

echo 'AFTER:', $name(), constant("{$name}B::V"), "\n";
if ($how === 'warned') {
    echo 'ACCEPTS:', OxphpCorrectedMeanwhile::accepts(new ("{$name}A")()), "\n";
}
