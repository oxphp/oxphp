<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('every_kind_of_function', 'decorators');

// A decorated call is made part of the function's body when PHP compiles it, and
// each kind of body takes it in its own way. Every one must report the call's
// arguments and result, and behave as it does without a decorator.

#[\Attribute(\Attribute::TARGET_ALL)]
class KindProbe implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];
    public static ?\Closure $inAfter = null;

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = ['before', $ctx->getParams()];
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = $ctx->hasResult() ? ['after', $ctx->getResult()] : ['after'];
        if (self::$inAfter !== null) {
            (self::$inAfter)();
        }
    }
}

oxphp_register_decorator(KindProbe::class);

/** What the decorator saw since the last call, in short: `b(1,2) a=3`. */
function kind_log(): string
{
    $out = [];
    foreach (KindProbe::$log as $e) {
        $out[] = $e[0] === 'body' ? 'body' : ($e[0] === 'before'
            ? 'b(' . implode(',', array_map('json_encode', $e[1])) . ')'
            : 'a' . (array_key_exists(1, $e) ? '=' . json_encode($e[1]) : ''));
    }
    KindProbe::$log = [];
    return implode(' ', $out);
}

$check = static function (string $name, mixed $got, mixed $want, string $log) use ($t): void {
    $t->assertSame("{$name}: result", $got, $want);
    $t->assertSame("{$name}: decorator", kind_log(), $log);
};

// ── Functions ──

#[KindProbe]
function kind_sum(int $a, int $b = 2): int
{
    return $a + $b;
}
$check('function', kind_sum(1), 3, 'b(1) a=3');
$check('called by a callback', array_map('kind_sum', [5]), [7], 'b(5) a=7');

#[KindProbe]
function kind_void(): void
{
}
$check('empty body', kind_void(), null, 'b() a=null');

#[KindProbe]
function kind_no_branch(): void
{
    KindProbe::$log[] = ['body'];
}
$check('body with no branch', kind_no_branch(), null, 'b() body a=null');

#[KindProbe]
function kind_paths(int $n): string
{
    foreach ([1, 2, 3] as $i) {
        try {
            if ($i === $n) {
                return "loop{$i}";
            }
        } finally {
            $GLOBALS['kind_finally'] = $i;
        }
    }
    switch ($n) {
        case 7:
            return 'seven';
        default:
            return 'end';
    }
}
$check('return in a loop and a try', kind_paths(2), 'loop2', 'b(2) a="loop2"');
$t->assertSame('its finally ran', $GLOBALS['kind_finally'], 2);
$check('return in a switch', kind_paths(7), 'seven', 'b(7) a="seven"');

#[KindProbe]
function kind_static(): int
{
    static $n = 0;
    return ++$n;
}
kind_static();
kind_log();
$check('static variable', kind_static(), 2, 'b() a=2');

#[KindProbe]
function kind_variadic(string $first, int ...$rest): int
{
    return count(func_get_args());
}
$check('variadic', kind_variadic('x', 1, 2), 3, 'b("x",1,2) a=3');

function kind_outer(): \Closure
{
    #[KindProbe]
    function kind_nested(int $x): int
    {
        return $x * 2;
    }
    return kind_nested(...);
}
$nested = kind_outer();
$check('nested declaration', $nested(4), 8, 'b(4) a=8');

// A body whose jumps were miscounted would be left with no decorator.
foreach ([
    'switch' => 'switch ($n) { case 1: $n++; break; case 2: $n = 9; }',
    'for' => 'for (;;) { $n++; break; }',
    'foreach' => 'foreach ([1, 2] as $i) { $n++; break; }',
    'while' => 'while (true) { $n++; break; }',
    'do while' => 'do { $n++; if ($n < 9) { break; } } while (true);',
    'two levels' => 'while (true) { switch ($n) { case 1: $n++; break 2; } }',
    'continue two levels' => 'foreach ([1, 1] as $i) { switch ($i) { case 1: $n += 0.5; continue 2; } $n = 9; } $n = (int) $n;',
] as $name => $code) {
    $f = eval("return #[KindProbe] function (\$n) { {$code} return \$n; };");
    $check("jump out of: {$name}", $f(1), 2, 'b(1) a=2');
}

// ── Closures and arrow functions ──

