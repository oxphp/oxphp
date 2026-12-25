<?php

declare(strict_types=1);

// The functions decorators can apply to are rewritten before PHP compiles them.
// Code that PHP refuses to compile must be refused all the same, with the same
// error: a jump out of more loops than there are must not become a jump out of
// the function, and code nested deeper than the stack allows must not crash the
// server. Each is a fatal error, so ?code= picks one per request.
//
// The shutdown function that reports is registered before TestCase's own, which
// would otherwise report the fatal as the test's error and end the request.

ini_set('display_errors', '0');

$t = null;
$want = '';
register_shutdown_function(static function () use (&$t, &$want): void {
    $t->assertContains('the error is the one PHP gives', error_get_last()['message'] ?? 'none', $want);
    $t->done();
});

require_once __DIR__ . '/../test_helper.php';

$case = $_GET['code'] ?? '';
$t = new TestCase("errors_of_the_compiler_are_kept_{$case}", 'decorators');

// Jumps that are right stay so, in each way a body is rewritten.
eval(<<<'PHP'
#[Kept] function kept_jumps(): string {
    $out = '';
    foreach ([1, 2, 3] as $i) {
        for ($j = 0; $j < 3; $j++) {
            switch ($j) {
                case 1: continue 3;
                default: if ($i === 3) { break 3; }
            }
            $out .= $i . $j . ' ';
        }
    }
    do { while (true) { break 2; } } while (true);
    return $out . 'end';
}
#[Kept] function &kept_jumps_by_ref(array &$a) {
    foreach ($a as &$v) { while (true) { if ($v === 2) { break 2; } continue 2; } }
    return $v;
}
PHP);
$t->assertSame('jumps inside the loops there are', kept_jumps(), '10 20 end');
$values = [1, 2, 3];
$ref = &kept_jumps_by_ref($values);
$ref = 9;
$t->assertSame('jumps in a function that returns by reference', $values, [1, 9, 3]);
unset($ref);

$deep = static fn(string $head, string $tail, int $links = 200000): string =>
    $head . 'return ' . str_repeat('$x . ', $links) . "''; " . $tail;
$tooDeep = 'reached during compilation. Try splitting expression';
[$code, $want] = match ($case) {
    'break' => ['trait KeptA { function f() { foreach ([1] as $i) { if ($i) { break 2; } } $this->save(); } }',
        "Cannot 'break' 2 levels"],
    'continue' => ['#[Kept] function kept_a() { while (true) { switch (1) { case 1: continue 3; } } }',
        "Cannot 'continue' 3 levels"],
    'break_by_ref' => ['#[Kept] function &kept_b(array &$a) { foreach ($a as &$v) { break 2; } return $a; }',
        "Cannot 'break' 2 levels"],
    'break_no_loop' => ['$f = #[Kept] function () { while (false) { } break; };', "'break' not in the 'loop' or 'switch' context"],
    'break_in_a_nested_function' => ['#[Kept] function kept_c() { while (true) { $f = #[Kept] function () { break; }; } }',
        "'break' not in the 'loop' or 'switch' context"],
    'deep' => [$deep('', ''), $tooDeep],
    'deep_decorated' => [$deep('#[Kept] function kept_d($x) { ', '}'), $tooDeep],
    'deep_fiber' => [$deep('', ''), $tooDeep],
    // Shallow enough for the walk over the file, too deep for the rewriting of the body.
    'deep_decorated_fiber' => [$deep('#[Kept] function kept_e($x) { ', '}', 25000), $tooDeep],
};
if (str_ends_with($case, '_fiber')) {
    (new Fiber(static fn() => eval($code)))->start();
} else {
    eval($code);
}
$t->assertTrue('the code is refused', false);
