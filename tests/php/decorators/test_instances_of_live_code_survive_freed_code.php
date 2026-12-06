<?php

declare(strict_types=1);

// Once decorated code is freed, the next decorator instance the thread creates
// drops the instances that code left. Those of code still alive stay: each
// constructor runs once.

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('instances_of_live_code_survive_freed_code', 'decorators');

#[\Attribute(\Attribute::TARGET_FUNCTION)]
final class SurvivesFreedCode implements \OxPHP\Decorator\AttributeInterface
{
    public static array $constructed = [];

    public function __construct(public readonly string $tag)
    {
        self::$constructed[] = $tag;
    }

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

oxphp_register_decorator(SurvivesFreedCode::class);

#[SurvivesFreedCode('live')]
function survives_freed_code_live(): void
{
}

#[SurvivesFreedCode('next')]
function survives_freed_code_next(): void
{
}

survives_freed_code_live();

// eval() code, which OPcache does not keep: freed with the closure.
$freed = eval("return #[SurvivesFreedCode('freed')] static function (): void {};");
$freed();
unset($freed);

survives_freed_code_next();
survives_freed_code_live();

$t->assertSame('each decorator was constructed once', SurvivesFreedCode::$constructed, ['live', 'freed', 'next']);

$t->done();
