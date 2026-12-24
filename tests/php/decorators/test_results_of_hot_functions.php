<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('results_of_hot_functions', 'decorators');

// OPcache's JIT keeps a number it has computed in a CPU register and does not
// write it to the function's frame. after() must be given the value the call
// returns, not what an earlier one left there. The functions are compiled anew
// for each run.

$t->assertTrue('the JIT is on', opcache_get_status(false)['jit']['on'] ?? false);

$file = sys_get_temp_dir() . '/oxphp_hot_' . bin2hex(random_bytes(6)) . '.php';
copy(__DIR__ . '/fixture_hot_functions.php', $file);
// OPcache does not cache a file changed within the last two seconds.
touch($file, time() - 60);
require $file;
$t->assertTrue('the functions are cached', opcache_is_script_cached($file));

oxphp_register_decorator(HotProbe::class);

// A function that returns the value of an expression by reference gives a notice.
set_error_handler(static fn(): bool => true, E_NOTICE);

$o = new HotObject();
$calls = [
    'int' => hot_int(...),
    'typed int' => hot_typed_int(...),
    'float' => hot_float(...),
    'int that cannot overflow' => hot_masked(...),
    'typed float' => static fn(int $n) => hot_typed_float($n / 4),
    'int returned as a float' => hot_int_as_float(...),
    'literal returned as a float' => hot_literal_as_float(...),
    'bool' => hot_bool(...),
    'string' => hot_string(...),
    'length' => hot_length(...),
    'finally' => hot_finally(...),
    'class constant' => hot_class_constant(...),
    'incremented variable' => hot_increment(...),
    'arrow function' => $hot_arrow,
    'by reference' => hot_by_reference(...),
    'length by reference' => hot_length_by_reference(...),
    'method' => $o->method(...),
    '$this' => $o->fluent(...),
    'property hook' => static function (int $n) use ($o) {
        $o->n = $n;
        return $o->twice;
    },
];
foreach ($calls as $name => $call) {
    $wrong = 0;
    $first = null;
    for ($i = 0; $i < 3000; $i++) {
        HotProbe::$result = 'after() did not run';
        $got = $call($i);
        if (HotProbe::$result !== $got) {
            $wrong++;
            $first ??= [$i, get_debug_type(HotProbe::$result), get_debug_type($got)];
        }
    }
    $t->assertSame("{$name}: wrong results in after()", [$wrong, $first], [0, null]);
}

// The same functions called from a loop the JIT compiles together with them.
$t->assertSame('called directly in a loop', hot_loop(3000), 0);

restore_error_handler();
unlink($file);

$t->done();
