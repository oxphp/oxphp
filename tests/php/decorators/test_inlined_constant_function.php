<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('inlined_constant_function', 'decorators');

// OPcache's optimizer replaces a call with the callee's value when the callee's
// body is a single `return` of a constant (or empty) and the compiler knows the
// callee: here a function or a static method declared in this file, and a
// private method called on `$this`. Bit 0x8000 of opcache.optimization_level
// ("inline functions") enables it; the call is then gone and no observer sees
// it. The server's default level clears that bit, and this suite runs with no
// level of its own.

#[\Attribute(\Attribute::TARGET_FUNCTION | \Attribute::TARGET_METHOD)]
class InlineProbe implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = $ctx->target;
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

oxphp_register_decorator(InlineProbe::class);

#[InlineProbe]
function inline_probe_trivial()
{
    return 42;
}

#[InlineProbe]
function inline_probe_typed(): int
{
    return 42;
}

#[InlineProbe]
function inline_probe_null_return()
{
    return;
}

#[InlineProbe]
function inline_probe_empty_body()
{
}

final class InlineProbeHolder
{
    public function run(): int
    {
        return $this->constant();
    }

    #[InlineProbe]
    private function constant(): int
    {
        return 7;
    }

    #[InlineProbe]
    public static function staticConstant(): string
    {
        return 'static';
    }
}

// Premises: the script went through the optimizer, and the optimizer ran the
// pass that does the inlining. Without them every assertion below would pass
// with the defect in place.
$status = opcache_get_status(false);
$t->assertTrue('OPcache is enabled', is_array($status) && ($status['opcache_enabled'] ?? false) === true);
$t->assertTrue('this script is cached', opcache_is_script_cached(__FILE__));
$level = opcache_get_configuration()['directives']['opcache.optimization_level'];
$t->assertTrue('optimizer pass 4 (function calls) is on', ($level & 0x8) !== 0);
$t->assertSame('inlining (0x8000) is off', $level & 0x8000, 0);

$values = [
    inline_probe_trivial(),
    inline_probe_typed(),
    inline_probe_null_return(),
    inline_probe_empty_body(),
    (new InlineProbeHolder())->run(),
    InlineProbeHolder::staticConstant(),
];

$t->assertSame('calls return their values', $values, [42, 42, null, null, 7, 'static']);
$t->assertSame('the decorator ran on every call', InlineProbe::$log, [
    'inline_probe_trivial',
    'inline_probe_typed',
    'inline_probe_null_return',
    'inline_probe_empty_body',
    'InlineProbeHolder::constant',
    'InlineProbeHolder::staticConstant',
]);

$t->done();