$by = 10;
$closure = #[KindProbe] function (int $x) use ($by): int {
    return $x + $by;
};
$check('closure', $closure(1), 11, 'b(1) a=11');

$arrow = #[KindProbe] fn(int $x): int => $x * $by;
$check('arrow function', $arrow(3), 30, 'b(3) a=30');

$throwing = #[KindProbe] fn() => throw new \LogicException('arrow');
$caught = '';
try {
    $throwing();
} catch (\LogicException $e) {
    $caught = $e->getMessage();
}
$check('arrow function that throws', $caught, 'arrow', 'b() a');

// The result is the one the caller gets: checked and converted by the return
// type. The code of an eval() is not under this file's strict_types.
$weak = eval('return #[KindProbe] fn(mixed $v): int => $v;');
$check('arrow function whose result is converted', $weak('5'), 5, 'b("5") a=5');
$check('arrow function returning an object as a string', (eval(
    'return #[KindProbe] fn(): string => new class { function __toString() { return "s"; } };'))(), 's', 'b() a="s"');

class KindTypes
{
    public function same(): \Closure
    {
        return #[KindProbe] fn(bool $same): static => $same ? $this : new self();
    }
}
class KindSubtypes extends KindTypes
{
}
$error = static function (\Closure $f): string {
    try {
        return 'returned ' . get_debug_type($f());
    } catch (\TypeError $e) {
        return preg_replace('/^.*\(\): /', '', $e->getMessage());
    }
};
$two = #[KindProbe] fn(mixed $v): (\Countable&\Traversable)|KindTypes|null => $v;
$same = (new KindSubtypes())->same();
foreach ([
    'a number for a string' => [#[KindProbe] fn(): string => 5,
        'Return value must be of type string, int returned', 'b() a'],
    'text for a number' => [static fn() => $weak('abc'),
        'Return value must be of type int, string returned', 'b("abc") a'],
    'a class in a union' => [static fn() => $two(new KindTypes()), 'returned KindTypes', 'b({}) a={}'],
    'an intersection in a union' => [static fn() => $two(new \ArrayObject()), 'returned ArrayObject', 'b({}) a={}'],
    'another class for a union' => [static fn() => $two(new \stdClass()),
        'Return value must be of type (Countable&Traversable)|KindTypes|null, stdClass returned', 'b({}) a'],
    'static' => [static fn() => $same(true), 'returned KindSubtypes', 'b(true) a={}'],
    'the parent for static' => [static fn() => $same(false),
        'Return value must be of type KindSubtypes, KindTypes returned', 'b(false) a'],
    'a return from never' => [#[KindProbe] fn(): never => strlen('x'),
        'never-returning function must not implicitly return', 'b() a'],
] as $name => [$f, $want, $log]) {
    $check("arrow function, {$name}", $error($f), $want, $log);
}

// ── References ──

class KindStore
{
    public array $items = ['a' => 1, 'b' => 2, 'c' => 3];

    #[KindProbe]
    public function &item(string $key): mixed
    {
        return $this->items[$key];
    }

    #[KindProbe]
    public function &typedItem(string $key): int
    {
        return $this->items[$key];
    }

    public function arrow(): \Closure
    {
        return #[KindProbe] fn&(string $key) => $this->items[$key];
    }
}
$store = new KindStore();
$ref = &$store->item('a');
$ref = 5;
$check('method returning by reference', $store->items['a'], 5, 'b("a") a=1');
unset($ref);

$ref = &$store->typedItem('c');
$ref = 8;
$check('method returning a typed value by reference', $store->items['c'], 8, 'b("c") a=3');
unset($ref);

// after() moves the array the result is a part of. An element no reference was
// taken of yet: one that is a reference already is found through the old array.
KindProbe::$inAfter = static function () use ($store): void {
    for ($i = 0; $i < 1000; $i++) {
        $store->items["k{$i}"] = str_repeat('x', 20);
    }
};
$ref = &$store->item('b');
KindProbe::$inAfter = null;
$ref = 6;
$check('and after() reallocates what it refers to', $store->items['b'], 6, 'b("b") a=2');
unset($ref);

