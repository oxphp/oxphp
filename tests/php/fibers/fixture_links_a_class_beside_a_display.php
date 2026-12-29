<?php

declare(strict_types=1);

// Inner request for fibers/test_errors_of_a_class_outlive_another_linked_beside_their_display.
//
// Has PHP link a class with five errors, which it keeps until that is done and displays
// then, through an output handler here. As it is given the first, that handler has another
// class with as many linked. Answers with the methods the errors displayed were of.
//
// ?fails=1: they are displayed through the callback PHP calls ahead of the first output,
// which has another such class linked, and the output handler the errors of that one go
// through ends the request with a fatal error. That it came to it goes to
// $sharedState['nested_display_fails'].
//
// ?dropped=1: the class is linked in a Fiber, the handler suspends it instead, and a fatal
// error ends the request, after which PHP does not resume a Fiber to have it end. Whether it
// was suspended goes to $sharedState['fiber_waits_in_a_display'].
//
// ?held=<id>: the classes are ones OPcache holds, from files made here unless they are there
// already. OPcache keeps the errors with such a class, to display them each time it is
// loaded. Otherwise the names of both have 100,000 characters, which each error repeats.

$held = isset($_GET['held']);
$id = $held ? basename((string) $_GET['held']) : bin2hex(random_bytes(4));
$prepare = static function (string $which, string $code) use ($held, $id): Closure {
    if (!$held) {
        return static fn () => eval($code);
    }
    $file = sys_get_temp_dir() . "/oxphp-{$which}-a-display-{$id}.php";
    if (!is_file($file)) {
        file_put_contents($file, "<?php\n{$code}");
        touch($file, time() - 60); // OPcache leaves a file changed just now alone
    }

    return static fn () => include $file;
};
$methods = '';
foreach (['current', 'next', 'key', 'valid', 'rewind'] as $method) {
    $methods .= "function {$method}() {} ";
}
$long = $held ? '' : str_repeat('x', 100_000);
$linkOne = $prepare('on', "class OxphpShown{$id}{$long} implements Iterator { {$methods} }");
$linkAnother = $prepare('beside', "class OxphpBeside{$id}{$long} implements Iterator { {$methods} }");

ini_set('display_errors', '1');
ini_set('html_errors', '0');
set_error_handler(null); // the worker can have one of an earlier request standing
if (isset($_GET['fails'])) {
    require_once __DIR__ . '/../engine_fatal.php';
    header_register_callback(static function () use ($linkAnother, &$sharedState): void {
        ob_start(static function (string $output) use (&$sharedState): string {
            $sharedState['nested_display_fails'] = str_contains($output, 'OxphpBeside');
            engine_fatal('OxphpNestedDisplay');
        }, 1);
        $linkAnother();
    });
    $linkOne();
}
$shown = [];
ob_start(static function (string $output) use (&$shown, $id, $linkAnother): string {
    if (preg_match("/Return type of OxphpShown{$id}x*::(\w+)\(\)/", $output, $of)) {
        $shown[] = $of[1];
        if (count($shown) === 1) {
            isset($_GET['dropped']) ? Fiber::suspend() : @$linkAnother();
        }
    }

    return '';
}, 1);
if (isset($_GET['dropped'])) {
    require_once __DIR__ . '/../engine_fatal.php';
    $fiber = new Fiber($linkOne);
    $fiber->start();
    $sharedState['fiber_waits_in_a_display'] = $fiber->isSuspended();
    engine_fatal('OxphpDroppedInADisplay');
}
$linkOne();
ob_end_clean();

echo json_encode($shown);
