<?php

declare(strict_types=1);

// Inner request for fibers/test_a_class_in_a_function_that_failed_to_link_keeps_the_server.
//
// Calls the function ?in= names, which declares a class. Where that takes another class, its
// autoloader ends the request with ?fail=1, and else declares it; with ?wait=1 it does so
// once the test lets it. Says whether the class is the one of the request before.

require_once __DIR__ . '/../engine_fatal.php';
require_once __DIR__ . '/class_in_a_function.php';

OxphpInFunction::$wait = isset($_GET['wait']);
OxphpInFunction::$fail = isset($_GET['fail']);
$object = ('oxphp_in_function_' . $_GET['in'])();
$before = OxphpInFunction::$made;
OxphpInFunction::$made = $object;
echo 'MADE:', $object->f(), ' ', $object->g(), $before instanceof $object ? ' SAME' : '', "\n";
