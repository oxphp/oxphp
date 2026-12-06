<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('uninstantiable_decorator', 'decorators');

// A class that cannot be instantiated cannot be a decorator: registering an
// abstract class or an enum fails. A class registered under the same name in an
// earlier request but abstract in this one refuses the calls it decorates with
// the error PHP raises for the instantiation: the function does not run.
// None of them carries #[\Attribute]: PHP 8.5 refuses it on an abstract class
// or an enum, and an attribute is matched to its decorator by class name alone.

abstract class UninstantiableBase implements \OxPHP\Decorator\AttributeInterface
{
    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

enum UninstantiableEnum implements \OxPHP\Decorator\AttributeInterface
{
    case Only;

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

$warnings = [];
set_error_handler(static function (int $errno, string $message) use (&$warnings): bool {
    $warnings[] = $message;
    return true;
}, E_WARNING);
$t->assertFalse('an abstract class does not register', oxphp_register_decorator(UninstantiableBase::class));
$t->assertFalse('an enum does not register', oxphp_register_decorator(UninstantiableEnum::class));
restore_error_handler();
$t->assertCount('each refusal warns', $warnings, 2);
$t->assertContains('the warning says why', $warnings[0] ?? '', 'cannot be instantiated');

// Registered as a concrete class by test_constructor_failure_register.
abstract class UninstantiableLater implements \OxPHP\Decorator\AttributeInterface
{
    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

final class UninstantiableLog
{
    public static array $log = [];
}

#[UninstantiableLater]
function uninstantiable_target(int $x): int
{
    UninstantiableLog::$log[] = 'body';
    return $x;
}

$caught = null;
try {
    uninstantiable_target(1);
} catch (\Throwable $e) {
    $caught = $e;
}
$t->assertInstanceOf('the call is refused with the instantiation error', $caught, \Error::class);
$t->assertContains('the error names the abstract class', $caught?->getMessage() ?? '', 'UninstantiableLater');
$t->assertSame('the decorated function did not run', UninstantiableLog::$log, []);

$t->done();
