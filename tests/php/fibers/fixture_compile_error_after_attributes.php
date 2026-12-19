<?php

declare(strict_types=1);

// Inner request for fibers/test_compile_error_after_a_constant_with_attributes.
//
// Ends in a compile error in a script that declares a constant with attributes, which
// PHP has from 8.5. ?form=: in the class that follows it (class), or in the last pass
// over the script, which finds the error before it gets to the constant (pass).

$attributes = PHP_VERSION_ID >= 80500 ? '#[\\Deprecated]' : '';
$constant = "{$attributes}\nconst OXPHP_WITH_ATTRIBUTES = 1;\n";

eval(match ($_GET['form']) {
    'class' => $constant . 'abstract class OxphpAfterAttributes { abstract function f() {} }',
    'pass' => 'while (true) { try { } finally { break; } }' . $constant,
});

echo "NOT-REACHED\n";
