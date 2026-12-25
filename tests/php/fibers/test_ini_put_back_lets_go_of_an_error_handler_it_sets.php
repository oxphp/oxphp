<?php

declare(strict_types=1);

// An error handler set by a destructor that runs while a request's ini is put
// back is let go of as the put-back ends, and the application's stack of
// earlier handlers is left as it was.
//
// Leaves an object whose destructor calls set_error_handler() as the assert
// callback, the way test_ini_put_back_reports_a_throw leaves one that throws:
// putting assert.callback back at the end of the request drops the closure
// holding it. For the length of the put-back the application's handler is held
// aside and the slot is empty, and set_error_handler() pushes whatever stands in
// the slot onto the stack of earlier handlers. Pushed onto the application's own
// stack, that empty slot is what the application's next restore_error_handler()
// would bring back, in place of the handler it had set before its last; and the
// handler the destructor set would be overwritten as the application's comes
// back, and never let go of. The probe on the next line reads both.
//
// Error handlers outlive the request that sets them in worker mode, so the
// probe finds this request's pair on the thread.

require_once __DIR__ . '/ini_put_back_probe.php';

set_error_handler(null);
set_exception_handler(null);

if (!class_exists('OxphpIniPutBackHandlerSetter', false)) {
    final class OxphpIniPutBackWindowHandler
    {
        public function __invoke(): bool
        {
            return false;
        }

        public function __destruct()
        {
            OxphpIniPutBackProbe::$windowHandlerReleased = true;
        }
    }

    final class OxphpIniPutBackHandlerSetter
    {
        public function __destruct()
        {
            OxphpIniPutBackProbe::$handlerSetterRan = true;
            set_error_handler(new OxphpIniPutBackWindowHandler());
        }
    }
}

OxphpIniPutBackProbe::$handlerSetterRan = false;
OxphpIniPutBackProbe::$windowHandlerReleased = false;

$earlier = static fn (): bool => false;
OxphpIniPutBackProbe::$earlierHandler = $earlier;
set_error_handler($earlier);
set_error_handler(static fn (): bool => false);

// Both calls are deprecated; the deprecations are not what this is about.
@ini_set('assert.callback', 'strlen');
$setter = new OxphpIniPutBackHandlerSetter();
@assert_options(ASSERT_CALLBACK, static function () use ($setter): void {
});
unset($setter);

echo 'set';
