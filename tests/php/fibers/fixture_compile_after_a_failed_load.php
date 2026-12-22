<?php

declare(strict_types=1);

// Inner request for fibers/test_a_file_compiled_after_a_failed_load_is_cached_whole.
//
// ?step=gap: loads a file of 6000 functions or classes (?table=) that ends in a class whose
// parent is nowhere, so the file does not load, and then another file. The worker takes
// the first file's declarations off as this request ends, with the other's behind them.
// ?step=compile: has OPcache compile a file of 5000, more than the table has room left
// for after the gap, and a thread of the async pool load that file from OPcache's memory.

$table = $_GET['table'] === 'functions' ? 'functions' : 'classes';
$token = preg_replace('/[^0-9a-f]/', '', (string) $_GET['token']);
$dir = sys_get_temp_dir() . "/oxphp_gap_{$token}";
if (!is_dir($dir)) {
    mkdir($dir);
}
$declare = static function (string $prefix, int $count) use ($table): string {
    $code = '';
    for ($i = 0; $i < $count; $i++) {
        $code .= $table === 'classes' ? "class {$prefix}{$i} {}\n" : "function {$prefix}{$i}() {}\n";
    }
    return "<?php\n{$code}";
};

header('Content-Type: text/plain');
if ($_GET['step'] === 'gap') {
    file_put_contents("{$dir}/Withdrawn.php", $declare("OxphpGapWithdrawn{$token}_", 6000)
        . "class OxphpGapChild{$token} extends OxphpGapNowhere{$token} {}\n");
    file_put_contents("{$dir}/Behind.php", $declare("OxphpGapBehind{$token}_", 1));
    try {
        require "{$dir}/Withdrawn.php";
    } catch (\Error $e) {
        echo get_class($e), ': ', $e->getMessage(), "\n";
    }
    require "{$dir}/Behind.php";
    return;
}

$file = "{$dir}/Grown.php";
file_put_contents($file, $declare("OxphpGapGrown{$token}_", 5000));
require $file;
$names = ["OxphpGapGrown{$token}_0", "OxphpGapGrown{$token}_4999"];
$declared = static fn (array $names, string $table): array => array_map(
    static fn (string $name): bool => $table === 'classes' ? class_exists($name, false) : function_exists($name),
    $names,
);
echo json_encode([
    'cached' => opcache_is_script_cached($file),
    'here' => $declared($names, $table),
    'pool' => oxphp_async_await(oxphp_async(static function () use ($file, $names, $table): array {
        require $file;
        return array_map(
            static fn (string $name): bool => $table === 'classes' ? class_exists($name, false) : function_exists($name),
            $names,
        );
    })),
]);
