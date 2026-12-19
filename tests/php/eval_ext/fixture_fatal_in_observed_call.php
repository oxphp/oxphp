<?php

declare(strict_types=1);

// A fatal in the callback of array_map(), whose calls an extension observes, with the
// object the callback returned first in the result the function had begun. ?in=variable
// is a call whose result goes to a variable, ?in=spread one made with an unpacked
// argument, which another opcode makes. With no ?in, the request ends normally.
//
// The array has string keys: from PHP 8.5 array_map() counts the elements of a list it
// returns only once it has all of them.

require_once __DIR__ . '/evaluated_code_probe.php';

// Declared conditionally: the worker keeps this process across requests.
if (!function_exists('oxphp_observed_callback')) {
    function oxphp_observed_callback(int $i): object
    {
        if ($i === 2) {
            engine_fatal('OxphpEvaluatedFatal');
        }
        return OxphpEvaluatedProbe::made("element{$i}");
    }
}

$in = $_GET['in'] ?? null;
if ($in !== null) {
    OxphpEvaluatedProbe::$made = [];
    $input = ['first' => 1, 'second' => 2];
    if ($in === 'spread') {
        $mapped = array_map('oxphp_observed_callback', ...[$input]);
    }
    $mapped = array_map('oxphp_observed_callback', $input);
}
echo 'left';
