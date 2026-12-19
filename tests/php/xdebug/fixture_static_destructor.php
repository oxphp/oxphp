<?php

declare(strict_types=1);

// An include whose static variable holds an object that fatals as it goes, which
// is as the include ends.
// See test_fatal_in_a_static_destructor_as_an_include_ends.php.

require_once __DIR__ . '/../engine_fatal.php';

// Declared conditionally: the worker keeps this process across requests.
if (!class_exists('OxphpXdebugStaticDestructs', false)) {
    final class OxphpXdebugStaticDestructs
    {
        public function __destruct()
        {
            engine_fatal('OxphpXdebugStaticFatal');
        }
    }

    function oxphp_xdebug_static_include(bool $oxphpStaticDestructs): string
    {
        return include __DIR__ . '/static_destructor_body.php';
    }
}

if (isset($_GET['fatal'])) {
    oxphp_xdebug_static_include(true);
    echo "NOT-REACHED\n";
}
