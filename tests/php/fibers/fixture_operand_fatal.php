<?php

declare(strict_types=1);

// Inner request for fibers/test_fatal_gives_back_what_the_opcode_was_given: the ?way= of
// operand_probe.php, ?turns= times, or with ?own=1 an assignment of a value whose own
// destructor is what ends in a fatal, after the one in __set().

require_once __DIR__ . '/operand_probe.php';

header('Content-Type: text/plain');

$kept = OxphpOperands::$kept;
if (isset($_GET['own'])) {
    OxphpOperandsMagic::$left = 1;
    $kept->magic->nope = [new OxphpOperandsLeft($kept->held)];
} else {
    $kept->run(array_keys($kept->ways())[(int) $_GET['way']], (int) $_GET['turns']);
}

echo "NOT-REACHED\n";
