<?php

declare(strict_types=1);

// The instance of a decorator of code that has been freed is destroyed the next
// time a decorator instance is created. An exit() in its destructor ends the
// request there, as it would anywhere else.

ini_set('display_errors', '0');

$t = null;
register_shutdown_function(static function () use (&$t): void {
    $t->assertSame(
        'the destructor ran, and nothing after it did',
        DroppedInstanceExit::$log,
        ['destructed']
    );
    $t->done();
});

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('exit_in_the_destructor_of_a_dropped_instance', 'decorators');

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class DroppedInstanceExit implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];
    public static bool $armed = false;

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function __destruct()
    {
        if (self::$armed) {
            self::$log[] = 'destructed';
            exit();
        }
    }
}

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class DroppedInstanceNext implements \OxPHP\Decorator\AttributeInterface
{
    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        DroppedInstanceExit::$log[] = 'next before';
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

oxphp_register_decorator(DroppedInstanceExit::class);
oxphp_register_decorator(DroppedInstanceNext::class);

// Code from eval() is freed with the last closure made from it.
$closure = eval('return #[DroppedInstanceExit] static function (): void {};');
$closure();
unset($closure);

DroppedInstanceExit::$armed = true;

#[DroppedInstanceNext]
function dropped_instance_next(): void
{
    DroppedInstanceExit::$log[] = 'next body';
}

dropped_instance_next();
DroppedInstanceExit::$log[] = 'continued';
