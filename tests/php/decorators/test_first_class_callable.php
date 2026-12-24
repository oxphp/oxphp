<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

use OxPHP\Test\Mark;

$t = new TestCase('first_class_callable', 'decorators');

// A closure made from a function (`f(...)`, `Closure::fromCallable()` once the
// function has been called) and the closure objects of one declaration are
// copies of the function that share its run-time cache, which is where the
// decision whether it is decorated is kept. Each copy must run the decorators of
// the function it was made from, whichever form is called first. The decorated
// bodies take a typed parameter so OPcache never inlines them.

#[\Attribute(\Attribute::TARGET_ALL)]
class FccProbe implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];
    public static array $built = [];

    public function __construct(public string $tag = '')
    {
        self::$built[] = $tag;
    }

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = $this->tag;
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

oxphp_register_decorator(FccProbe::class);

/** @return list<string> */
function fcc_drain(): array
{
    $log = FccProbe::$log;
    FccProbe::$log = [];
    return $log;
}

#[FccProbe('closure-first')]
function fcc_closure_first(int $x): int
{
    return $x;
}

#[FccProbe('direct-first')]
function fcc_direct_first(int $x): int
{
    return $x;
}

#[FccProbe('from-callable')]
function fcc_from_callable(int $x): int
{
    return $x;
}

#[FccProbe('first')]
function fcc_reused_first(int $x): int
{
    return $x;
}

#[FccProbe('second')]
function fcc_reused_second(int $x): int
{
    return $x;
}

#[Mark('m')]
function fcc_rust_decorated(int $x): int
{
    return $x;
}

trait FccTrait
{
    public function viaTrait(int $x): int
    {
        return $x;
    }
}

#[FccProbe('trait-one')]
class FccTraitUserOne
{
    use FccTrait;
}

#[FccProbe('trait-two')]
class FccTraitUserTwo
{
    use FccTrait;
}

$f = fcc_closure_first(...);
$f(1);
fcc_closure_first(1);
$t->assertSame('closure called first, then direct', fcc_drain(), ['closure-first', 'closure-first']);

fcc_direct_first(1);
$g = fcc_direct_first(...);
$g(1);
$t->assertSame('direct called first, then closure', fcc_drain(), ['direct-first', 'direct-first']);

fcc_from_callable(1);
$h = Closure::fromCallable('fcc_from_callable');
$h(1);
$t->assertSame('Closure::fromCallable after a direct call', fcc_drain(), ['from-callable', 'from-callable']);

for ($i = 0; $i < 3; $i++) {
    $c = #[FccProbe('loop')] function (int $x): int {
        return $x;
    };
    $c($i);
}
$t->assertSame('every closure object of one declaration', fcc_drain(), ['loop', 'loop', 'loop']);

// A copy that is freed must not leave its decorators to the next copy the
// allocator places at the same address.
$first = fcc_reused_first(...);
$first(1);
unset($first);
fcc_reused_second(1);
$second = fcc_reused_second(...);
$second(1);
$t->assertSame('a copy at a freed copy\'s address', fcc_drain(), ['first', 'second', 'second']);

OxPHP\Test\decorator_labels();
fcc_rust_decorated(1);
$r = fcc_rust_decorated(...);
$r(1);
$t->assertSame('Rust decorator on both forms', OxPHP\Test\decorator_labels(), 'm,m');

// A trait method is a separate copy in each class that uses it, with the same
// code and that class's own class-level decorators.
(new FccTraitUserOne())->viaTrait(1);
(new FccTraitUserTwo())->viaTrait(1);
$one = (new FccTraitUserOne())->viaTrait(...);
$one(1);
$two = (new FccTraitUserTwo())->viaTrait(...);
$two(1);
$t->assertSame('each class keeps its own decorators on a trait method', fcc_drain(), [
    'trait-one',
    'trait-two',
    'trait-one',
    'trait-two',
]);

// A function and the closures made from it share one decorator instance.
$t->assertSame('one instance per function and its closures', FccProbe::$built, [
    'closure-first',
    'direct-first',
    'from-callable',
    'loop',
    'first',
    'second',
    'trait-one',
    'trait-two',
]);

$t->done();
