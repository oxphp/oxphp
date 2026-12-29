<?php

declare(strict_types=1);

// Inner request for the tests recorded_errors_outlive_a_compile_beside_their_display and
// recorded_errors_leave_no_list_when_their_display_fails.
//
// Loads a file that raises ?errors=<n> warnings as it is compiled, one for each line from
// the second on. From 8.5 on PHP keeps them until the compile is over, and displays them
// then, through an output handler here: ahead of the fatal error that ends the compile, or
// for ?compiles=1 before it runs the file. As it is given the first, that handler:
//
// ?meanwhile=dies: ends the request with a fatal error of its own.
// ?meanwhile=warns: loads another file that raises warnings.
// ?meanwhile=broken: has OPcache compile a file that fails, which PHP itself recovers from.
//
// What the handler was given goes to $sharedState['recorded_errors_shown'].

require_once __DIR__ . '/../engine_fatal.php';

$errors = (int) ($_GET['errors'] ?? 0);
$meanwhile = (string) ($_GET['meanwhile'] ?? '');
$id = bin2hex(random_bytes(4));
$loaded = sys_get_temp_dir() . "/oxphp-recorded-{$id}.php";
$beside = sys_get_temp_dir() . "/oxphp-recorded-beside-{$id}.php";
$raises = static fn (int $count): string => 'return [' . str_repeat("\n\"\\400\",", $count) . "\n];\n";
$fails = static fn (string $name): string => "abstract class Oxphp{$name} { abstract public function f() {} }\n";
file_put_contents($loaded, '<?php ' . $raises($errors)
    . (($_GET['compiles'] ?? '') === '1' ? '' : $fails("Recorded{$id}")));
file_put_contents($beside, '<?php ' . ($meanwhile === 'warns' ? $raises(3) : $fails("Beside{$id}")));
register_shutdown_function(static function () use ($loaded, $beside): void {
    unlink($loaded);
    unlink($beside);
});

ini_set('display_errors', '1');
ini_set('html_errors', '0');
set_error_handler(null); // the worker can have one of an earlier request standing
$sharedState['recorded_errors_shown'] = [];
$kept = [];
ob_start(static function (string $output) use (&$sharedState, &$kept, $meanwhile, $beside): string {
    $sharedState['recorded_errors_shown'][] = $output;
    if (count($sharedState['recorded_errors_shown']) === 1) {
        match ($meanwhile) {
            'dies' => engine_fatal('OxphpRecordedErrorsFatal'),
            'warns' => @include $beside,
            'broken' => @opcache_compile_file($beside),
        };
        // Into the memory a list of 40 errors would be freed from.
        for ($i = 0; $i < 100; $i++) {
            $kept[] = str_repeat('j', 300 + $i);
        }
    }

    return '';
}, 1);
include $loaded;
while (ob_get_level() > 0) {
    ob_end_clean();
}

echo 'loaded';
