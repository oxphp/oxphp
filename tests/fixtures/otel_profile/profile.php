<?php
declare(strict_types=1);

use OxPHP\Apm\Trace;
use OxPHP\Profile\Mark;
use OxPHP\Profile\MemoryThreshold;
use OxPHP\Profile\SlowThreshold;

// Each scenario makes a call of leaf() around what it tests: such a call is
// what the profiler's observer still has in its buffer at that point. The
// functions called around one span have names of their own, so that the
// collector's output tells which of them it holds.
function leaf(int $n): int { return $n + 1; }
function before(int $n): int { return $n + 2; }
function inside(int $n): int { return $n + 3; }
function behind(int $n): int { return $n + 4; }

#[Trace(name: 'trace-span')]
function traced(): void { inside(1); }
function trace_caller(): void { before(1); traced(); behind(1); }

#[Trace(name: 'trace-throw-span')]
function traced_throws(): void { inside(1); throw new LogicException('x'); }

#[Trace(name: 'trace-gen-span')]
function traced_generator(): Generator { inside(1); yield 1; inside(2); }
function generator_caller(): void { foreach (traced_generator() as $_) { before(1); } }

#[SlowThreshold(ms: 1)]
function slow_returns(): void { leaf(1); usleep(5000); leaf(2); }
#[SlowThreshold(ms: 1)]
function slow_throws(): void { leaf(1); usleep(5000); throw new LogicException('x'); }
function slow_caller(): void { try { slow_throws(); } catch (LogicException) { } }

#[MemoryThreshold(kb: 64)]
function memory_returns(): void { leaf(1); $GLOBALS['kept'][] = str_repeat('x', 1 << 20); leaf(2); }
#[MemoryThreshold(kb: 64)]
function memory_throws(): void { leaf(1); $GLOBALS['kept'][] = str_repeat('x', 1 << 20); throw new LogicException('x'); }
function memory_caller(): void { try { memory_throws(); } catch (LogicException) { } }

#[Mark(label: 'marked-event')]
function marked(): void { leaf(1); }
function mark_caller(): void { leaf(1); marked(); }

function sdk(): void
{
    before(1);
    $id = oxphp_apm_start('sdk-span');
    inside(1);
    oxphp_apm_attribute('sdk.where', 'on-the-span');
    oxphp_apm_event('event-on-the-span');
    oxphp_apm_end($id);
    behind(1);
    oxphp_apm_event('event-on-the-function');
    oxphp_apm_status(1);
    oxphp_apm_attribute('sdk.span_id', oxphp_apm_span_id());
    oxphp_apm_attribute('sdk.header', oxphp_apm_header());
}

function callback(): void
{
    before(1);
    oxphp_apm_trace('callback-span', in_callback(...));
    behind(1);
}
function in_callback(): void { inside(1); }

function database(): void
{
    $pdo = new PDO('sqlite::memory:');
    before(1);
    $pdo->query('SELECT 1');
    behind(1);
}

trace_caller();
try {
    traced_throws();
} catch (LogicException) {
}
generator_caller();
slow_returns();
slow_caller();
memory_returns();
memory_caller();
mark_caller();
sdk();
callback();
database();
echo OxPHP\Profile\is_active() ? 'profiled' : 'not profiled', "\n";
