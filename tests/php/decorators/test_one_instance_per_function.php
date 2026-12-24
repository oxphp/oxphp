<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('one_instance_per_function', 'decorators');

// A decorator's constructor is user code: it can throw, or call the function it is
// being built for, which then builds an instance of its own.

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class HalfBuilt implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];

    public function __construct()
    {
        throw new \InvalidArgumentException('from the constructor');
    }

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function __destruct()
    {
        self::$log[] = 'destructor';
        throw new \LogicException('from the destructor');
    }
}
oxphp_register_decorator(HalfBuilt::class);

#[HalfBuilt]
function half_built(): void
{
}

$caught = null;
try {
    half_built();
} catch (\Throwable $e) {
    $caught = $e->getMessage();
}
$t->assertSame('the caller gets what the constructor threw', $caught, 'from the constructor');
$t->assertSame('and no destructor runs', HalfBuilt::$log, []);

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class CallsItself implements \OxPHP\Decorator\AttributeInterface
{
    public static ?\Fiber $inner = null;
    public static bool $nested = false;
    public static array $log = [];

    public function __construct()
    {
        if (!self::$nested) {
            self::$nested = true;
            self::$inner = new \Fiber(static fn() => one_instance('inner'));
            self::$inner->start();
        }
    }

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[$ctx->getParams()[0]]['before'] = spl_object_id($this);
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[$ctx->getParams()[0]]['after'] = spl_object_id($this);
    }
}
oxphp_register_decorator(CallsItself::class);

#[CallsItself]
function one_instance(string $call): void
{
    if ($call === 'inner') {
        \Fiber::suspend();
    }
}

// The outer call's instance is under construction while the inner call builds,
// caches and uses one, and is still open when the outer call goes on.
one_instance('outer');
CallsItself::$inner->resume();
$log = CallsItself::$log;
$t->assertSame('before() and after() of the inner call are of one instance',
    $log['inner']['after'], $log['inner']['before']);
$t->assertSame('which the outer call uses too', $log['outer'], $log['inner']);

$t->done();
