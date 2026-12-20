<?php

declare(strict_types=1);

// Fills this thread's heap to a memory_limit of 128 MB and returns what fills it:
// the next thing to need a page of its own runs out of memory, and what fits in
// the pages already there does not. For the tests of what happens to a request or
// a task that starts while another one holds the heap so.
//
// Returned as a closure, not declared: a task gets it too, on a thread that has
// not run the file that would declare it.

return static function (): array {
    gc_collect_cycles();
    gc_mem_caches();
    $limit = 128 << 20;
    // A size no constant folding sees: OPcache evaluates str_repeat() of constants
    // once, and every turn below would hold the same string.
    $page = random_int(4071, 4071);
    $blocks = new SplFixedArray(64);
    $pages = new SplFixedArray(8192);
    ini_set('memory_limit', '512M');
    for ($i = 0; memory_get_usage(true) <= $limit - (8 << 20); $i++) {
        $blocks[$i] = str_repeat('x', (4 << 20) - 4096);
    }
    for ($i = 0; memory_get_usage(true) <= $limit; $i++) {
        $pages[$i] = str_repeat('y', $page);
    }
    // The one that took the heap past the limit, which could not be set otherwise.
    $pages[$i - 1] = null;
    if (ini_set('memory_limit', '128M') === false) {
        throw new \RuntimeException('the limit could not be put back');
    }

    return [$blocks, $pages];
};
