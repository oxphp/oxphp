<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('mixed_chain_constructor_args', 'decorators');

// Each PHP decorator is constructed with the arguments of its own attribute:
// the n-th attribute of its class in its own scope (function or class), not
// the attribute at its position in the chain. They are passed as
// ReflectionAttribute::newInstance() passes them: named ones by name, `self::`
// meaning the decorated method's class. The decorated bodies take a
// typed parameter so OPcache never inlines them.

#[\Attribute(\Attribute::TARGET_ALL | \Attribute::IS_REPEATABLE)]
class ChainTagA implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];

    public function __construct(public string $tag = 'default')
    {
    }

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = "A[{$this->tag}]";
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

#[\Attribute(\Attribute::TARGET_ALL | \Attribute::IS_REPEATABLE)]
class ChainTagB implements \OxPHP\Decorator\AttributeInterface
{
    // Read instead of the decorated class's TAG if `self::` resolves here.
    public const TAG = 'from-decorator';

    public function __construct(public string $tag = 'default')
    {
    }

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        ChainTagA::$log[] = "B[{$this->tag}]";
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

#[\Attribute(\Attribute::TARGET_ALL)]
class ChainTagC implements \OxPHP\Decorator\AttributeInterface
{
    public function __construct(public string $first = 'f', public string $second = 's')
    {
    }

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        ChainTagA::$log[] = "C[{$this->first},{$this->second}]";
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

oxphp_register_decorator(ChainTagA::class);
oxphp_register_decorator(ChainTagB::class);
oxphp_register_decorator(ChainTagC::class);

#[ChainTagA('a1')]
#[ChainTagB('b1')]
function chain_two(int $x): int
{
    return $x;
}

#[ChainTagA('a1')]
#[ChainTagB('b1')]
#[ChainTagA('a2')]
function chain_three(int $x): int
{
    return $x;
}

#[ChainTagA('cls')]
class ChainClassOnly
{
    public function m(int $x): int
    {
        return $x;
    }
}

#[ChainTagB('cls')]
class ChainOwnAndClass
{
    #[ChainTagA('own')]
    public function m(int $x): int
    {
        return $x;
    }
}

#[ChainTagA('cls')]
class ChainSameClassBothScopes
{
    #[ChainTagA('own')]
    public function m(int $x): int
    {
        return $x;
    }
}

#[ChainTagC(second: 'y')]
function chain_named_alone(int $x): int
{
    return $x;
}

#[ChainTagA('a1')]
#[ChainTagC(second: 'x')]
function chain_named_second(int $x): int
{
    return $x;
}

class ChainSelfOnMethod
{
    #[ChainTagA('own')]
    #[ChainTagB(self::TAG)]
    public function m(int $x): int
    {
        return $x;
    }

    // Declared after the method, so the compiler cannot fold `self::TAG` in
    // the attribute above and it is evaluated when the decorator is built.
    public const TAG = 'from-class';
}

#[ChainTagB(self::TAG)]
class ChainSelfOnClass
{
    public const TAG = 'from-class';

    public function m(int $x): int
    {
        return $x;
    }
}

/** @return list<string> */
function chain_drain(): array
{
    $log = ChainTagA::$log;
    ChainTagA::$log = [];
    return $log;
}

chain_two(1);
$t->assertSame('second decorator of another class gets its own args', chain_drain(), ['A[a1]', 'B[b1]']);

chain_three(1);
$t->assertSame('second occurrence of a class after another class', chain_drain(), ['A[a1]', 'B[b1]', 'A[a2]']);

(new ChainClassOnly())->m(1);
$t->assertSame('class-level decorator on a method without attributes', chain_drain(), ['A[cls]']);

(new ChainOwnAndClass())->m(1);
$t->assertSame('method and class decorators of different classes', chain_drain(), ['A[own]', 'B[cls]']);

(new ChainSameClassBothScopes())->m(1);
$t->assertSame('same class on the method and on the class', chain_drain(), ['A[own]', 'A[cls]']);

chain_named_alone(1);
$t->assertSame('a named argument goes to its parameter', chain_drain(), ['C[f,y]']);

chain_named_second(1);
$t->assertSame('a named argument of a later decorator', chain_drain(), ['A[a1]', 'C[f,x]']);

(new ChainSelfOnMethod())->m(1);
$t->assertSame('self:: in a method attribute is the method\'s class', chain_drain(), ['A[own]', 'B[from-class]']);

(new ChainSelfOnClass())->m(1);
$t->assertSame('self:: in a class attribute is that class', chain_drain(), ['B[from-class]']);

$t->done();
