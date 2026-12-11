<?php
// Reflects a small fixture through stub_check_reflect() and checks the rules
// the symbol model depends on. Run by tests/run.php in a process of its own.

require __DIR__ . '/reflect/stub.php';
require __DIR__ . '/../reflect.php';

function check(bool $ok, string $what): void
{
    if (!$ok) {
        fwrite(STDERR, "reflect: $what\n");
        exit(1);
    }
}

$m = stub_check_reflect();
check(array_keys($m['functions']) === ['oxphp_f'], 'only oxphp_f, OxPHP\Test excluded');
$p = $m['functions']['oxphp_f']['params'];
check($p[0]['default'] === '0.0' && $p[0]['type'] === 'float', 'float default');
check($p[1]['default'] === '\OxPHP\E::A', 'enum-case default as constant name');
check($p[2]['variadic'] === true && $p[2]['optional'] === true, 'variadic is optional');
check($m['functions']['oxphp_f']['return'] === '?int', 'return type');
check($m['classes']['oxphp\c']['interfaces'] === ['OxPHP\I2'], 'direct interfaces only, Stringable dropped');
check($m['classes']['oxphp\c']['final'] === true && $m['classes']['oxphp\c']['constants'] === ['K' => '3'], 'final + const');
check($m['classes']['oxphp\e']['interfaces'] === [] && $m['classes']['oxphp\e']['methods'] === [], 'enum machinery dropped');
check($m['classes']['oxphp\e']['cases'] === ['A' => '1'] && $m['classes']['oxphp\e']['backing'] === 'int', 'enum cases');
check($m['classes']['oxphp\i2']['interfaces'] === ['OxPHP\I1'] && $m['classes']['oxphp\i2']['parent'] === null, 'interface parents');
check($m['constants'] === ['OXPHP_X' => '2'], 'global constant');
check(array_keys($m['classes']['oxphp\c']['properties']) === [] && array_keys($m['classes']['oxphp\c']['methods']) === ['__tostring'], 'private members and protected members of a final class dropped');
check(array_keys($m['classes']['oxphp\c']['constants']) === ['K'], 'private constant dropped');
check(array_keys($m['classes']['oxphp\open']['properties']) === ['forSubclasses'], 'protected member of an open class kept');
check($m['classes']['oxphp\e']['final'] === false, 'enum final is not reported');
echo "ok\n";
