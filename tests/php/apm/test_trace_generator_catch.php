<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// What a #[Trace] generator runs after an exception it caught at a yield is
// part of no call, so it has no span; the resume after that has one again.

$t = new TestCase('trace_generator_catch', 'apm');

$inSpan = static fn(): bool => oxphp_apm_span_id() !== '';

#[OxPHP\Apm\Trace]
function trace_catching(iterable $source, Closure $inSpan): Generator
{
    $seen = ['start' => $inSpan()];
    try {
        yield from $source;
    } catch (LogicException) {
        $seen['catch'] = $inSpan();
        yield 'caught';
    }
    $seen['next'] = $inSpan();
    return $seen;
}

$want = ['start' => true, 'catch' => false, 'next' => true];

$g = trace_catching((static function () {
    yield 1;
    throw new LogicException();
})(), $inSpan);
$g->current();
$t->assertFalse('no span while the generator is paused', $inSpan());
$g->next();
$t->assertSame('the source of a yield from throws', $g->current(), 'caught');
$t->assertFalse('no span left open', $inSpan());
$g->next();
$t->assertSame('its spans', $g->getReturn(), $want);

$g = trace_catching([1, 2], $inSpan);
$g->current();
$t->assertSame('Generator::throw()', $g->throw(new LogicException()), 'caught');
$g->next();
$t->assertSame('the same spans', $g->getReturn(), $want);
$t->assertFalse('and none left open', $inSpan());

$t->done();
