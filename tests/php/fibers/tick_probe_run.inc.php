<?php

declare(strict_types=1);
declare(ticks=1);

// Runs the functions register_tick_function() has registered. Declared
// conditionally for the reason fixture_closure_fatal.php gives.

if (!function_exists('oxphp_tick_probe_run')) {
    function oxphp_tick_probe_run(): void
    {
        getmypid(); // a call, since PHP 8.6 runs no tick after an assignment
    }
}
