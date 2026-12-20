<?php

declare(strict_types=1);

// Requests that each leave too little behind to retire the worker retire it together.
//
// ?in=usort is ended by its time limit inside usort(), which keeps its copy of the
// rows. ?in=compile ends in a compile error in eval'd code, whose syntax tree keeps the
// text the code holds, with no internal function anywhere. Each leaves about 1.5 MiB,
// so the third one, ?step=3, takes the worker past the 4 MiB it is retired at.
//
// ?in=among is the second with a request between two of them, ?step=between, that runs to its
// end and leaves more garbage than they leave in all: cycles, which the worker collects
// before it looks at what an ended request left.
//
// ?in=cleared is the second over a cache of 20 MiB, which ?step=fill puts on the worker
// ahead of the first of them and ?step=clear takes off after it. That room is not theirs.

require_once __DIR__ . '/bailout_leak_probe.php';

$in = in_array($_GET['in'] ?? '', ['compile', 'among', 'cleared'], true) ? $_GET['in'] : 'usort';
if ($_GET['step'] === 'fill') {
    OxphpBailoutLeak::$retained['cache'] = str_repeat('x', 20 * 1024 * 1024);
    exit('filled');
}
if ($_GET['step'] === 'clear') {
    unset(OxphpBailoutLeak::$retained['cache']);
    exit('cleared');
}
if ($_GET['step'] === 'between') {
    OxphpBailoutLeak::cycles(OxphpBailoutLeak::CYCLES);
    OxphpBailoutLeak::note("adding_{$in}", 'roots', gc_status()['roots']);
    exit('between');
}
$step = (int) $_GET['step'];

if ($step === 1) {
    OxphpBailoutLeak::arm("adding_{$in}");
}
OxphpBailoutLeak::note("adding_{$in}", "step{$step}", ['worker' => OxphpBailoutLeak::worker(), 'heap' => memory_get_usage()]);

if ($in !== 'usort') {
    eval("\$text = '" . str_repeat('x', 1536 * 1024) . "'; abstract class OxphpAddingUp { abstract function f() {} }");
}
OxphpBailoutLeak::sortUntilTimeout(OxphpBailoutLeak::rows(OxphpBailoutLeak::PART_ROWS));

echo 'finished';
