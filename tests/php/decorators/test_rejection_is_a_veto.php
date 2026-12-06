<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('rejection_is_a_veto', 'decorators');

// A refused call runs none of the decorated function's body: not its first
// statement, not its own catch or finally. The caller gets the refusal. The
// call is refused when before() throws, when a decorator's constructor throws,
// when a Rust decorator rejects it, and when before() throws and the cleanup
// after() of a decorator outside it throws too. The decorators whose before()
// ran get after() as cleanup; the one that refused does not.

final class VetoLog
{
    public static array $log = [];
}

#[\Attribute(\Attribute::TARGET_FUNCTION | \Attribute::IS_REPEATABLE)]
class VetoProbe implements \OxPHP\Decorator\AttributeInterface
{
    public function __construct(
        public string $tag = 'p',
        public bool $refuse = false,
        public bool $throwInAfter = false,
    ) {
    }

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        VetoLog::$log[] = "before:{$this->tag}";
        if ($this->refuse) {
            throw new \OxPHP\Decorator\RejectedException("refused by {$this->tag}");
        }
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        VetoLog::$log[] = "after:{$this->tag}";
        if ($this->throwInAfter) {
            throw new \LogicException("thrown by after() of {$this->tag}");
        }
    }
}

oxphp_register_decorator(VetoProbe::class);

#[VetoProbe('outer')]
#[VetoProbe('inner', refuse: true)]
function veto_plain(int $x): string
{
    VetoLog::$log[] = 'body';
    return "ran {$x}";
}

#[VetoProbe('outer')]
#[VetoProbe('inner', refuse: true)]
function veto_own_try(int $x): string
{
    try {
        VetoLog::$log[] = 'body';
        return "ran {$x}";
    } catch (\Throwable $e) {
        VetoLog::$log[] = 'own-catch';
        return 'swallowed';
    } finally {
        VetoLog::$log[] = 'own-finally';
    }
}

// The constructor of VetoProbe has no parameter `nope`.
#[VetoProbe('outer')]
#[VetoProbe(nope: 'x')]
function veto_constructor_throws(int $x): string
{
    VetoLog::$log[] = 'body';
    return "ran {$x}";
}

#[VetoProbe('outer', throwInAfter: true)]
#[VetoProbe('inner', refuse: true)]
function veto_cleanup_throws(int $x): string
{
    VetoLog::$log[] = 'body';
    return "ran {$x}";
}

#[VetoProbe('outer')]
#[\OxPHP\Test\Mark('reject-by-rust')]
function veto_rust(int $x): string
{
    VetoLog::$log[] = 'body';
    return "ran {$x}";
}

function veto_call(callable $fn): array
{
    VetoLog::$log = [];
    $result = null;
    $caught = null;
    try {
        $result = $fn(1);
    } catch (\Throwable $e) {
        $caught = $e;
    }
    return [$result, $caught, VetoLog::$log];
}

[$result, $caught, $log] = veto_call('veto_plain');
$t->assertNull('before() refusal: nothing returned', $result);
$t->assertSame('before() refusal: the caller gets it', $caught?->getMessage(), 'refused by inner');
$t->assertSame('before() refusal: no statement of the body ran', $log, ['before:outer', 'before:inner', 'after:outer']);

[$result, $caught, $log] = veto_call('veto_own_try');
$t->assertSame('refusal skips the body\'s own catch', $caught?->getMessage(), 'refused by inner');
$t->assertSame(
    'refusal runs neither the body\'s try, nor its catch, nor its finally',
    $log,
    ['before:outer', 'before:inner', 'after:outer']
);

[$result, $caught, $log] = veto_call('veto_constructor_throws');
$t->assertInstanceOf('constructor refusal: the caller gets the constructor\'s error', $caught, \Error::class);
$t->assertContains('constructor refusal: it names the unknown parameter', $caught?->getMessage() ?? '', 'nope');
$t->assertSame('constructor refusal: no statement of the body ran', $log, ['before:outer', 'after:outer']);

