<?php

declare(strict_types=1);

// An error handler that a destructor run by the ini put-back sets and then calls
// is let go of as the put-back ends, and is not left standing for the worker by
// a fatal later in the request.
//
// The same shape as test_ini_put_back_lets_go_of_an_error_handler_it_sets, with
// a warning after the set, so the handler is called, and a throw after that. The
// exception is reported once the put-back is over, and its __toString() has a
// fatal. A call of the put-back's handler counted among the request's own is one
// such a fatal is taken to have cut short: with the application's slot empty,
// the handler would be put in it, one reference short, for every later request
// on the worker to call after it is freed. The application's handler mask is
// left non-zero for that, as set_error_handler(null) leaves the last one set.
// The suite line expects the 500 the fatal answers; the probe on the next lines
// reads the rest.

require_once __DIR__ . '/ini_put_back_probe.php';
require_once __DIR__ . '/../engine_fatal.php';

set_error_handler(static fn (): bool => false);
set_error_handler(null);
set_exception_handler(null);

if (!class_exists('OxphpIniPutBackHandlerCaller', false)) {
    final class OxphpIniPutBackCalledHandler
    {
        public function __invoke(): bool
        {
            OxphpIniPutBackProbe::$calledHandlerCalls++;

            return true;
        }

        public function __destruct()
        {
            OxphpIniPutBackProbe::$calledHandlerReleased = true;
        }
    }

    final class OxphpIniPutBackStringFatal extends \RuntimeException
    {
        public function __toString(): string
        {
            OxphpIniPutBackProbe::$toStringRan = true;
            engine_fatal('OxphpFatalInTheToStringOfAnExceptionTheIniPutBackThrew');
        }
    }

    final class OxphpIniPutBackHandlerCaller
    {
        public function __destruct()
        {
            set_error_handler(new OxphpIniPutBackCalledHandler());
            trigger_error('raised by a destructor the ini put-back ran', E_USER_WARNING);
            OxphpIniPutBackProbe::$callsInTheWindow = OxphpIniPutBackProbe::$calledHandlerCalls;
            throw new OxphpIniPutBackStringFatal('thrown by a destructor the ini put-back ran');
        }
    }
}

OxphpIniPutBackProbe::$calledHandlerCalls = 0;
OxphpIniPutBackProbe::$callsInTheWindow = null;
OxphpIniPutBackProbe::$calledHandlerReleased = false;
OxphpIniPutBackProbe::$toStringRan = false;

// Both calls are deprecated; the deprecations are not what this is about.
@ini_set('assert.callback', 'strlen');
$caller = new OxphpIniPutBackHandlerCaller();
@assert_options(ASSERT_CALLBACK, static function () use ($caller): void {
});
unset($caller);

echo 'set';
