<?php

declare(strict_types=1);

// A fatal inside an included file, with ?in=include, and the same fatal after the
// include has returned, with ?in=script.
// See test_fatal_in_an_include_gives_back_its_code.php.

// Declared conditionally: the worker keeps this process across requests.
if (!function_exists('oxphp_xdebug_fatal')) {
    // Called twice so that it fatals on a worker no earlier request has declared
    // the class on. Not engine_fatal(): the compile it abandons stays allocated.
    function oxphp_xdebug_fatal(): void
    {
        class OxphpXdebugFatal
        {
        }
    }
}

$oxphpXdebugFatals = ($_GET['in'] ?? '') === 'include';
include __DIR__ . '/calls_body.php';
oxphp_xdebug_fatal();
oxphp_xdebug_fatal();
