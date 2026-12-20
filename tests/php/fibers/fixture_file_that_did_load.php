<?php

declare(strict_types=1);

// Inner request for fibers/test_a_file_that_did_load_stays_loaded.
//
// ?step=load writes the file ?how= names and loads it, ?step=fail ends in an error about
// that file, and ?step=ask says what is left of it, loading nothing.

$how = (string) $_GET['how'];
$name = 'OxphpDidLoad' . ucfirst($how);
$dir = sys_get_temp_dir() . "/oxphp_did_load_{$how}";
$file = "{$dir}/File.php";
$step = (string) $_GET['step'];

header('Content-Type: text/plain');
if ($step === 'load') {
    if (!is_dir($dir)) {
        mkdir($dir);
    }
    $class = "class {$name} extends {$name}Parent {}\n";
    file_put_contents($file, "<?php\n" . match ($how) {
        // The file itself takes what goes wrong in it, and gets to its end.
        'caught' => "function {$name}Helper() {}\ntry { {$class} } catch (\\Error \$e) { echo 'CAUGHT:'; }\n",
        'twice' => "if (!function_exists('{$name}Helper')) { function {$name}Helper() {} }\n{$class}",
        default => $class,
    });
    opcache_invalidate($file, true);
    if ($how === 'retried') {
        // It fails, and loads over again once it has its parent.
        try {
            require $file;
        } catch (\Error $e) {
            echo 'CAUGHT:';
        }
    }
    if ($how !== 'caught') {
        eval("class {$name}Parent {}");
    }
    if ($how === 'retried') {
        require $file;
    }
    require_once $file;
    echo "LOADED\n";
} elseif ($step === 'fail') {
    // The class it declares is there already.
    require $file;
    echo "LOADED\n";
} else {
    $there = ($how === 'retried' || function_exists("{$name}Helper")) && ($how === 'caught' || class_exists($name, false));
    echo $there ? 'THERE' : 'GONE', ' ', in_array($file, get_included_files(), true) ? 'INCLUDED' : 'FORGOTTEN', "\n";
}
