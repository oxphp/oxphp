<?php

declare(strict_types=1);

// Inner request for fibers/test_a_file_that_failed_to_load_loads_once_corrected.
//
// Writes the files ?how= names and loads the last of them, which declares a function and
// the class that is then asked for. ?step=broken writes them with the error; any other
// step corrected, and loads them over again.

require_once __DIR__ . '/../engine_fatal.php';

$how = (string) $_GET['how'];
$broken = ($_GET['step'] ?? '') === 'broken';
[$kind, $load] = explode('-', $how);
$name = 'OxphpLoad' . ucfirst($kind) . str_replace('_', '', $load);
$dir = sys_get_temp_dir() . "/oxphp_load_{$kind}_{$load}";
if (!is_dir($dir)) {
    mkdir($dir);
}

$parent = "class {$name}Parent { public function f(): int { return 1; } }";
$class = "class {$name} extends {$name}Parent { public function f(): int { return 2; } }";
$function = "function {$name}Helper(): int { return 2; }\n";
$mistaken = str_replace('f(): int { return 2', 'f(): string { return "2"', $class);
$files = match ($kind) {
    // The file itself cannot be read.
    'parse' => ['Child' => $function . $class . ($broken ? ' }' : '')],
    // The class does not fit its parent, its interface or its trait, which are in another file.
    'parent' => ['Child' => $function . ($broken ? $mistaken : $class)],
    'alone' => ['Child' => $broken ? $mistaken : $class],
    'interface' => ['Child' => $function . str_replace('extends', 'implements', $broken ? $mistaken : $class)],
    'trait' => ['Child' => $function . str_replace(" extends {$name}Parent {", " { use {$name}Parent; " . ($broken ? 'public string $v = "";' : ''), $class)],
    // The file of the parent does not compile, or is still loading when the time is up.
    'base' => ['Child' => $function . $class],
    'limit' => ['Child' => $function . $class],
    // The file loads another, which does not compile, ahead of the class.
    'required' => ['Child' => $function . "require_once __DIR__ . '/Parent.php';\n" . $class],
    // And that other has a class that does not fit its own parent.
    'chained' => [
        'Child' => $function . "require_once __DIR__ . '/Parent.php';\n" . $class,
        'Base' => "class {$name}Base { public function f(): int { return 1; } }",
    ],
    // It has a second name for a class ahead of the one that does not fit.
    'alias' => ['Child' => "{$function}class {$name}One {}\nif (!class_alias('{$name}One', '{$name}Two')) { throw new \\Error('it stands'); }\n"
        . ($broken ? $mistaken : $class)],
    // The class of the parent is nowhere to be found, or its file cannot be read.
    'missing' => ['Child' => $function . $class],
    'nested' => ['Child' => $function . $class],
    // Nowhere to be found, and no autoloader has asked for the file either.
    'direct' => ['Child' => $function . $class],
    // The file includes one that is not there, and an error handler fails over that.
    'warned' => ['Child' => "{$function}include __DIR__ . '/Extra.php';\n{$class}", 'Extra' => ''],
    // An error handler throws at what the compiler has to say about the file.
    'thrown' => ['Child' => $function . $class . ($broken ? "\nfunction {$name}Old(\$a = 1, \$b) {}" : '')],
};
$files['Parent'] = match (true) {
    $kind === 'interface' => "interface {$name}Parent { public function f(): int; }",
    $kind === 'trait' => "trait {$name}Parent { public int \$v = 1; }",
    $broken && ($kind === 'base' || $kind === 'required') => "{$parent} abstract class {$name}Broken { abstract function g() {} }",
    $broken && $kind === 'nested' => "{$parent} }",
    $kind === 'chained' => str_replace('Parent {', "Parent extends {$name}Base {", $broken ? str_replace('f(): int { return 1', 'f(): string { return "1"', $parent) : $parent),
    $broken && $kind === 'limit' => "set_time_limit(1); while (true) {}\n{$parent}",
    default => $parent,
};
foreach ($files as $file => $code) {
    if ($broken && (($kind === 'missing' || $kind === 'direct') && $file === 'Parent' || $file === 'Extra')) {
        continue;
    }
    file_put_contents("{$dir}/{$file}.php", "<?php\n{$code}\n");
    opcache_invalidate("{$dir}/{$file}.php", true);
}
clearstatcache();

$autoload = static function (string $class) use ($name, $dir, $load): void {
    $file = match ($class) {
        "{$name}Parent" => "{$dir}/Parent.php",
        "{$name}Base" => "{$dir}/Base.php",
        $name => "{$dir}/Child.php",
        default => null,
    };
    if ($file === null || !is_file($file)) {
        return;
    }
    $load === 'once' ? require_once $file : require $file;
};
spl_autoload_register($autoload);
if ($kind === 'thrown') {
    set_error_handler(static function (int $type, string $message): never {
        throw new \ErrorException("OxphpLoadThrown: {$message}");
    });
}

if ($kind === 'warned') {
    set_error_handler(static fn (): mixed => engine_fatal('OxphpLoadWarned'));
}

header('Content-Type: text/plain');
try {
    if ($kind === 'direct') {
        $load === 'once' ? require_once "{$dir}/Child.php" : require "{$dir}/Child.php";
    }
    $loaded = [(new $name())->f(), get_parent_class($name) ?: 'none', $kind === 'alone' ? 2 : "{$name}Helper"()];
    echo 'LOADED:', implode(' ', $loaded), "\n";
} catch (\Throwable $e) {
    echo get_class($e), ': ', $e->getMessage(), "\n";
}
