<?php

namespace OxPHP {
    interface I1 {}
    interface I2 extends I1 {}
    final class C implements I2, \Stringable
    {
        public const K = 3;
        protected int $hiddenInFinal = 0;
        private const P = 1;
        public function __toString(): string {}
        private function helper(): void {}
    }
    class Open
    {
        protected int $forSubclasses = 0;
        private int $mine = 0;
    }
    enum E: int
    {
        case A = 1;
    }
}

namespace OxPHP\Test {
    function hidden(): void {}
}

namespace {
    function oxphp_f(float $t = 0.0, \OxPHP\E $e = \OxPHP\E::A, mixed ...$rest): ?int {}
    define('OXPHP_X', 2);
}
