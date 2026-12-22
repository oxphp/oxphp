<?php

declare(strict_types=1);

// Inner requests for fibers/test_a_file_cached_while_its_compile_waits_holds_all_its_functions.
//
// ?step=fail: loads a file that declares three functions and then fails to link a
// class, catches the error, and parks for 0.3 s before it ends, which is when the
// server takes the file's functions off the table.
// ?step=compile: includes a file OPcache has not seen, which declares five
// functions; its compile displays a deprecation through an output handler that
// sleeps 0.4 s the first time it runs.

$token = preg_replace('/\W/', '', (string) ($_GET['token'] ?? ''));

if (($_GET['step'] ?? '') === 'fail') {
    $file = "/tmp/oxphp_withdrawn_{$token}.php";
    $source = "<?php\n";
    for ($i = 0; $i < 3; $i++) {
        $source .= "function oxphp_withdrawn_{$token}_{$i}(): void {}\n";
    }
    $source .= "class OxphpWithdrawn{$token} extends OxphpNowhere{$token} {}\n";
    file_put_contents($file, $source);
    try {
        require $file;
    } catch (\Error) {
    }
    @unlink($file);
    usleep(300_000); // hooked

    echo 'FAILED';

    return;
}

$file = "/tmp/oxphp_counted_{$token}.php";
$source = "<?php\nfunction oxphp_counted_{$token}_0(stdClass \$x = null): void {}\n";
for ($i = 1; $i < 5; $i++) {
    $source .= "function oxphp_counted_{$token}_{$i}(): void {}\n";
}
file_put_contents($file, $source);

ini_set('display_errors', '1');
set_error_handler(null); // the worker can have one of an earlier request standing
ob_start(static function (string $output): string {
    static $slept = false;
    if (!$slept) {
        $slept = true;
        usleep(400_000); // hooked
    }

    return $output;
}, 1);
require $file;

echo 'LOADED';
