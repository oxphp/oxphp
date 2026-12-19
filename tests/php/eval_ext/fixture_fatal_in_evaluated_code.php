<?php

declare(strict_types=1);

// A fatal under code an extension evaluates: in a function it calls (?in=function), in
// the callback of an internal function it calls (?in=callback), in a file it includes
// (?in=include), in the default of a parameter a call it makes skips (?in=default), in a
// method of an object the worker keeps (?in=method), under code evaluated by evaluated
// code (?in=nested), or in the code itself (?in=script). With no ?in, the request ends
// normally.
// See test_fatal_in_evaluated_code_does_not_read_it.php.

require_once __DIR__ . '/evaluated_code_probe.php';

$file = var_export(__DIR__ . '/evaluated_include.php', true);
$in = $_GET['in'] ?? null;
if ($in !== null) {
    OxphpEvaluatedProbe::$made = [];
    OxphpEvaluatedTaker::$ran = 0;
    OxphpEvaluatedTaker::$taken = [];
    oxphp_evaluated_call(match ($in) {
        'function' => 'oxphp_evaluated_fatal();',
        'callback' => '$call = "call_user_func_array"; $got = $call("oxphp_evaluated_callback", [OxphpEvaluatedTaker::open()]);',
        'include' => "\$own = 1; include {$file};",
        'nested' => "oxphp_test_eval('oxphp_evaluated_fatal();');",
        'default' => '$kept = OxphpEvaluatedProbe::$kept; oxphp_evaluated_spread($kept); oxphp_evaluated_default(last: $kept);',
        'method' => 'OxphpEvaluatedProbe::$kept->fatal();',
        'script' => 'oxphp_evaluated_pass(OxphpEvaluatedTaker::open(), engine_fatal("OxphpEvaluatedFatal"));',
    });
}
echo 'left';
