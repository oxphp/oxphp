<?php

declare(strict_types=1);

// Inner request for fibers/test_a_scan_suspended_in_a_fiber_goes_on_with_its_own_text.
//
// Scans a text in a Fiber of its own. The error handler suspends it at every error the
// text raises, and the request waits ?sleep= seconds each time before it goes on:
//
// ?kind=ini: parse_ini_file() of a file with a syntax error.
// ?kind=tokens: token_get_all() with TOKEN_PARSE. The deprecated cast raises an error
// from PHP 8.5 on.
// ?kind=eval: a compile, with an error in the parser from PHP 8.5 on, and one past it.
// ?kind=body: a compile, suspended by that cast in the body of a function, a generator's
// for ?name=first, past its `yield`.
// ?kind=heredoc: a compile, with a warning about the last line of a heredoc. PHP displays
// that itself, and the output handler it does so through suspends the Fiber.
//
// ?name= is in the text, ahead of the error and past it, and in the name of the INI
// file, which is left in $sharedState for the outer request to count: held by more than
// one, so that a reference let go of too many frees nothing.

header('Content-Type: application/json');

$name = (string) $_GET['name'];
switch ($_GET['kind'] ?? '') {
    case 'ini':
        $path = sys_get_temp_dir() . "/oxphp-scan-{$name}.ini";
        file_put_contents($path, "before_{$name} = 1\n[unclosed\nafter_{$name} = 2\n");
        $sharedState['scan_names'][$name] = [$path, [$path], [$path]];
        $scan = static fn () => parse_ini_file($path);
        break;
    case 'tokens':
        $scan = static fn () => array_column(
            array_filter(token_get_all("<?php \$before_{$name} = (integer) 1; \$after_{$name} = 2;", TOKEN_PARSE), 'is_array'),
            1
        );
        break;
    case 'eval':
        $id = "{$name}_" . bin2hex(random_bytes(4));
        $one = PHP_VERSION_ID >= 80500 ? '(integer) 1' : '1'; // no cast here before 8.5
        $scan = static fn () => eval(<<<PHP
            namespace OxphpScan\\{$name};
            use ArrayObject as Of_{$name};
            class C{$id} { /** doc of {$name} */ public \$one = {$one}; }
            function f{$id}(\$a = 1, \$b) { return __FUNCTION__; }
            return [f{$id}(1, 2), Of_{$name}::class, (new \ReflectionProperty(C{$id}::class, 'one'))->getDocComment()];
            PHP);
        break;
    case 'body':
        $yields = $name === 'first' ? 'yield 1;' : '';
        $scan = static fn () => eval("return static function () { {$yields} \$seven = (integer) '7'; return \$seven; };");
        break;
    case 'heredoc':
        ini_set('display_errors', '1');
        $scan = static function (): int {
            ob_start(static function (string $text): string {
                if ($text !== '') {
                    Fiber::suspend($text);
                }
                return '';
            }, 1);
            $line = eval("\$text = <<<X\n\\400\nX;\nreturn __LINE__;");
            ob_end_clean();
            return $line;
        };
        break;
}

// The handler is the worker's: the other request's can be the one that is called.
set_error_handler(static function (int $severity, string $message): bool {
    Fiber::suspend($message);
    return true;
});
$fiber = new Fiber($scan);
$errors = [];
for ($error = $fiber->start(); $fiber->isSuspended(); $error = $fiber->resume()) {
    $errors[] = $error;
    oxphp_sleep((float) $_GET['sleep']);
}
restore_error_handler();

$result = $fiber->getReturn();
if ($_GET['kind'] === 'body') {
    $result = $result();
    $result = $result instanceof Generator ? [...$result, $result->getReturn()] : $result;
}
echo json_encode(['errors' => $errors, 'result' => $result]);
