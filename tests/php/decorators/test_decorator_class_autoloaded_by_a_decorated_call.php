<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('decorator_class_autoloaded_by_a_decorated_call', 'decorators');

// The autoloader that loads a decorator class makes a decorated call of its
// own. The decorator it loads is still built from its own attribute. Needs the
// previous suite line, which registered AutoloadedTagDecorator.

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class AutoloaderHelperDecorator implements \OxPHP\Decorator\AttributeInterface
{
    public static int $calls = 0;

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$calls++;
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

oxphp_register_decorator(AutoloaderHelperDecorator::class);

#[AutoloaderHelperDecorator]
function autoloader_helper(int $x): int
{
    return $x;
}

spl_autoload_register(static function (string $class): void {
    if ($class === 'AutoloadedTagDecorator') {
        autoloader_helper(1);
        require __DIR__ . '/fixture_autoloaded_decorator.php';
    }
});

#[AutoloadedTagDecorator('from-the-attribute')]
function autoload_tagged(int $x): int
{
    return $x;
}

$t->assertFalse('the decorator class is not loaded yet', class_exists('AutoloadedTagDecorator', false));
$t->assertSame('the call returns', autoload_tagged(5), 5);
$t->assertSame('the autoloader made its decorated call', AutoloaderHelperDecorator::$calls, 1);
$t->assertSame(
    'the autoloaded decorator got its attribute\'s argument',
    AutoloadedTagDecorator::$tags,
    ['from-the-attribute']
);
$t->done();
