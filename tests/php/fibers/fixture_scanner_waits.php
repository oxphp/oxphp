<?php

declare(strict_types=1);

// Inner requests for fibers/test_a_scan_that_waits_holds_the_thread. Each runs user
// code that sleeps (hooked) while PHP's scanner is in the middle of its text:
//
// ?kind=eval: eval()s a function declaration whose compile raises a deprecation, under
// an error handler that sleeps.
// ?kind=highlight, highlight_file or show_source: highlights a script that names the
// request, from a string or a file, through an output handler that sleeps the first time
// it runs.
// ?kind=tokens or tokenize: token_get_all() or PhpToken::tokenize() of such a script with
// an octal escape that overflows, whose warning is displayed through that output handler.
// ?kind=ini or ini_string: parse_ini_file() or parse_ini_string() of a text that names the
// request and has a syntax error, under an error handler that sleeps and prints the warning.
// ?kind=fatal: highlight_string() through an output handler that fatals, for
// fibers/test_a_scan_that_fails_leaves_the_worker_free_to_wait.
//
// &name=<word> names the request, &sleep=<s> is how long it sleeps. Each records in
// $sharedState['scan_waits'][<name>] when its sleep began and ended.

$kind = (string) ($_GET['kind'] ?? '');
$name = preg_replace('/\W/', '', (string) ($_GET['name'] ?? ''));
$sleep = (float) ($_GET['sleep'] ?? 0);

$wait = static function () use (&$sharedState, $name, $sleep): void {
    $sharedState['scan_waits'][$name]['from'] = microtime(true);
    usleep((int) ($sleep * 1_000_000)); // hooked
    $sharedState['scan_waits'][$name]['to'] = microtime(true);
};

if ($kind === 'eval') {
    set_error_handler(static function () use ($wait): bool {
        $wait();

        return true;
    });
    $function = "oxphp_scan_waits_{$name}_" . bin2hex(random_bytes(4));
    echo eval("function {$function}(\$a = 1, \$b) { return 'scan_{$name}'; } return {$function}(1, 2);");
    restore_error_handler();

    return;
}

if ($kind === 'ini' || $kind === 'ini_string') {
    $text = "scan_{$name} = 1\n[unterminated\n";
    $file = "/tmp/oxphp_scan_{$name}_" . bin2hex(random_bytes(4)) . '.ini';
    file_put_contents($file, $text);
    set_error_handler(static function (int $type, string $message) use ($wait, $name): bool {
        $wait();
        echo "scan_{$name}: {$message}";

        return true;
    });
    $parsed = $kind === 'ini' ? parse_ini_file($file) : parse_ini_string($text);
    restore_error_handler();
    @unlink($file);
    echo $parsed === false ? ' (not parsed)' : ' (parsed)';

    return;
}

if ($kind === 'fatal') {
    require_once __DIR__ . '/../engine_fatal.php';
    ob_start(static function (string $output): string {
        engine_fatal('OxphpScanFatal');
    }, 1);
    highlight_string("<?php\necho 'scan';\n");

    return;
}

ini_set('display_errors', '1');
set_error_handler(null); // the worker can have one of an earlier request standing
ob_start(static function (string $output) use ($wait): string {
    static $slept = false;
    if (!$slept) {
        $slept = true;
        $wait();
    }

    return $output;
}, 1);
$script = "<?php\necho 'scan_{$name}_one';\necho 'scan_{$name}_two';\n";
$file = "/tmp/oxphp_scan_{$name}_" . bin2hex(random_bytes(4)) . '.php';
file_put_contents($file, $script);
$overflow = "<?php \"\\400\";\n" . substr($script, 6);
match ($kind) {
    'highlight' => highlight_string($script),
    'highlight_file' => highlight_file($file),
    'show_source' => show_source($file),
    'tokens' => print implode('', array_map(static fn ($t) => is_array($t) ? $t[1] : $t, token_get_all($overflow))),
    'tokenize' => print implode('', array_map(static fn ($t) => $t->text, PhpToken::tokenize($overflow))),
};
ob_end_flush();
@unlink($file);
