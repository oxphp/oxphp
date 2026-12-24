<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('after_does_not_reach_the_result', 'decorators');

// after() runs before the caller has the result, and can change the variables
// the function returned from: the caller gets what the function returned, which
// is also what getResult() reports.
// No return types: checking one makes PHP copy the value first.

#[\Attribute(\Attribute::TARGET_ALL)]
class ResultProbe implements \OxPHP\Decorator\AttributeInterface
{
    public static ?\Closure $inAfter = null;
    public static mixed $result = null;

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$result = $ctx->hasResult() ? $ctx->getResult() : 'none';
        if (self::$inAfter !== null) {
            (self::$inAfter)();
        }
    }
}

oxphp_register_decorator(ResultProbe::class);

$GLOBALS['result_probe_n'] = 1;
$change = static function (): void {
    $GLOBALS['result_probe_n'] = 'changed';
};
$run = static function (string $name, \Closure $call, mixed $want) use ($t, $change): void {
    $GLOBALS['result_probe_n'] = 1;
    ResultProbe::$inAfter = $change;
    try {
        $got = $call();
    } finally {
        ResultProbe::$inAfter = null;
    }
    $t->assertSame("{$name}: result", $got, $want);
    $t->assertSame("{$name}: getResult()", ResultProbe::$result, $want);
    $t->assertSame("{$name}: after() changed the variable", $GLOBALS['result_probe_n'], 'changed');
};

#[ResultProbe]
function result_global()
{
    global $result_probe_n;
    return $result_probe_n;
}
$run('global variable', result_global(...), 1);

#[ResultProbe]
function result_parameter(int|string &$n)
{
    return $n;
}
$run('parameter by reference', static fn() => result_parameter($GLOBALS['result_probe_n']), 1);

function &result_reference()
{
    global $result_probe_n;
    return $result_probe_n;
}

#[ResultProbe]
function result_of_a_call()
{
    return result_reference();
}
$run('result of a function that returns by reference', result_of_a_call(...), 1);

#[ResultProbe]
function result_of_a_silenced_call()
{
    return @result_reference();
}
$run('silenced call', result_of_a_silenced_call(...), 1);

if (PHP_VERSION_ID >= 80500) {
    eval('function &result_reference_of(int $_) { return result_reference(); }
        #[ResultProbe]
        function result_of_a_pipe() { return 0 |> result_reference_of(...); }');
    $run('pipe', result_of_a_pipe(...), 1);
}

#[ResultProbe]
function result_of_a_reference_assignment()
{
    return $n = &$GLOBALS['result_probe_n'];
}
$run('assignment by reference', result_of_a_reference_assignment(...), 1);

#[ResultProbe]
function result_generator(): \Generator
{
    global $result_probe_n;
    return $result_probe_n;
    yield;
}
$run('return of a generator', static function () {
    $g = result_generator();
    $g->rewind();
    return $g->getReturn();
}, 1);

#[ResultProbe]
function result_key(): \Generator
{
    global $result_probe_n;
    yield $result_probe_n => 1;
}
$run('key of a yield', static fn() => result_key()->key(), 1);

class ResultHook
{
    public mixed $n {
        #[ResultProbe]
        get {
            global $result_probe_n;
            return $result_probe_n;
        }
    }
}
$run('property hook', static fn() => (new ResultHook())->n, 1);

// Another request's call of the function, while after() waits, changes a static
// variable the same way.
#[ResultProbe]
function result_next_id()
{
    static $id = 0;
    $id++;
    return $id;
}
$nested = null;
ResultProbe::$inAfter = static function () use (&$nested): void {
    ResultProbe::$inAfter = null;
    $nested = result_next_id();
};
$outer = result_next_id();
$t->assertSame('static variable: two calls, two ids', [$outer, $nested], [1, 2]);

$undefined = [];
set_error_handler(static function (int $no, string $message) use (&$undefined): bool {
    $undefined[] = $message;
    return true;
});
#[ResultProbe]
function result_undefined()
{
    return $missing;
}
$t->assertSame('undefined variable: result', result_undefined(), null);
$t->assertSame('undefined variable: one warning', $undefined, ['Undefined variable $missing']);
restore_error_handler();

#[ResultProbe]
function result_nullsafe(?\ArrayObject $o)
{
    return $o?->getIterator()->count();
}
$t->assertSame('?-> on null', result_nullsafe(null), null);
$t->assertSame('?-> on an object', result_nullsafe(new \ArrayObject([1, 2])), 2);

// ── A backtrace taken in after() ──

// It holds the arguments of the calls on the stack, and with them whatever keeps
// the call open. Letting go of it in another call must not end that one.
#[\Attribute(\Attribute::TARGET_FUNCTION)]
class TraceKeeper implements \OxPHP\Decorator\AttributeInterface
{
    public static ?array $trace = null;
    public static bool $keep = true;
    public static array $log = [];

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = $ctx->hasResult() ? $ctx->getResult() : 'none';
        if (self::$keep) {
            self::$trace = debug_backtrace();
        }
    }
}
oxphp_register_decorator(TraceKeeper::class);

#[TraceKeeper]
function trace_release(): int
{
    TraceKeeper::$trace = null;
    TraceKeeper::$log[] = 'body';
    return 5;
}

$byValue = #[TraceKeeper] fn() => 1;
$array = [1];
$byReference = #[TraceKeeper] fn&() => $array[0];
foreach (['arrow function' => $byValue, 'arrow function returning by reference' => $byReference] as $name => $arrow) {
    TraceKeeper::$log = [];
    TraceKeeper::$keep = true;
    $arrow();
    TraceKeeper::$keep = false;
    trace_release();
    $t->assertSame("{$name}: its backtrace ends no other call", TraceKeeper::$log, [1, 'body', 5]);
}

$t->done();
