<?php

declare(strict_types=1);

// Inner request for fibers/test_a_compile_error_its_client_left_before_is_undone.
//
// A stream whose client leaves while it waits, as in fixture_write_cancel_release.php,
// and that then fails to compile some code, inside a loop. Displaying the error is the
// write that ends it. With ?in=handler that is a write of its error handler, which hears
// of something in code that would compile. With ?in=class it is the display of a second
// thing the compiler has to say about such code. The first was about a class, done with by
// then, and went to an output handler that compiled something itself and wrote nothing. With
// the second, it makes an object of that class, for the test to keep.

require_once __DIR__ . '/write_cancel_probe.php';

header('Content-Type: text/event-stream');
ini_set('display_errors', '1');
while (ob_get_level() > 0) {
    ob_end_clean();
}

register_shutdown_function(static function (): void {
    OxphpWriteCancelProbe::$report = [
        'stage' => OxphpWriteCancelProbe::$stage,
        'freed' => true,
        'last_error' => error_get_last()['message'] ?? null,
        'fiber' => null,
    ];
});

OxphpWriteCancelProbe::$stage = 'parked';
sleep(2); // hooked
OxphpWriteCancelProbe::$stage = 'before-write';
if (($_GET['in'] ?? '') === 'handler') {
    set_error_handler(static function (): bool {
        echo 'heard';
        flush();
        return true;
    });
    // What comes first is 128 KiB of code, to be missed if it stayed with the worker. It names
    // nothing, as the names in a text whose compile is given up do stay.
    eval('$much = [' . str_repeat('print 1, ', 2000) . ']; foreach ([1] as $value) { $old = static function ($a = 1, $b) { return $b; }; }');
}
if (($_GET['in'] ?? '') === 'class') {
    $shown = 0;
    set_error_handler(null); // the worker can have one of an earlier request standing
    ob_start(static function (string $output) use (&$shown): string {
        if ($shown++ === 0) {
            return eval('return "";');
        }
        OxphpCompiledNext::$left = new OxphpLeftIn();
        return $output;
    }, 1);
    eval('class OxphpLeftIn { private final function once(): void {} public function name(): string { return self::class; } }
        class OxphpLeftInToo { private final function once(): void {} }');
}
eval('foreach ([1] as $value) { break 2; }');
OxphpWriteCancelProbe::$stage = 'after-write';
