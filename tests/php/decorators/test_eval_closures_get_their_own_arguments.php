<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('eval_closures_get_their_own_arguments', 'decorators');

// Code that is freed — eval()'d code, which OPcache does not keep — can be
// followed by new code at the same address. The decorator of the new code is
// built from the new code's attribute, not taken over from the freed one's. The
// instance of the freed code is let go of when the next instance is made, not
// kept for the rest of the request.

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class EvalTagDecorator implements \OxPHP\Decorator\AttributeInterface
{
    public static array $tags = [];
    public static array $destructed = [];

    public function __construct(public string $tag)
    {
    }

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$tags[] = $this->tag;
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function __destruct()
    {
        self::$destructed[] = $this->tag;
    }
}

oxphp_register_decorator(EvalTagDecorator::class);

for ($i = 0; $i < 4; $i++) {
    $c = eval('return #[EvalTagDecorator("tag' . $i . '")] function (int $x): int { return $x; };');
    $c(1);
    unset($c);
}

$t->assertSame(
    'each freed-and-replaced closure sees its own argument',
    EvalTagDecorator::$tags,
    ['tag0', 'tag1', 'tag2', 'tag3']
);
$t->assertSame(
    'the instances of the freed closures are let go of as the next ones are made',
    EvalTagDecorator::$destructed,
    ['tag0', 'tag1', 'tag2']
);
$t->done();
