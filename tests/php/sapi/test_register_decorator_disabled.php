<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// This profile leaves DECORATORS_ENABLED unset. Then no observer runs PHP
// decorators, so registering one must fail loudly instead of returning true for
// an attribute that will never fire.

$t = new TestCase('register_decorator_disabled', 'sapi');

#[\Attribute(\Attribute::TARGET_FUNCTION)]
final class RegisterDecoratorDisabledProbe implements \OxPHP\Decorator\AttributeInterface
{
    public function before(\OxPHP\Decorator\Context $ctx): void {}

    public function after(\OxPHP\Decorator\Context $ctx): void {}
}

$thrown = null;
try {
    oxphp_register_decorator(RegisterDecoratorDisabledProbe::class);
} catch (\Error $e) {
    $thrown = $e;
}

$t->assertInstanceOf('registration throws Error', $thrown, \Error::class);
$t->assertContains('message names the setting', $thrown?->getMessage() ?? '', 'DECORATORS_ENABLED=true');

$t->done();
