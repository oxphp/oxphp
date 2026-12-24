<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('context_params_extra_and_unset', 'decorators');

// getParams() gives the arguments of the call as func_get_args() does: those past
// the declared parameters too, which PHP keeps apart from the rest, and null for a
// parameter the body has unset.

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class ExtraParamsProbe implements \OxPHP\Decorator\AttributeInterface
{
    public static array $seen = [];

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$seen[] = $ctx->getParams();
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$seen[] = $ctx->getParams();
    }
}

oxphp_register_decorator(ExtraParamsProbe::class);

#[ExtraParamsProbe]
function extra_params(string $a)
{
    $local1 = 'l1';
    $local2 = 'l2' . $a;
    return [$local1, $local2];
}
extra_params('a', 'extra1', 'extra2');
$t->assertSame('extra arguments', ExtraParamsProbe::$seen, [['a', 'extra1', 'extra2'], ['a', 'extra1', 'extra2']]);

ExtraParamsProbe::$seen = [];
#[ExtraParamsProbe]
function unset_param(string $a, string $b)
{
    unset($a);
    return $b;
}
unset_param('a', 'b');
$t->assertSame('an unset parameter', ExtraParamsProbe::$seen, [['a', 'b'], [null, 'b']]);

$t->done();
