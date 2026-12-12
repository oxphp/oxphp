<?php
// Compares oxphp.stub.php with what the server registers.
//
//   php -n compare.php <stub.php> <runtime.json> <definitions.json> <exceptions.txt>
//       [--min-runtime=N] [--min-definitions=N]
//
// runtime.json is scripts/stub-check/runtime-dump.php run under `oxphp run`;
// definitions.json is `cargo run --example dump_php_definitions`. The stub is
// loaded into this process and reflected with the same code as the runtime.
//
// A symbol the plugins define is compared with their definitions, which keep
// the parameter types the bridge does not pass to Zend, and the definitions
// with the runtime where the runtime knows the field (ids `bridge.*`). A
// symbol only the runtime has (the C extension's own) is compared with the
// runtime. Prints one `<id> -- <detail>` line per mismatch and exits 1 if
// there is any; the exceptions file lists the ones that are accepted.

require __DIR__ . '/reflect.php';

// Below this many symbols a source is taken as broken rather than small, so a
// dump that silently came out empty cannot pass for a clean comparison.
const MIN_RUNTIME_SYMBOLS = 61;
const MIN_DEFINITION_SYMBOLS = 49;

final class Mismatches
{
    /** @var array<string, string> id => detail */
    public array $byId = [];
    /** @var list<string> lines that are not tied to an id */
    public array $raw = [];

    public function add(string $id, string $detail): void
    {
        $this->byId[$id] = $detail;
    }
}

function norm_name(?string $n): ?string
{
    return $n === null ? null : strtolower(ltrim($n, '\\'));
}

/**
 * `?T` and member order and case do not matter; an untyped parameter is
 * `mixed`. Inside class $self, `self` is that class: PHP 8.5 reflects a
 * declared `self` as the class name, 8.4 as "self".
 */
function norm_type(?string $t, bool $nullIsMixed, ?string $self = null): ?string
{
    if ($t === null) {
        return $nullIsMixed ? 'mixed' : null;
    }
    $t = str_replace(' ', '', $t);
    if (str_starts_with($t, '?')) {
        $t = substr($t, 1) . '|null';
    }
    $parts = [];
    $depth = 0;
    $cur = '';
    foreach (str_split($t) as $ch) {
        $depth += $ch === '(' ? 1 : ($ch === ')' ? -1 : 0);
        if ($ch === '|' && $depth === 0) {
            $parts[] = $cur;
            $cur = '';
            continue;
        }
        $cur .= $ch;
    }
    $parts[] = $cur;
    $norm = [];
    foreach ($parts as $part) {
        $inner = str_starts_with($part, '(') ? substr($part, 1, -1) : $part;
        $members = array_map(
            fn ($m) => $self !== null && strtolower($m) === 'self' ? norm_name($self) : norm_name($m),
            explode('&', $inner),
        );
        sort($members);
        $norm[] = count($members) > 1 ? '(' . implode('&', $members) . ')' : $members[0];
    }
    sort($norm);
    return implode('|', $norm);
}

/** A parameter typed T with a null default accepts null: PHP reads it as ?T. */
function param_type(array $p, ?string $self): string
{
    $t = norm_type($p['type'], true, $self);
    $nullDefault = $p['default'] !== null && same_literal($p['default'], 'null');
    $acceptsNull = $t === 'mixed' || in_array('null', explode('|', $t), true);
    return $nullDefault && !$acceptsNull ? norm_type("$t|null", true) : $t;
}

/** Literals are compared by the value they evaluate to, with the stub loaded. */
function same_literal(?string $a, ?string $b): bool
{
    if ($a === null || $b === null) {
        return $a === $b;
    }
    if ($a === '<unavailable>' || $b === '<unavailable>') {
        return false;
    }
    // The literals come from our own stub and our own dumps, never from a
    // request; evaluating them is how `1e300` meets `1.0E+300`.
    try {
        return eval("return $a;") === eval("return $b;");
    } catch (Throwable) {
        return $a === $b;
    }
}

function word(bool $v, string $word): string
{
    return $v ? $word : "not $word";
}

function shown(?string $v): string
{
    return $v ?? 'none';
}

/**
 * Compares two Function (or Method) entries. $an/$bn name the sides in the
 * details; on the bridge, parameter types are not compared (the runtime does
 * not have them), and neither is a return type the definitions mark as one the
 * bridge cannot pass (`return_bridged` false).
 */
