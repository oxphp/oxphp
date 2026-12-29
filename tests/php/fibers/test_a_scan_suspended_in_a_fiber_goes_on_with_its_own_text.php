<?php

declare(strict_types=1);

// A Fiber suspended while PHP is in the middle of a text goes on with that text, whatever
// another request scanned or compiled meanwhile. The state of the scanners and of the
// compiler is the thread's: the INI scanner saves none of it for the scan it interrupts,
// and the others put back what they found, right only where they end in the reverse of the
// order they began.
//
// Two inner requests scan in a Fiber each, suspended in the middle at every error in the
// text. The first to begin is the first to go on, with the other still suspended. ?kind=
// is what they scan with.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

$kind = (string) ($_GET['kind'] ?? '');
$t = new TestCase("a_scan_suspended_in_a_fiber_goes_on_with_its_own_text ({$kind})", 'fibers');

$sharedState['scan_names'] = [];
$fixture = "/tests/fibers/fixture_scan_suspended_in_a_fiber.php?kind={$kind}";
$first = thread_cell_send("{$fixture}&name=first&sleep=0.3", 10.0);
usleep(100_000); // hooked: the first is in the middle of its scan
$second = thread_cell_send("{$fixture}&name=second&sleep=0.5", 10.0);
$answers = [
    'first' => json_decode(thread_cell_read($first, 10.0)['body'], true),
    'second' => json_decode(thread_cell_read($second, 10.0)['body'], true),
];

// Before 8.5 the scanner of PHP code raises nothing a script's error handler hears.
$inTheScanner = PHP_VERSION_ID >= 80500 ? 1 : 0;
$suspended = ['ini' => 1, 'tokens' => $inTheScanner, 'eval' => $inTheScanner + 1, 'body' => $inTheScanner, 'heredoc' => 1][$kind];
foreach ($answers as $name => $answer) {
    $t->assertSame("the {$name}: how often it was suspended in its scan", count($answer['errors'] ?? []), $suspended);
}

if ($kind === 'ini') {
    $refcount = static function (string $value): int {
        ob_start();
        debug_zval_dump($value);
        return preg_match('/refcount\((\d+)\)/', (string) ob_get_clean(), $m) ? (int) $m[1] : -1;
    };
    $control = sys_get_temp_dir() . '/' . bin2hex(random_bytes(4));
    $sharedState['scan_names']['control'] = [$control, [$control], [$control]];
    unset($control);
    foreach ($answers as $name => $answer) {
        $t->assertContains("the {$name}: told of its own error", $answer['errors'][0] ?? '', "scan-{$name}.ini on line 2");
        $t->assertSame(
            "the {$name}: let go of the name of its own file and of no other",
            $refcount($sharedState['scan_names'][$name][0]),
            $refcount($sharedState['scan_names']['control'][0])
        );
    }
} elseif ($kind === 'tokens') {
    foreach ($answers as $name => $answer) {
        $text = implode('', $answer['result'] ?? []);
        $t->assertContains("the {$name}: scanned its own text to the end", $text, "\$after_{$name}");
        $t->assertNotContains("the {$name}: and not the other's", $text, $name === 'first' ? 'second' : 'first');
    }
} elseif ($kind === 'body') {
    $t->assertSame('the first: a function that yields is a generator', $answers['first']['result'] ?? null, [1, 7]);
    $t->assertSame('the second: and one that does not returns', $answers['second']['result'] ?? null, 7);
} elseif ($kind === 'heredoc') {
    foreach ($answers as $name => $answer) {
        $t->assertSame("the {$name}: went on counting its lines", $answer['result'] ?? null, 4);
    }
} else {
    foreach ($answers as $name => $answer) {
        [$function, $import, $doc] = $answer['result'] ?? [null, null, null];
        $t->assertContains("the {$name}: declared its function in its own namespace", strtolower((string) $function), "oxphpscan\\{$name}\\f{$name}_");
        $t->assertSame("the {$name}: kept its import", $import, 'ArrayObject');
        $t->assertSame("the {$name}: and its doc comment", $doc, "/** doc of {$name} */");
    }
}
unset($sharedState['scan_names']);

$t->done();
