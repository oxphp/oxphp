<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('decorator_class_autoload_register', 'decorators');

// Registers AutoloadedTagDecorator for the next test, where it is not declared
// until its autoloader runs. The registry outlives the request; the class does
// not.

require __DIR__ . '/fixture_autoloaded_decorator.php';
$t->assertTrue('the decorator registers', oxphp_register_decorator(AutoloadedTagDecorator::class));
$t->done();
