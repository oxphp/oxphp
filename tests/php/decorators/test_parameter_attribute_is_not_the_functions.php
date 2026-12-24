<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('parameter_attribute_is_not_the_functions', 'decorators');

// PHP keeps the attributes of a function's parameters in the function's own table.
// A decorator on a parameter decorates nothing, and is not counted among those of
// the function when their constructor arguments are looked up.

#[\Attribute(\Attribute::TARGET_ALL | \Attribute::IS_REPEATABLE)]
class ParamAttrProbe implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];

    public function __construct(private string $tag)
    {
    }

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = $this->tag;
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

oxphp_register_decorator(ParamAttrProbe::class);

function param_attr_only(#[ParamAttrProbe('param')] int $x): int
{
    return $x;
}

#[ParamAttrProbe('fn')]
function param_attr_both(#[ParamAttrProbe('param')] int $x): int
{
    return $x;
}

class ParamAttrPromoted
{
    public function __construct(#[ParamAttrProbe('promoted')] public int $x)
    {
    }
}

param_attr_only(1);
$t->assertSame('on a parameter only', ParamAttrProbe::$log, []);
ParamAttrProbe::$log = [];
param_attr_both(1);
$t->assertSame('on the function and on a parameter', ParamAttrProbe::$log, ['fn']);
ParamAttrProbe::$log = [];
new ParamAttrPromoted(1);
$t->assertSame('on a promoted parameter', ParamAttrProbe::$log, []);

$t->done();
