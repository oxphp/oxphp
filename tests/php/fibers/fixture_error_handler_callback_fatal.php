<?php

declare(strict_types=1);

// Inner self-request for
// fibers/test_error_handler_outlives_a_fatal_in_a_callback_reached_through_call.
//
// Under the error handler that stands on the worker, raises an error from a
// function written in C, and then, once the handler has returned, has the same
// function, from the same place, call code that fatals, reached through __call()
// or __callStatic() unless said otherwise:
//
//   ?via=usort  a usort() comparator, the second time usort() calls it: usort()
//               raises the error after the first comparison returns false.
//   ?via=open   a stream wrapper's stream_open(), under the second of two
//               fopen() calls made from one statement: the first fails, and
//               fopen() raises a warning. With &mode=as_the_message, in a mode
//               as long as that warning, which a long path makes of a size
//               nothing else has.
//   ?via=self   OxphpErrorHandlerMagic::stream_open() called statically by
//               array_map(), with four arguments, through __callStatic():
//               array_map() raises a deprecation for the callable first. With
//               &name=hear a method the class has, and with &path=raises the
//               fatal comes under an error the callback raises, in the handler.

require_once __DIR__ . '/error_handler_magic_probe.php';

$static = ($_GET['static'] ?? '') === '1';

OxphpErrorHandlerMagic::$compared = 0;
if (($_GET['via'] ?? '') === 'self') {
    OxphpErrorHandlerMagic::impostor($_GET['name'] ?? 'stream_open', $_GET['path'] ?? 'fatal');
} elseif (($_GET['via'] ?? '') === 'usort') {
    $list = [3, 1, 2];
    usort($list, $static ? [OxphpErrorHandlerMagic::class, 'compare'] : [new OxphpErrorHandlerMagic(), 'compare']);
} else {
    $fails = 'oxehmagic://fails';
    $mode = 'r';
    if (isset($_GET['mode'])) {
        $fails = str_pad($fails, 2000, '/');
        $mode = str_pad($mode, strlen("fopen($fails): Failed to open stream: \"OxphpErrorHandlerMagic::stream_open\" call failed"), '-');
    }
    foreach ([$fails, 'oxehmagic://fatal'] as $path) {
        fopen($path, $mode);
    }
}

echo "not reached\n";
