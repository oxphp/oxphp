<?php

declare(strict_types=1);

// A closure bound to a class scope gets a run-time cache of its own, and its
// decorators are resolved again each time it is bound. Registering a decorator
// class in between puts another decorator at the place a cached instance has:
// that instance is dropped, and its destructor makes a decorated call of its
// own. The instance made in its place is of the class the closure's attribute
// names, not of the one that call's decorator is.

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('class_mismatch_copies_the_class_name', 'decorators');

final class MismatchLog
{
    public static array $log = [];
}

// The two class names are as long as each other, so a name read from where the
// other one was written over it is read whole.
#[\Attribute(\Attribute::TARGET_FUNCTION)]
class MismatchFirst implements \OxPHP\Decorator\AttributeInterface
{
    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        // A closure's name carries its file and line: {closure:file:line}.
        MismatchLog::$log[] = 'first:' . preg_replace('/\{closure:[^}]*\}/', '{closure}', $ctx->target);
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class MismatchOther implements \OxPHP\Decorator\AttributeInterface
{
    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        MismatchLog::$log[] = 'other:' . $ctx->target;
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }
}

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class MismatchSecond implements \OxPHP\Decorator\AttributeInterface
{
    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        MismatchLog::$log[] = 'second';
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function __destruct()
    {
        mismatch_other();
    }
}

#[MismatchOther]
function mismatch_other(): void
{
}

final class MismatchScope
{
}

$fn = #[MismatchFirst] #[MismatchSecond] static function (): void {
    MismatchLog::$log[] = 'body';
};

oxphp_register_decorator(MismatchSecond::class);
oxphp_register_decorator(MismatchOther::class);

// MismatchFirst is not registered yet: MismatchSecond is the first decorator.
(\Closure::bind($fn, null, MismatchScope::class))();
$t->assertSame('the first binding has one decorator', MismatchLog::$log, ['second', 'body']);

MismatchLog::$log = [];
oxphp_register_decorator(MismatchFirst::class);
(\Closure::bind($fn, null, MismatchScope::class))();

$t->assertSame(
    'the instance dropped from the first place makes its call, then the first place gets its own decorator',
    MismatchLog::$log,
    ['other:mismatch_other', 'first:MismatchScope::{closure}', 'second', 'body']
);

$t->done();