[$result, $caught, $log] = veto_call('veto_cleanup_throws');
$t->assertSame('cleanup that throws: the caller gets the refusal', $caught?->getMessage(), 'refused by inner');
$t->assertSame('cleanup that throws: no statement of the body ran', $log, ['before:outer', 'before:inner', 'after:outer']);

\OxPHP\Test\decorator_labels();
[$result, $caught, $log] = veto_call('veto_rust');
$t->assertInstanceOf('Rust refusal: the caller gets a RejectedException', $caught, \OxPHP\Decorator\RejectedException::class);
$t->assertSame('Rust refusal: no statement of the body ran, no PHP decorator ran', $log, []);
$t->assertSame('Rust refusal: the Rust decorator began', \OxPHP\Test\decorator_labels(), 'reject-by-rust');

// A call made through zend_call_function() — ReflectionFunction::invoke() here —
// enters the function through execute_ex(), which reads the frame's opline
// after the decorators' begin. A function without parameters starts inside its
// own try: it is refused before that try all the same, also when a cleanup
// after() throws.
#[VetoProbe('outer', throwInAfter: true)]
#[VetoProbe('inner', refuse: true)]
function veto_no_params_own_try(): string
{
    try {
        VetoLog::$log[] = 'body';
        return 'ran';
    } catch (\Throwable $e) {
        VetoLog::$log[] = 'own-catch';
        return 'swallowed';
    } finally {
        VetoLog::$log[] = 'own-finally';
    }
}

[$result, $caught, $log] = veto_call(fn (int $x) => (new \ReflectionFunction('veto_no_params_own_try'))->invoke());
$t->assertSame('refusal through zend_call_function(): the caller gets it', $caught?->getMessage(), 'refused by inner');
$t->assertSame(
    'refusal through zend_call_function(): no statement of the body ran',
    $log,
    ['before:outer', 'before:inner', 'after:outer']
);

// Each resume of a generator is a call. The first one refused stops before
// the body's first statement; one refused later gets the exception at the
// yield the generator is paused at, where a try around that yield can catch it.
#[\Attribute(\Attribute::TARGET_FUNCTION)]
final class VetoSecondResume implements \OxPHP\Decorator\AttributeInterface
{
    public static int $resumes = 0;

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        if (++self::$resumes === 2) {
            throw new \OxPHP\Decorator\RejectedException('refused at resume 2');
        }
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        VetoLog::$log[] = 'after';
    }
}

oxphp_register_decorator(VetoSecondResume::class);

#[VetoProbe('gen', refuse: true)]
function veto_generator(): \Generator
{
    VetoLog::$log[] = 'body';
    yield 1;
}

#[VetoSecondResume]
function veto_generator_at_yield(): \Generator
{
    try {
        VetoLog::$log[] = 'first';
        yield 1;
        VetoLog::$log[] = 'past-yield';
    } catch (\Throwable $e) {
        VetoLog::$log[] = 'caught:' . $e->getMessage();
    }
}

[, $caught, $log] = veto_call(fn (int $x) => iterator_to_array(veto_generator()));
$t->assertSame('generator refused on its first resume: the caller gets it', $caught?->getMessage(), 'refused by gen');
$t->assertSame('generator refused on its first resume: no statement ran', $log, ['before:gen']);

VetoLog::$log = [];
$gen = veto_generator_at_yield();
$gen->current();
$gen->next();
$t->assertSame(
    'generator refused at a yield: the refusal arrives at that yield',
    VetoLog::$log,
    ['first', 'after', 'caught:refused at resume 2']
);
$t->assertFalse('generator refused at a yield: it went on to its end', $gen->valid());

// A refused call leaves the caller's frame able to go on: the same call again
// is refused again, and an undecorated one runs.
$outcomes = [];
for ($i = 0; $i < 3; $i++) {
    [, $caught] = veto_call('veto_own_try');
    $outcomes[] = $caught?->getMessage();
}
$t->assertSame('a refusal repeats call after call', $outcomes, ['refused by inner', 'refused by inner', 'refused by inner']);

$t->done();
