<?php

declare(strict_types=1);

// An object after() puts into its Context is destroyed with it, once the last
// after() has run. An exit() in its destructor ends the request there, also when
// the decorated function threw and the exception is on its way to the caller.

ini_set('display_errors', '0');

$t = null;
register_shutdown_function(static function () use (&$t): void {
    $t->assertSame(
        'the destructor ran, and nothing after it did',
        ExitingInContext::$log,
        ['body', 'after', 'destructed']
    );
    $t->done();
});

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('exit_in_the_destructor_of_what_after_left_in_the_context', 'decorators');

final class ExitingInContext
{
    public static array $log = [];

    public function __destruct()
    {
        self::$log[] = 'destructed';
        exit();
    }
}

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class LeavesAnObjectInContext implements \OxPHP\Decorator\AttributeInterface
{
    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        ExitingInContext::$log[] = 'after';
        $ctx->target = new ExitingInContext();
    }
}

oxphp_register_decorator(LeavesAnObjectInContext::class);

#[LeavesAnObjectInContext]
function exit_in_context_throws(): void
{
    ExitingInContext::$log[] = 'body';
    throw new \RuntimeException('from the function');
}

try {
    exit_in_context_throws();
} catch (\RuntimeException) {
    ExitingInContext::$log[] = 'caught';
}
ExitingInContext::$log[] = 'continued';
