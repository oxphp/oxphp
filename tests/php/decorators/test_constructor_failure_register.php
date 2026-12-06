<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('constructor_failure_register', 'decorators');

// Registers decorator classes that the next tests do not declare, or declare
// otherwise: there the class of an attribute registered as a decorator cannot
// be found, or cannot be instantiated. The registry outlives the request; the
// class does not.

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class PairingGhostDecorator implements \OxPHP\Decorator\AttributeInterface
{
    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class UninstantiableLater implements \OxPHP\Decorator\AttributeInterface
{
    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

$t->assertTrue('the decorator registers', oxphp_register_decorator(PairingGhostDecorator::class));
$t->assertTrue('the decorator declared abstract later registers', oxphp_register_decorator(UninstantiableLater::class));
$t->done();
