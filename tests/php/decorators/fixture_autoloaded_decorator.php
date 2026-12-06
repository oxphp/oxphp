<?php

declare(strict_types=1);

// Declared by the autoloader of test_decorator_class_autoloaded_by_a_decorated_call.php
// and, once, by test_decorator_class_autoload_register.php to register it.

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class AutoloadedTagDecorator implements \OxPHP\Decorator\AttributeInterface
{
    public static array $tags = [];

    public function __construct(public string $tag = 'default')
    {
    }

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$tags[] = $this->tag;
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}
