<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('class_decorator_skips_included_file', 'decorators');

// A class decorator wraps the methods of its class, not the top-level code of
// a file one of them includes, nor code it evaluates.

#[\Attribute(\Attribute::TARGET_CLASS)]
class ClassScopeProbe implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = "before:{$ctx->target}";
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = "after:{$ctx->target}";
    }
}

oxphp_register_decorator(ClassScopeProbe::class);

#[ClassScopeProbe]
class ClassScopeView
{
    public function render(int $x): int
    {
        include __DIR__ . '/fixture_included_by_a_decorated_class.php';
        eval('ClassScopeProbe::$log[] = "evaluated";');
        return $x;
    }
}

$t->assertSame('the method returns', (new ClassScopeView())->render(3), 3);
$t->assertSame(
    'one before()/after() pair, around the method only',
    ClassScopeProbe::$log,
    ['before:ClassScopeView::render', 'included', 'evaluated', 'after:ClassScopeView::render']
);
$t->done();
