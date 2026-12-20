<?php

declare(strict_types=1);

// Inner request for fibers/test_fatal_in_a_heap_made_at_boot_keeps_the_server: takes an
// element off one of the heaps the worker made as it started, ?heap= names which, with
// the ?at=-th comparison ending in a fatal. ?clone=1 does it to a copy of the heap.
// Without ?at=, ?free=1 lets go of the heap, and nothing puts it in order and tells
// what is in it.

require_once __DIR__ . '/../engine_fatal.php';

header('Content-Type: text/plain');

$name = (string) $_GET['heap'];
if (isset($_GET['free'])) {
    unset($sharedState['boot_heaps'][$name]);
    echo "FREED\n";
    return;
}
if (isset($_GET['clone']) && isset($_GET['at'])) {
    $sharedState['boot_heaps']["{$name} copy"] = clone $sharedState['boot_heaps'][$name];
}
$heap = $sharedState['boot_heaps'][isset($_GET['clone']) ? "{$name} copy" : $name];

if (isset($_GET['at'])) {
    OxphpBootHeap::$left = (int) $_GET['at'];
    $heap->extract();
    OxphpBootHeap::$left = 0;
    echo "SPARED\n";
    return;
}

$held = [$heap->isCorrupted() ? 'corrupted' : 'whole'];
$heap->recoverFromCorruption();
$numbers = [];
while (count($heap) > 0) {
    $value = $heap->extract();
    $numbers[] = $value[1] === str_repeat("value {$value[0]} ", 5) ? $value[0] : 'broken';
}
sort($numbers);
echo 'HELD:', implode(' ', [...$held, ...$numbers]), "\n";
