<?php

declare(strict_types=1);
declare(ticks=1);

// Inner self-request for fibers/test_tick_function_a_fatal_ends_in_goes_with_its_request.
//
// Registers a declare(ticks) function and fatals inside a call of it, or, with
// ?registered=1, inside one of the same function registered before. With ?again=1
// only runs code that calls what is registered.

require_once __DIR__ . '/tick_probe.php';

if (!isset($_GET['again'])) {
    OxphpTickProbe::$armed = true;
    if (!isset($_GET['registered'])) {
        register_tick_function([OxphpTickProbe::class, 'tick']);
    }
}

echo 'went on';