function compare_function(Mismatches $m, string $sym, array $a, string $an, array $b, string $bn, bool $bridge, ?string $self = null): void
{
    $pre = $bridge ? 'bridge.' : '';
    if (!$bridge && $a['name'] !== $b['name']) {
        $m->add("$sym name", "$an {$a['name']}, $bn {$b['name']}");
    }
    $ap = $a['params'];
    $bp = $b['params'];
    if (count($ap) !== count($bp)) {
        $m->add("$sym {$pre}param-count", "$an " . count($ap) . ", $bn " . count($bp));
    }
    for ($i = 0; $i < min(count($ap), count($bp)); $i++) {
        $x = $ap[$i];
        $y = $bp[$i];
        $id = "$sym {$pre}param#" . ($i + 1);
        if ($x['name'] !== $y['name']) {
            $m->add("$id.name", "$an \${$x['name']}, $bn \${$y['name']}");
        }
        if (!$bridge) {
            $xt = param_type($x, $self);
            $yt = param_type($y, $self);
            if ($xt !== $yt) {
                $m->add("$id.type", "$an $xt, $bn $yt");
            }
        }
        foreach (['optional', 'variadic'] as $flag) {
            if ($x[$flag] !== $y[$flag]) {
                $m->add("$id.$flag", "$an " . word($x[$flag], $flag) . ", $bn " . word($y[$flag], $flag));
            }
        }
        if ($x['byref'] !== null && $y['byref'] !== null && $x['byref'] !== $y['byref']) {
            $m->add("$id.byref", "$an " . word($x['byref'], 'byref') . ", $bn " . word($y['byref'], 'byref'));
        }
        if (!same_literal($x['default'], $y['default'])) {
            $m->add("$id.default", "$an " . shown($x['default']) . ", $bn " . shown($y['default']));
        }
    }
    if (!$bridge || ($a['return_bridged'] ?? true)) {
        $xr = norm_type($a['return'], false, $self);
        $yr = norm_type($b['return'], false, $self);
        if ($xr !== $yr) {
            $m->add("$sym {$pre}return", "$an " . shown($xr) . ", $bn " . shown($yr));
        }
    }
    foreach (['static', 'abstract', 'final'] as $flag) {
        if (array_key_exists($flag, $a) && $a[$flag] !== $b[$flag]) {
            $m->add("$sym {$pre}$flag", "$an " . word($a[$flag], $flag) . ", $bn " . word($b[$flag], $flag));
        }
    }
    if (array_key_exists('visibility', $a) && $a['visibility'] !== $b['visibility']) {
        $m->add("$sym {$pre}visibility", "$an {$a['visibility']}, $bn {$b['visibility']}");
    }
}

/**
 * Pairs the members of two maps and reports the ones only one side has;
 * calls $both for each member both sides have.
 */
function compare_members(Mismatches $m, string $kind, string $owner, array $a, array $b, string $bn, bool $bridge, callable $both): void
{
    foreach (array_unique(array_merge(array_keys($a), array_keys($b))) as $key) {
        $x = $a[$key] ?? null;
        $y = $b[$key] ?? null;
        $label = is_array($x) && isset($x['name']) ? $x['name'] : (is_array($y) && isset($y['name']) ? $y['name'] : $key);
        $sym = "$kind:$owner::$label";
        if (!array_key_exists($key, $b)) {
            $bridge
                ? $m->add("$sym bridge.missing-in-runtime", 'in definitions, not in runtime')
                : $m->add("$sym missing-in-runtime", "in stub, not in $bn");
        } elseif (!array_key_exists($key, $a)) {
            $bridge
                ? $m->add("$sym bridge.missing-in-definitions", 'in runtime, not in definitions')
                : $m->add("$sym missing-in-stub", "in $bn, not in stub");
        } else {
            $both($sym, $x, $y);
        }
    }
}

