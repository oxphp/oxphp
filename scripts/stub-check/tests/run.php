<?php
// Test runner for scripts/stub-check: reflect_test.php, then every case under
// tests/compare/. Each runs in its own `php -n` process because a fixture
// stub declares functions and classes that cannot be declared twice.
//
// A compare case is a directory with stub.php, runtime.json, definitions.json,
// exceptions.txt and expected.txt (the exact stdout of compare.php; empty
// means it must exit 0). An optional args.txt replaces the default
// `--min-runtime=0 --min-definitions=0`.

$php = escapeshellarg(PHP_BINARY);
$root = dirname(__DIR__);
$failed = 0;

function run(string $cmd): array
{
    $p = proc_open($cmd, [1 => ['pipe', 'w'], 2 => ['pipe', 'w']], $pipes);
    $out = stream_get_contents($pipes[1]);
    $err = stream_get_contents($pipes[2]);
    return [proc_close($p), $out, $err];
}

[$code, $out, $err] = run("$php -n " . escapeshellarg(__DIR__ . '/reflect_test.php'));
if ($code === 0) {
    echo "PASS reflect\n";
} else {
    echo "FAIL reflect\n$out$err";
    $failed++;
}

$cases = glob(__DIR__ . '/compare/*', GLOB_ONLYDIR) ?: [];
sort($cases);
foreach ($cases as $dir) {
    $case = basename($dir);
    $args = is_file("$dir/args.txt")
        ? trim(file_get_contents("$dir/args.txt"))
        : '--min-runtime=0 --min-definitions=0';
    $files = array_map(fn ($f) => escapeshellarg("$dir/$f"),
        ['stub.php', 'runtime.json', 'definitions.json', 'exceptions.txt']);
    [$code, $out, $err] = run("$php -n " . escapeshellarg("$root/compare.php") . ' '
        . implode(' ', $files) . " $args");
    $expected = file_get_contents("$dir/expected.txt");
    $wantCode = trim($expected) === '' ? 0 : 1;
    if ($out === $expected && $code === $wantCode) {
        echo "PASS $case\n";
        continue;
    }
    $failed++;
    echo "FAIL $case (exit $code, want $wantCode)\n--- expected\n$expected--- got\n$out$err";
}

exit($failed === 0 ? 0 : 1);
