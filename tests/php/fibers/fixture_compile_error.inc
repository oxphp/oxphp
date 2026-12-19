<?php

// A file that fails to compile: included, it fatals with E_COMPILE_ERROR before
// the class is bound, so every include of it fatals the same way. Named .inc so
// that nothing takes it for a script to run. The imports, the function and
// the first method are compiled by then, and large enough to be missed if they stayed
// with the worker.

use Oxphp\Probe\{A, B, C, D, E, F, G, H, I, J, K, L, M, N, O, P, Q, R, S, T, U, V, W, X, Y, Z};

function oxphp_compile_error_probe(int $a): array
{
    return [
        $a + 1, $a + 2, $a + 3, $a + 4, $a + 5, $a + 6, $a + 7, $a + 8, $a + 9, $a + 10, $a +
        11, $a + 12, $a + 13, $a + 14, $a + 15, $a + 16, $a + 17, $a + 18, $a + 19, $a + 20, $a
        + 21, $a + 22, $a + 23, $a + 24, $a + 25, $a + 26, $a + 27, $a + 28, $a + 29, $a + 30,
        $a + 31, $a + 32, $a + 33, $a + 34, $a + 35, $a + 36, $a + 37, $a + 38, $a + 39, $a +
        40,
    ];
}

abstract class OxphpCompileErrorProbe
{
    public function compiled(int $a): array
    {
        return [
            $a + 1, $a + 2, $a + 3, $a + 4, $a + 5, $a + 6, $a + 7, $a + 8, $a + 9, $a + 10, $a +
            11, $a + 12, $a + 13, $a + 14, $a + 15, $a + 16, $a + 17, $a + 18, $a + 19, $a + 20, $a
            + 21, $a + 22, $a + 23, $a + 24, $a + 25, $a + 26, $a + 27, $a + 28, $a + 29, $a + 30,
            $a + 31, $a + 32, $a + 33, $a + 34, $a + 35, $a + 36, $a + 37, $a + 38, $a + 39, $a +
            40,
        ];
    }

    abstract public function f()
    {
    }
}
