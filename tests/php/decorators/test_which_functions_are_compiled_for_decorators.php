<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('which_functions_are_compiled_for_decorators', 'decorators');

// A function whose attributes are all PHP's own is left as it is written, however
// the file names them; one whose attribute can be a decorator is not. What tells
// them apart from outside: the message of a failed assert() is made from the
// code as it is compiled.
$t->assertSame('assertions are compiled', ini_get('zend.assertions') !== '-1', true);
ini_set('zend.assertions', '1');
ini_set('assert.exception', '1');

function which_is_left_alone(string $code): bool
{
    try {
        eval($code);
    } catch (\AssertionError $e) {
        return !str_contains($e->getMessage(), 'oxphp_decorator');
    }
    throw new \LogicException('the assertion held');
}

foreach ([
    'fully qualified' => ['', '\Deprecated', true],
    'fully qualified in a namespace' => ['namespace WhichA;', '\Deprecated', true],
    'no namespace' => ['', 'Deprecated', true],
    'no namespace, in another case' => ['', 'deprecated', true],
    'no namespace, other classes imported' => ['use Foo\Bar;', 'Deprecated', true],
    'imported' => ['namespace WhichB; use Deprecated;', 'Deprecated', true],
    'not imported' => ['namespace WhichC;', 'Deprecated', false],
    'a function of the name imported' => ['namespace WhichD; use function Foo\Deprecated;', 'Deprecated', false],
    'a function of the name imported, no namespace' => ['use function Foo\Deprecated;', 'Deprecated', true],
    'the name of another class' => ['use Foo\Deprecated;', 'Deprecated', false],
    'the name of another class, by an alias' => ['use Foo\Bar as Deprecated;', 'Deprecated', false],
    'the name of another class, in a group' => ['use Foo\{Bar, Deprecated};', 'Deprecated', false],
    'PHP 8.5\'s NoDiscard' => ['', 'NoDiscard', PHP_VERSION_ID >= 80500],
    'PHP 8.5\'s NoDiscard, fully qualified' => ['', '\NoDiscard', PHP_VERSION_ID >= 80500],
    'PHP 8.5\'s DelayedTargetValidation' => ['', 'DelayedTargetValidation', PHP_VERSION_ID >= 80500],
    'not an attribute of PHP' => ['', 'WhichOther', false],
    'one of PHP and one not' => ['', 'Deprecated, WhichOther', false],
] as $name => [$header, $attribute, $want]) {
    $code = "{$header} \\assert(!#[{$attribute}] function () { return \$x; });";
    $t->assertSame($name, which_is_left_alone($code), $want);
}

// A name imported in one namespace of a file means something else in the next.
$t->assertSame('two namespaces in a file', which_is_left_alone(
    'namespace WhichE { use Deprecated; }
    namespace WhichF { \assert(!#[Deprecated] function () { return $x; }); }'), false);

// Where PHP has no class of the name, an application can give it to a decorator.
foreach (PHP_VERSION_ID < 80500 ? ['NoDiscard', 'DelayedTargetValidation'] : [] as $name) {
    eval("#[Attribute(Attribute::TARGET_FUNCTION)]
    final class {$name} implements OxPHP\\Decorator\\AttributeInterface
    {
        public function before(OxPHP\\Decorator\\Context \$ctx): void
        {
            throw new DomainException('refused');
        }

        public function after(OxPHP\\Decorator\\Context \$ctx): void {}
    }");
    oxphp_register_decorator($name);
    $call = eval("return #[{$name}] static fn(): string => 'ran';");
    try {
        $got = $call();
    } catch (\DomainException $e) {
        $got = $e->getMessage();
    }
    $t->assertSame("a decorator named {$name}", $got, 'refused');
}

$t->done();
