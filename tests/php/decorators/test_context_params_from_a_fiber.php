<?php

declare(strict_types=1);

// $ctx->getParams() reads the arguments of the call the Context was made for: in
// a Fiber its before() starts, under a decorated call of the Fiber's own, too. A
// Context kept past its call reads nothing, not the arguments of whatever call
// is running when it is asked.

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('context_params_from_a_fiber', 'decorators');

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class ParamsFromAFiber implements \OxPHP\Decorator\AttributeInterface
{
    public static array $seen = [];
    public static ?\OxPHP\Decorator\Context $kept = null;

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        $fiber = new \Fiber(static function () use ($ctx): void {
            params_from_a_fiber_inner(9, static function () use ($ctx): void {
                ParamsFromAFiber::$seen['in a fiber'] = $ctx->getParams();
            });
        });
        $fiber->start();
        self::$kept = $ctx;
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class ParamsFromAFiberInner implements \OxPHP\Decorator\AttributeInterface
{
    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class ParamsFromAKeptContext implements \OxPHP\Decorator\AttributeInterface
{
    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        ParamsFromAFiber::$seen['kept'] = ParamsFromAFiber::$kept->getParams();
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

oxphp_register_decorator(ParamsFromAFiber::class);
oxphp_register_decorator(ParamsFromAFiberInner::class);
oxphp_register_decorator(ParamsFromAKeptContext::class);

#[ParamsFromAFiberInner]
function params_from_a_fiber_inner(int $x, \Closure $read): void
{
    $read();
}

#[ParamsFromAFiber]
function params_from_a_fiber_outer(int $a, string $b): void
{
}

#[ParamsFromAKeptContext]
function params_from_a_kept_context(int $x): void
{
}

params_from_a_fiber_outer(1, 'two');
params_from_a_kept_context(7);

$t->assertSame('a Fiber started in before() reads the call\'s arguments', ParamsFromAFiber::$seen['in a fiber'] ?? null, [1, 'two']);
$t->assertSame('a Context kept past its call reads nothing', ParamsFromAFiber::$seen['kept'] ?? null, []);

$t->done();
