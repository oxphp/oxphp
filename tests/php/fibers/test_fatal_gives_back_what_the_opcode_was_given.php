<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/operand_probe.php';

// A fatal in a method PHP calls in the middle of an expression, __set() for an
// assignment say, leaves the opcode with what it was given: the value assigned, the name
// of the property, the other side of a comparison. Not given back, each stays on the
// worker with all it holds. But under the JIT nobody has taken a reference for an object
// the expression took out of a property: giving that one back frees what the property
// still names.

$get = static function (string $path): string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return "no connection: $errstr";
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/fibers/{$path} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$t = new TestCase('fatal_gives_back_what_the_opcode_was_given', 'fibers');

$kept = OxphpOperands::$kept;
$jit = ini_get('opcache.jit') !== 'disable';
foreach (array_keys($kept->ways()) as $way => $name) {
    foreach ([1 => 'cold', 400 => 'compiled'] as $turns => $code) {
        $kept->begin($name, $turns);
        $before = $kept->counts();
        $resp = $get("fixture_operand_fatal.php?way={$way}&turns={$turns}");
        $after = $kept->counts();
        // A request that ends normally, so that the fatals do not add up to having the
        // worker — and this request with it — replaced.
        $get('fixture_next_request.php');

        $t->assertContains("{$name}, {$code}: the method PHP called fataled", $resp, 'OxphpOperandsFatal');
        // Code the JIT has compiled has no reference of its own to the borrowed, and code it has
        // not is not told from it: one can stay, and none may be missing.
        $spare = OxphpOperands::UNNAMED[$name] ?? ($jit ? OxphpOperands::BORROWED[$name] ?? null : null);
        if ($spare !== null) {
            foreach ($after as $of => $count) {
                $left = $of === $spare ? 1 : 0;
                $t->assertTrue(
                    "{$name}, {$code}: {$of} keeps the references it had, {$left} more at the most",
                    $count >= $before[$of] && $count <= $before[$of] + $left
                );
            }
            continue;
        }
        $t->assertSame("{$name}, {$code}: everything keeps the references it had", $after, $before);
    }
}

$before = $kept->counts();
$resp = $get('fixture_operand_fatal.php?own=1');
$after = $kept->counts();
$t->assertContains('a value whose destructor fatals as well: the first fatal', $resp, 'OxphpOperandsFatal');
$t->assertTrue('and what it held loses no reference it had', $after['held'] >= $before['held']);

$t->done();