function compare_class(Mismatches $m, array $a, string $an, array $b, string $bn, bool $bridge): void
{
    $pre = $bridge ? 'bridge.' : '';
    $owner = $an === 'stub' ? $a['name'] : $b['name'];
    $sym = "class:$owner";
    if (!$bridge && $a['name'] !== $b['name']) {
        $m->add("$sym name", "$an {$a['name']}, $bn {$b['name']}");
    }
    if ($a['kind'] !== $b['kind']) {
        $m->add("$sym {$pre}kind", "$an {$a['kind']}, $bn {$b['kind']}");
    }
    foreach (['final', 'abstract', 'readonly'] as $flag) {
        if ($a[$flag] !== $b[$flag]) {
            $m->add("$sym {$pre}$flag", "$an " . word($a[$flag], $flag) . ", $bn " . word($b[$flag], $flag));
        }
    }
    if (norm_name($a['parent']) !== norm_name($b['parent'])) {
        $m->add("$sym {$pre}parent", "$an " . shown($a['parent']) . ", $bn " . shown($b['parent']));
    }
    $ai = array_map('norm_name', $a['interfaces']);
    $bi = array_map('norm_name', $b['interfaces']);
    sort($ai);
    sort($bi);
    if ($ai !== $bi) {
        $list = fn ($l) => $l === [] ? 'none' : implode(', ', $l);
        $m->add("$sym {$pre}interfaces", "$an " . $list($a['interfaces']) . ", $bn " . $list($b['interfaces']));
    }
    if (norm_type($a['backing'], false) !== norm_type($b['backing'], false)) {
        $m->add("$sym {$pre}backing", "$an " . shown($a['backing']) . ", $bn " . shown($b['backing']));
    }

    $value = function (string $id, ?string $x, ?string $y) use ($m, $an, $bn, $pre) {
        if (!same_literal($x, $y)) {
            $m->add("$id {$pre}value", "$an " . shown($x) . ", $bn " . shown($y));
        }
    };
    compare_members($m, 'classconst', $owner, $a['constants'], $b['constants'], $bn, $bridge,
        fn ($id, $x, $y) => $value($id, $x, $y));
    compare_members($m, 'case', $owner, $a['cases'] ?? [], $b['cases'] ?? [], $bn, $bridge,
        fn ($id, $x, $y) => $value($id, $x, $y));
    compare_members($m, 'prop', $owner, $a['properties'], $b['properties'], $bn, $bridge,
        function ($id, $x, $y) use ($m, $an, $bn, $pre, $bridge, $owner) {
            if ($x['visibility'] !== $y['visibility']) {
                $m->add("$id {$pre}visibility", "$an {$x['visibility']}, $bn {$y['visibility']}");
            }
            $xt = norm_type($x['type'], true, $owner);
            $yt = norm_type($y['type'], true, $owner);
            if (!$bridge && $xt !== $yt) {
                $m->add("$id type", "$an $xt, $bn $yt");
            }
            foreach (['static', 'readonly'] as $flag) {
                if ($x[$flag] !== $y[$flag]) {
                    $m->add("$id {$pre}$flag", "$an " . word($x[$flag], $flag) . ", $bn " . word($y[$flag], $flag));
                }
            }
        });
    compare_members($m, 'method', $owner, $a['methods'], $b['methods'], $bn, $bridge,
        fn ($id, $x, $y) => compare_function($m, $id, $x, $an, $y, $bn, $bridge, $owner));
}

/**
 * Walks one symbol table: stub against definitions (and definitions against
 * runtime) where the plugins define the symbol, stub against runtime where
 * only the runtime has it.
 */
function compare_table(Mismatches $m, string $kind, array $stub, array $runtime, array $defs, callable $compare): void
{
    foreach (array_unique(array_merge(array_keys($stub), array_keys($runtime), array_keys($defs))) as $key) {
        $s = $stub[$key] ?? null;
        $r = $runtime[$key] ?? null;
        $d = $defs[$key] ?? null;
        $name = ($s ?? $d ?? $r)['name'];
        if ($s === null) {
            $m->add("$kind:$name missing-in-stub", 'in ' . ($d !== null ? 'definitions' : 'runtime') . ', not in stub');
        } elseif ($d === null && $r === null) {
            $m->add("$kind:$name missing-in-runtime", 'in stub, not in runtime or definitions');
        } elseif ($d !== null) {
            $compare($s, 'stub', $d, 'definitions', false);
            if ($r !== null) {
                $compare($d, 'definitions', $r, 'runtime', true);
            }
        } else {
            $compare($s, 'stub', $r, 'runtime', false);
        }
    }
}