$arrowRef = $store->arrow();
$ref = &$arrowRef('a');
$ref = 7;
$check('arrow function returning by reference', $store->items['a'], 7, 'b("a") a=5');
$count = '5';
$weakRef = eval('return #[KindProbe] fn &(array $of): int => $of[0];');
$ref = &$weakRef([&$count]);
$ref++;
// The logged argument holds the same reference: it reads as the variable is now.
$check('arrow function converting what it returns by reference', $count, 6, 'b([6]) a=5');
unset($ref);
unset($ref);

// ── Generators ──

#[KindProbe]
function kind_generator(int $n): \Generator
{
    $got = yield 'k' => $n;
    $got2 = yield $got;
    yield;
    return $got2;
}
$g = kind_generator(1);
$t->assertSame('generator: nothing runs before the first resume', kind_log(), '');
$check('generator: first resume', [$g->key(), $g->current()], ['k', 1], 'b(1) a=1');
$check('generator: send', $g->send('s'), 's', 'b(1) a="s"');
$check('generator: yield of nothing', $g->send('last'), null, 'b(1) a=null');
$g->next();
$check('generator: return', $g->getReturn(), 'last', 'b(1) a="last"');

$g = kind_generator(2);
$g->current();
kind_log();
unset($g);
$t->assertSame('generator destroyed while paused', kind_log(), '');

#[KindProbe]
function kind_delegating(): \Generator
{
    $r = yield from (static function () {
        yield 1;
        return 'inner';
    })();
    return $r;
}
$g = kind_delegating();
$check('yield from: keys and values pass through', iterator_to_array($g), [1], 'b() a b() a="inner"');
$t->assertSame('yield from: its result', $g->getReturn(), 'inner');

#[KindProbe]
function &kind_ref_generator(array &$items): \Generator
{
    foreach ($items as $k => &$v) {
        yield $k => $v;
    }
}
$items = ['x' => 1, 'y' => 2];
foreach (kind_ref_generator($items) as &$v) {
    $v *= 10;
}
unset($v);
$check('generator yielding by reference', $items, ['x' => 10, 'y' => 20],
    // The argument is one array, logged by reference.
    'b({"x":10,"y":20}) a=1 b({"x":10,"y":20}) a=2 b({"x":10,"y":20}) a=null');

#[KindProbe]
function &kind_ref_generator_of_nothing(): \Generator
{
    $got = yield;
    KindProbe::$log[] = ['after', $got];
}
$notices = [];
set_error_handler(static function (int $no, string $message) use (&$notices): bool {
    $notices[] = $message;
    return true;
});
$g = kind_ref_generator_of_nothing();
$check('generator yielding nothing by reference', $g->current(), null, 'b() a=null');
$g->send('s');
$t->assertSame('generator yielding nothing by reference: decorator', kind_log(), 'b() a="s" a=null');
$t->assertSame('and PHP reports nothing', $notices, []);
restore_error_handler();

