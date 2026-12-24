<?php

declare(strict_types=1);

#[\Attribute(\Attribute::TARGET_ALL)]
class HotProbe implements \OxPHP\Decorator\AttributeInterface
{
    public static mixed $result = null;

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$result = $ctx->hasResult() ? $ctx->getResult() : 'no result';
    }
}

#[HotProbe]
function hot_int($n)
{
    return $n * 3 + 1;
}

#[HotProbe]
function hot_typed_int(int $n): int
{
    return $n * 3 + 1;
}

#[HotProbe]
function hot_float($n)
{
    return $n * 0.5 + 1.25;
}

#[HotProbe]
function hot_masked(int $n): int
{
    return $n & 1023;
}

#[HotProbe]
function hot_typed_float(float $n): float
{
    return $n * 0.5;
}

#[HotProbe]
function hot_int_as_float(int $n): float
{
    return $n + 1;
}

#[HotProbe]
function hot_literal_as_float(int $n): float
{
    return 1;
}

#[HotProbe]
function hot_bool(int $n): bool
{
    return $n % 3 === 0;
}

#[HotProbe]
function hot_string(int $n): string
{
    return 'n' . $n;
}

#[HotProbe]
function hot_length(int $n): int
{
    return \strlen(str_repeat('x', $n % 7));
}

#[HotProbe]
function hot_finally(int $n): int
{
    try {
        return $n * 5;
    } finally {
        $n = 0;
    }
}

#[HotProbe]
function hot_class_constant(int $n): float
{
    return HotObject::RATIO;
}

#[HotProbe]
function hot_increment(int $n): int
{
    return ++$n;
}

$hot_arrow = #[HotProbe] fn(int $n): int => $n * 7 + 2;

#[HotProbe]
function &hot_by_reference(int $n)
{
    return $n * 11;
}

#[HotProbe]
function &hot_length_by_reference(int $n)
{
    return \strlen(str_repeat('x', $n % 5));
}

class HotObject
{
    public const RATIO = 1.5;

    public int $n = 0;

    public int $twice {
        #[HotProbe]
        get => $this->n * 2;
    }

    #[HotProbe]
    public function method(int $n): int
    {
        return $n - 1;
    }

    #[HotProbe]
    public function fluent(int $n): static
    {
        return $this;
    }
}

function hot_loop(int $times): int
{
    $wrong = 0;
    for ($i = 0; $i < $times; $i++) {
        $wrong += hot_int($i) === HotProbe::$result ? 0 : 1;
        $wrong += hot_float($i) === HotProbe::$result ? 0 : 1;
        $wrong += hot_masked($i) === HotProbe::$result ? 0 : 1;
        $wrong += hot_typed_int($i) === HotProbe::$result ? 0 : 1;
    }
    return $wrong;
}