function load_model(string $path): ?array
{
    $model = json_decode((string) @file_get_contents($path), true);
    foreach (['functions', 'classes', 'constants'] as $k) {
        if (!is_array($model) || !is_array($model[$k] ?? null)) {
            return null;
        }
    }
    return $model;
}

/** @return list<array{int, ?string, ?string, ?string}> line number, id, detail, reason; all null on a malformed line */
function load_exceptions(string $path): array
{
    $out = [];
    foreach (file($path, FILE_IGNORE_NEW_LINES) ?: [] as $i => $line) {
        $line = trim($line);
        if ($line === '' || str_starts_with($line, '#')) {
            continue;
        }
        $parts = array_map('trim', explode(' -- ', $line, 3));
        $out[] = count($parts) === 3 && $parts[2] !== '' ? [$i + 1, ...$parts] : [$i + 1, null, null, null];
    }
    return $out;
}

function main(array $argv): int
{
    $positional = [];
    $min = ['runtime' => MIN_RUNTIME_SYMBOLS, 'definitions' => MIN_DEFINITION_SYMBOLS];
    foreach (array_slice($argv, 1) as $arg) {
        if (preg_match('/^--min-(runtime|definitions)=(\d+)$/', $arg, $mm)) {
            $min[$mm[1]] = (int) $mm[2];
        } else {
            $positional[] = $arg;
        }
    }
    if (count($positional) !== 4) {
        fwrite(STDERR, "usage: compare.php <stub.php> <runtime.json> <definitions.json> <exceptions.txt> [--min-runtime=N] [--min-definitions=N]\n");
        return 2;
    }
    [$stubPath, $runtimePath, $defsPath, $exceptionsPath] = $positional;

    $m = new Mismatches();
    $models = [];
    foreach (['runtime' => $runtimePath, 'definitions' => $defsPath] as $source => $path) {
        $models[$source] = load_model($path);
        if ($models[$source] === null) {
            echo "$path: not a symbol model\n";
            return 1;
        }
        $n = count($models[$source]['functions']) + count($models[$source]['classes'])
            + count($models[$source]['constants']);
        if ($n < $min[$source]) {
            $m->raw[] = "$source: $n symbols, expected at least {$min[$source]}";
        }
    }
    require $stubPath;
    $stub = stub_check_reflect();
    [$runtime, $defs] = [$models['runtime'], $models['definitions']];

    compare_table($m, 'fn', $stub['functions'], $runtime['functions'], $defs['functions'],
        fn ($a, $an, $b, $bn, $bridge) => compare_function($m, "fn:{$a['name']}", $a, $an, $b, $bn, $bridge));
    compare_table($m, 'class', $stub['classes'], $runtime['classes'], $defs['classes'],
        fn ($a, $an, $b, $bn, $bridge) => compare_class($m, $a, $an, $b, $bn, $bridge));
    $wrap = fn (array $c) => array_combine(array_keys($c), array_map(
        fn ($k, $v) => ['name' => $k, 'value' => $v], array_keys($c), $c));
    compare_table($m, 'const', $wrap($stub['constants']), $wrap($runtime['constants']), $wrap($defs['constants']),
        function ($a, $an, $b, $bn, $bridge) use ($m) {
            if (!same_literal($a['value'], $b['value'])) {
                $pre = $bridge ? 'bridge.' : '';
                $m->add("const:{$a['name']} {$pre}value", "$an {$a['value']}, $bn {$b['value']}");
            }
        });

    $file = basename($exceptionsPath);
    // An exception names the difference, not only where it is: once either
    // side changes, the line stops matching and the new difference shows.
    foreach (load_exceptions($exceptionsPath) as [$line, $id, $detail, $reason]) {
        if ($reason === null) {
            $m->raw[] = "$file:$line needs <id> -- <detail> -- <reason>";
        } elseif (($m->byId[$id] ?? null) === $detail) {
            unset($m->byId[$id]);
        } else {
            $m->raw[] = "$file:$line $id matched nothing";
        }
    }

    $lines = $m->raw;
    foreach ($m->byId as $id => $detail) {
        $lines[] = "$id -- $detail";
    }
    sort($lines, SORT_STRING);
    foreach ($lines as $line) {
        echo $line, "\n";
    }
    fwrite(STDERR, 'stub-check: ' . count($lines) . " mismatches\n");
    return $lines === [] ? 0 : 1;
}

exit(main($argv));
