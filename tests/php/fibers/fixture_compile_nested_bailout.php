<?php

declare(strict_types=1);

// A compile that goes on after another compile on the same thread failed in the
// middle of it. The class eval'd below raises a warning, which no error handler hears,
// and a deprecation while it is compiled, inside a loop and after a `?->`, and the
// handler the second reaches has a second compile fail: through opcache_compile_file(),
// which catches the compile error and returns false (?inner=opcache), or in another
// request the worker serves meanwhile (?inner=request). For that one the class is compiled
// in a Fiber of the application's: the handler suspends it, and the request parks on the
// socket outside it, which it could not do from the middle of a compile of its own. With
// ?inner=shown both are displayed instead, and it is the output handler the first of them
// goes through that has a compile fail.
// The eval'd compile then runs to its end, where it destroys the syntax tree it built; the
// handler first takes the memory the failed compile gave back.
//
// With ?inner=header neither goes on. The display is the first output, the header callback
// ahead of it includes a file that OPcache leaves to the engine, and showing what the
// compiler says of that ends in a fatal: from PHP 8.5 once the file has been compiled. What
// the request keeps before that, ?inner=kept looks at from the next one.
// See test_compile_error_during_a_compile_leaves_its_syntax_tree.php.

if (!class_exists('OxphpNestedCompile', false)) {
    final class OxphpNestedCompile
    {
        /** @var list<string> */
        public static array $kept = [];

        // 32 KiB apiece, the size of the arena a compile gives back. Not a constant
        // string: OPcache could build that once at compile time.
        public static function fill(string $with): array
        {
            $filled = [];
            for ($i = 0; $i < 64; $i++) {
                $filled[] = str_repeat($with, 32768 - 25);
            }
            return $filled;
        }
    }

    function oxphp_nested_header_fatal(): void
    {
        class OxphpNestedHeaderFatal
        {
        }
    }
}

$inner = (string) ($_GET['inner'] ?? 'opcache');
if ($inner === 'kept') {
    $filled = [OxphpNestedCompile::fill('a'), OxphpNestedCompile::fill('b')];
    echo 'KEPT:', OxphpNestedCompile::$kept === OxphpNestedCompile::fill('k') ? 'whole' : 'overwritten', "\n";
    exit;
}
$name = 'oxphp_nested_compile_' . bin2hex(random_bytes(4));
$filled = [];
$done = false;
$innerSaid = '';
set_time_limit(5); // a loop whose end the compiler lost would go on

$fail = static function () use ($inner, &$filled, &$done, &$innerSaid): string {
    if ($done) {
        return '';
    }
    $done = true;
    $said = '';
    if ($inner === 'request') {
        $said = $innerSaid;
    } else {
        // Apart from the line it makes: the compile error is displayed while it runs.
        $compiled = opcache_compile_file(__DIR__ . '/fixture_compile_error.inc');
        $said = 'INNER:' . ($compiled === false ? 'fataled' : 'other') . "\n";
    }
    $filled = OxphpNestedCompile::fill('f');
    return $said;
};

if ($inner === 'shown' || $inner === 'header') {
    ini_set('display_errors', '1');
    set_error_handler(null); // the worker can have one of an earlier request standing
}
if ($inner === 'shown') {
    ob_start(static function (string $output) use ($fail): string {
        ini_set('display_errors', '0');
        return $fail() . $output;
    }, 1);
} elseif ($inner === 'header') {
    $file = sys_get_temp_dir() . "/{$name}.php";
    file_put_contents($file, "<?php function {$name}_old(stdClass \$x = null): void {}");
    while (ob_get_level() > 0) {
        ob_end_clean();
    }
    header_register_callback(static function () use ($file): void {
        ob_start(static function (string $output): string {
            OxphpNestedCompile::$kept = OxphpNestedCompile::fill('k');
            oxphp_nested_header_fatal();
            oxphp_nested_header_fatal();
            return $output;
        }, 1);
        include "php://filter/read=string.rot13|string.rot13/resource={$file}";
    });
    register_shutdown_function(static fn (): bool => unlink($file));
} else {
    set_error_handler(static function () use ($fail, $inner): bool {
        if ($inner === 'request' && Fiber::getCurrent() !== null) {
            Fiber::suspend();
        }
        echo $fail();
        return true;
    }, E_DEPRECATED);
}

// What is kept for a class, a loop, a `?->` and a chain of offsets is each looked at again
// after the handler has run; and with the errors, the line they are of.
$code = "\$nothing = null; \$into = new stdClass; foreach ([1, 2] as \$one) {
    \$into->list[(int) \$nothing?->call(new class {
        private final function a(): string { return self::class; } public function b(stdClass \$x = null): void {}
    })] = \$one;
    continue;
}
function {$name}(): void {}";
if ($inner === 'request') {
    $compile = new Fiber(static function () use ($code, &$nothing, &$into, &$one): void {
        eval($code);
    });
    $compile->start();
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock !== false) {
        stream_set_timeout($sock, 10);
        fwrite($sock, "GET /tests/fibers/fixture_fatal.php?compile=1 HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        // Hooked: parks this request while the worker serves the inner one.
        $resp = (string) stream_get_contents($sock);
        fclose($sock);
        $innerSaid = 'INNER:' . (str_contains($resp, 'OxphpProbeCompileFatal') ? 'fataled' : 'other') . "\n";
    }
    if ($compile->isSuspended()) {
        $compile->resume();
    }
} else {
    eval($code);
}
restore_error_handler();

$last = error_get_last();
echo 'LOOPED:', $one, "\n", 'INTO:', $into->list[0] ?? 'nothing', "\n", 'LAST:', basename($last['file'] ?? ''), ':', $last['line'] ?? 0, "\n", function_exists($name) ? "DECLARED\n" : "MISSING\n";
