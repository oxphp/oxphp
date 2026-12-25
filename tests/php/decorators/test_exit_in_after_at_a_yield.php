<?php

declare(strict_types=1);

// An exit() in after() at a yield ends the request there, as anywhere: neither
// the generator's `finally` blocks nor its caller's code run.

ini_set('display_errors', '0');

$t = null;
register_shutdown_function(static function () use (&$t): void {
    $t->assertSame('nothing ran after the exit', ExitsAtYield::$log, ['body', 'after']);
    $t->done();
});

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('exit_in_after_at_a_yield', 'decorators');

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class ExitsAtYield implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = 'after';
        exit();
    }
}

oxphp_register_decorator(ExitsAtYield::class);

#[ExitsAtYield]
function exits_at_yield(): \Generator
{
    try {
        ExitsAtYield::$log[] = 'body';
        yield 1;
    } catch (\Throwable) {
        ExitsAtYield::$log[] = 'caught';
    } finally {
        ExitsAtYield::$log[] = 'finally';
    }
}

exits_at_yield()->current();
ExitsAtYield::$log[] = 'continued';
