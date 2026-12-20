<?php

declare(strict_types=1);

// For fibers/test_caught_fatal_between_tasks_spares_the_thread: an object a task leaves
// in a static variable of its closure, whose destructor runs once the task is over, on
// no task at all.

if (!class_exists('OxphpTaskLeaves', false)) {
    final class OxphpTaskLeaves
    {
        public function __construct(private string $broken, private string $marker)
        {
        }

        public function __destruct()
        {
            file_put_contents($this->marker, $this->compile() ? 'compiled' : 'caught');
            $this->over(0x4141414141414141);
        }

        private function compile(): bool
        {
            // Ends in a compile error, which opcache_compile_file() catches.
            return opcache_compile_file($this->broken);
        }

        // Has its variables where the frame the fatal was raised in was.
        private function over(int $v): int
        {
            $a = $v - 1; $b = $v - 2; $c = $v - 3; $d = $v - 4; $e = $v - 5; $f = $v - 6;
            $g = $v - 7; $h = $v - 8; $i = $v - 9; $j = $v - 10; $k = $v - 11; $l = $v - 12;
            $m = $v - 13; $n = $v - 14; $o = $v - 15; $p = $v - 16; $q = $v - 17; $r = $v - 18;
            return $a ^ $b ^ $c ^ $d ^ $e ^ $f ^ $g ^ $h ^ $i ^ $j ^ $k ^ $l ^ $m ^ $n ^ $o ^ $p ^ $q ^ $r;
        }
    }
}
