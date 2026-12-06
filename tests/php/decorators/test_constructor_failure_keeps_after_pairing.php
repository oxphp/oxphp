<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('constructor_failure_keeps_after_pairing', 'decorators');

// A decorator whose class cannot be found is skipped, and only it: the ones
// after it in the chain still get after(), each its own. Needs the previous
// suite line, which registered PairingGhostDecorator in a request that declared
// it; this one does not declare it until its last case, and has no autoloader
// for it.

#[\Attribute(\Attribute::TARGET_FUNCTION | \Attribute::IS_REPEATABLE)]
class PairingProbe implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];

    public function __construct(public string $tag)
    {
    }

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = "before:{$this->tag}";
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = "after:{$this->tag}";
    }
}

oxphp_register_decorator(PairingProbe::class);

#[PairingProbe('first')]
#[PairingGhostDecorator]
#[PairingProbe('third')]
function pairing_target(int $x): int
{
    PairingProbe::$log[] = 'body';
    return $x;
}

$t->assertFalse('the ghost class is not declared here', class_exists('PairingGhostDecorator', false));
$t->assertSame('the call returns', pairing_target(7), 7);
$t->assertSame(
    'every decorator that ran before() gets its own after()',
    PairingProbe::$log,
    ['before:first', 'before:third', 'body', 'after:third', 'after:first']
);

// A class declared while the call that skipped it is running takes part in the
// calls that begin later, and the call that skipped it still gets no after()
// from it.
#[PairingProbe('outer')]
#[PairingGhostDecorator]
function pairing_declares_the_ghost(int $depth): int
{
    PairingProbe::$log[] = "body:{$depth}";
    if ($depth === 0) {
        eval('class PairingGhostDecorator implements \OxPHP\Decorator\AttributeInterface {
            public function before(\OxPHP\Decorator\Context $ctx): void { \PairingProbe::$log[] = "before:ghost"; }
            public function after(\OxPHP\Decorator\Context $ctx): void { \PairingProbe::$log[] = "after:ghost"; }
        }');
        return pairing_declares_the_ghost(1);
    }
    return $depth;
}

PairingProbe::$log = [];
$t->assertSame('the inner call returns', pairing_declares_the_ghost(0), 1);
$t->assertSame(
    'the ghost pairs with the inner call only',
    PairingProbe::$log,
    ['before:outer', 'body:0', 'before:outer', 'before:ghost', 'body:1', 'after:ghost', 'after:outer', 'after:outer']
);
$t->done();
