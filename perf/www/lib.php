<?php

// The work behind every page. Counts are only comparable while this stays the
// same: a change here starts a new series (see perf/matrix.py).

function work_slice(int $seed, int $n): int
{
    $a = [];
    $h = $seed;
    for ($i = 0; $i < $n; $i++) {
        $h = ($h * 31 + $i) & 0x7fffffff;
        $a[$i & 63] = $h ^ ($h >> 7);
        if (($i & 15) === 0) {
            $h ^= strlen(str_repeat('x', $i & 31) . $h);
        }
    }
    return $h ^ array_sum($a);
}

function sc_cpu(): string
{
    $s = 0;
    for ($k = 0; $k < 40; $k++) {
        $s ^= work_slice($k, 200);
    }
    return 'cpu:' . $s;
}

// The same 400 slices for any $n: only the number of fibers changes.
function sc_fibers(int $n): string
{
    $per = intdiv(400, $n);
    $fibers = [];
    for ($i = 0; $i < $n; $i++) {
        $fibers[$i] = new Fiber(function () use ($i, $per) {
            $s = 0;
            for ($k = 0; $k < $per; $k++) {
                $s ^= work_slice($i * $per + $k, 20);
                Fiber::suspend();
            }
            return $s;
        });
    }
    foreach ($fibers as $f) {
        $f->start();
    }
    do {
        $live = false;
        foreach ($fibers as $f) {
            if (!$f->isTerminated()) {
                $f->resume();
                $live = true;
            }
        }
    } while ($live);
    $s = 0;
    foreach ($fibers as $f) {
        $s ^= $f->getReturn();
    }
    return 'fibers:' . $s;
}

function sc_async(): string
{
    $ids = [];
    for ($i = 0; $i < 4; $i++) {
        $ids[] = oxphp_async(static function (int $seed): int {
            $h = $seed;
            for ($i = 0; $i < 500; $i++) {
                $h = ($h * 31 + $i) & 0x7fffffff;
            }
            return $h;
        }, $i);
    }
    $s = 0;
    foreach ($ids as $id) {
        $s ^= oxphp_async_await($id, 5.0);
    }
    return 'async:' . $s;
}

function probe(): string
{
    $jit = opcache_get_status(false)['jit'];
    return json_encode([
        'jit_on' => $jit['on'],
        'jit_kind' => $jit['kind'],
        'jit_used' => $jit['buffer_size'] - $jit['buffer_free'],
        'worker' => oxphp_is_worker(),
        'mem_real' => memory_get_usage(true),
        'mem_used' => memory_get_usage(false),
        'php' => PHP_VERSION,
    ]);
}

function run(string $name): string
{
    return match ($name) {
        'hello' => 'ok',
        'cpu' => sc_cpu(),
        'fibers-1' => sc_fibers(1),
        'fibers-10' => sc_fibers(10),
        'fibers-100' => sc_fibers(100),
        'async' => sc_async(),
        'probe' => probe(),
    };
}