$g = (#[KindProbe] fn() => yield 3)();
$check('arrow function that is a generator', $g->current(), 3, 'b() a=3');
unset($g);
$g = (#[KindProbe] fn(): \Generator => yield 3)();
$g->current();
$g->send('s');
$check('arrow function that is a generator with a type', $g->getReturn(), 's', 'b() a=3 b() a="s"');
unset($g);

// Only the call of the generator changes, not what a yield is to the code around it.
function kind_takes_reference(mixed &$v): mixed
{
    return $v;
}
#[KindProbe]
function kind_yield_argument(): \Generator
{
    return kind_takes_reference(yield 1);
}
$notices = [];
set_error_handler(static function (int $no, string $message) use (&$notices): bool {
    $notices[] = $message;
    return true;
});
$g = kind_yield_argument();
$g->current();
$g->send('s');
restore_error_handler();
$check('yield as an argument taken by reference', $g->getReturn(), 's', 'b() a=1 b() a="s"');
$t->assertSame('and PHP reports it', $notices, ['Only variables should be passed by reference']);

#[KindProbe]
function kind_catching(): \Generator
{
    try {
        yield 1;
    } catch (\LogicException) {
        KindProbe::$log[] = ['body'];
    }
    yield 2;
    yield 3;
}
$g = kind_catching();
$g->current();
kind_log();
$check('resumed by throw(): part of no call', $g->throw(new \LogicException()), 2, 'body');
$g->next();
$check('and the next resume is a call', $g->current(), 3, 'b() a=3');
unset($g);

#[KindProbe]
function kind_catching_from(bool $yields): \Generator
{
    yield 0;
    try {
        yield from (static function () {
            yield 1;
            throw new \LogicException();
        })();
    } catch (\LogicException) {
        KindProbe::$log[] = ['body'];
    }
    if ($yields) {
        yield 2;
    }
    return 'end';
}
$g = kind_catching_from(true);
$check('yield before a yield from', $g->current(), 0, 'b(true) a=0');
$g->next();
$check('yield from: no result, not the value yielded before it', $g->current(), 1, 'b(true) a');
$g->next();
$check('the source of a yield from throws: part of no call', $g->current(), 2, 'body');
$g->next();
$check('and the next resume is a call again', $g->getReturn(), 'end', 'b(true) a="end"');
$g = kind_catching_from(false);
$g->next();
kind_log();
$g->next();
$check('up to the end of the generator', $g->getReturn(), 'end', 'body');
unset($g);

// ── Classes ──

trait KindTrait
{
    public function fromTrait(): string
    {
        return static::class;
    }
}

#[KindProbe]
class KindClass
{
    use KindTrait;

    public string $short = '' {
        get => 'got ' . $this->short;
        set => trim($value);
    }

    public int $long = 1 {
        get {
            return $this->long + 1;
        }
        set(int $v) {
            $this->long = $v * 2;
        }
    }

    public function __construct(public readonly int $promoted = 4)
    {
    }

    public static function make(): static
    {
        return new static(9);
    }

    public function closure(): \Closure
    {
        return fn() => $this->promoted;
    }
}
class KindPlainUser
{
    use KindTrait;
}

$o = new KindClass();
$t->assertSame('class: constructor', kind_log(), 'b() a=null');
$check('class: method of a trait', $o->fromTrait(), 'KindClass', 'b() a="KindClass"');
$check('trait in a class with no decorators', (new KindPlainUser())->fromTrait(), 'KindPlainUser', '');
$o->short = '  v ';
$t->assertSame('class: short set hook', kind_log(), 'b("  v ") a=null');
$check('class: short get hook', $o->short, 'got v', 'b() a="got v"');
$o->long = 5;
$t->assertSame('class: long set hook', kind_log(), 'b(5) a=null');
$check('class: long get hook', $o->long, 11, 'b() a=11');
$check('class: closure of a method', $o->closure()(), 4, 'b() a={} b() a=4');
$t->assertSame('class: static method', KindClass::make()->promoted, 9);
kind_log();

$anonymous = new #[KindProbe] class {
    public function m(): int
    {
        return 1;
    }
};
$check('anonymous class', $anonymous->m(), 1, 'b() a=1');

// A closure is a method of the class it is declared in, not of one it is bound to.
#[\Attribute(\Attribute::TARGET_ALL)]
class KindOther
{
}
$bound = static fn(\Closure $f) => \Closure::bind($f, null, KindClass::class);
$check('closure bound to a class', $bound(static function () { return 1; })(), 1, '');
$check('with an attribute that is no decorator', $bound(#[KindOther] static function () { return 1; })(), 1, '');
$check('arrow function with one', $bound(#[KindOther] static fn() => 1)(), 1, '');
$check('with a decorator of its own', $bound(#[KindProbe] static function () { return 1; })(), 1, 'b() a=1');

// ── Errors keep their place ──

#[KindProbe]
function kind_recursive(int $n): int
{
    return $n === 0 ? 0 : 1 + kind_recursive($n - 1);
}
$check('recursion', kind_recursive(2), 2, 'b(2) b(1) b(0) a=0 a=1 a=2');

#[KindProbe]
function kind_wrong_return(): int
{
    return KindProbe::class;
}
$caught = '';
try {
    kind_wrong_return();
} catch (\TypeError $e) {
    $caught = $e->getMessage();
}
$check('a result of the wrong type', $caught,
    'kind_wrong_return(): Return value must be of type int, string returned', 'b() a');

// The parameters are received before the call begins for its decorators.
#[KindProbe]
function kind_wrong_argument(int $n): int
{
    return $n;
}
$caught = '';
try {
    kind_wrong_argument('x');
} catch (\TypeError $e) {
    $caught = 'TypeError';
}
$check('an argument of the wrong type', $caught, 'TypeError', '');

$t->done();
