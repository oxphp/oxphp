<?php

declare(strict_types=1);

// Inner request for fibers/test_errors_of_a_class_being_linked_stay_with_their_request.
//
// Includes a file whose class departs from the return types of two interfaces. PHP
// records an error for each method as it links the class, and displays them here through
// an output handler that waits ?wait= seconds at each. Prints the errors it was shown.
//
// ?id= is in the name of the file, which the test wrote, and of its class. The class has
// a parent that is not in the same file: it is linked as it is declared, not compiled.
//
// With ?fatal=1 the output handler fails with a fatal error at the first, instead. With
// ?fiber=1 all of it is in a Fiber, and the class not one OPcache caches: its errors are not
// moved there either. With no ?id= the request only fails with a fatal error. With ?dies=1
// linking the class is what fails, and what was shown is printed all the same.

if (!class_exists('OxphpLinkedClassParent', false)) {
    class OxphpLinkedClassParent
    {
    }
}

set_error_handler(null); // the worker can have one of an earlier request standing
ini_set('display_errors', '1');
ini_set('html_errors', '0');

$fail = static fn () => eval('class OxphpLinkedTwice {} class OxphpLinkedTwice {}');
if (!isset($_GET['id'])) {
    $fail();
}
$seconds = (float) ($_GET['wait'] ?? 0);
$atEach = isset($_GET['fatal']) ? $fail : static fn () => oxphp_sleep($seconds);
$shown = [];
ob_start(static function (string $text) use ($atEach, &$shown): string {
    if ($text !== '') {
        $shown[] = $text;
        $atEach();
    }
    return '';
}, 1);
if (isset($_GET['dies'])) {
    register_shutdown_function(static function () use (&$shown): void {
        ob_end_clean();
        echo json_encode($shown);
    });
}
$file = sys_get_temp_dir() . '/oxphp-linked-' . basename((string) $_GET['id']) . '.php';
if (isset($_GET['fiber'])) {
    (new Fiber(static fn () => eval('?>' . file_get_contents($file))))->start();
} else {
    include $file;
}
ob_end_clean();

echo json_encode($shown);
