<?php

declare(strict_types=1);

// Heaps made as the worker starts, before it serves a request, for
// fibers/test_fatal_in_a_heap_made_at_boot_keeps_the_server. Their elements are held by
// them alone. A fatal in the comparison is armed by the request that uses one.

if (!class_exists('OxphpBootHeap', false)) {
    final class OxphpBootHeap extends \SplMinHeap
    {
        /** In how many comparisons, over all heaps, the fatal comes; 0 for none. */
        public static int $left = 0;

        public function fill(): self
        {
            foreach ([40, 90, 20, 110, 60, 150, 30, 80] as $number) {
                $this->insert([$number, str_repeat("value {$number} ", 5)]);
            }
            return $this;
        }

        protected function compare(mixed $value1, mixed $value2): int
        {
            if (self::$left > 0 && --self::$left === 0) {
                engine_fatal('OxphpBootHeapFatal');
            }
            return $value2[0] <=> $value1[0];
        }
    }
}

return [
    'used' => (new OxphpBootHeap())->fill(),
    'freed' => (new OxphpBootHeap())->fill(),
    'cloned' => (new OxphpBootHeap())->fill(),
];
