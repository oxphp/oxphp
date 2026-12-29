<?php

declare(strict_types=1);

// A fatal in a Fiber that the put-back of a request's ini resumes leaves that
// request's error handler with every reference it had.
//
// The put-back runs with no error handler in place, and the Fiber's code had
// called the request's before it was suspended. With none standing, a call that is
// over reads as one a fatal cut short, whose reference on the handler PHP never
// gives back. Given back here, it was one the handler still had: it was freed at
// the end of this request while the worker still named it as its error handler.
//
// Between the call and the put-back the server must not have let go of what it
// keeps of the request's calls, which it does as the request ends. So the Fiber is
// started past that, by a destructor the backtrace of a fatal error holds back.
// PHP keeps one from 8.5; on 8.4 the Fiber starts within the request, and this
// passes either way.
//
// The fatal answers 500 and retires the worker. A stream left open tells what
// became of the handler, as the worker closes it on its way out: no destructor
// would, since a fatal has PHP count every object's as called. The probe on the
// next line reads it.

require_once __DIR__ . '/ini_put_back_probe.php';
require_once __DIR__ . '/../engine_fatal.php';

if (!class_exists('OxphpPutBackHandler', false)) {
    final class OxphpPutBackHandler
    {
        public static int $calls = 0;

        public function __invoke(): bool
        {
            self::$calls++;

            return true;
        }
    }

    final class OxphpPutBackResumer
    {
        public ?Fiber $fiber = null;

        public function __destruct()
        {
            $this->fiber?->resume();
        }
    }

    final class OxphpPutBackStarter
    {
        public function __construct(private ?OxphpPutBackResumer $resumer)
        {
        }

        public function __destruct()
        {
            $this->resumer->fiber = new Fiber(static function (): void {
                echo $undefined;
                Fiber::suspend();
                engine_fatal('OxphpFatalInAFiberTheIniPutBackResumed');
            });
            $this->resumer->fiber->start();
            $this->resumer = null;
        }
    }

    final class OxphpPutBackWitness
    {
        /** @var resource */
        public $context;
        /** @var resource */
        public static $stream;
        public static WeakReference $handler;

        public function stream_open(): bool
        {
            return true;
        }

        public function stream_close(): void
        {
            file_put_contents(OxphpIniPutBackProbe::HANDLER_STATE, json_encode([
                'calls' => OxphpPutBackHandler::$calls,
                'whole' => self::$handler->get() !== null,
            ]));
        }
    }
    stream_wrapper_register('oxphpputback', OxphpPutBackWitness::class);
}

set_error_handler(null); // an earlier line's can still stand, and TestCase has one that throws, for @ too
set_exception_handler(null);
@unlink(OxphpIniPutBackProbe::HANDLER_STATE);

// Not for deprecations, which the calls below raise: one more call of the handler
// would tell the server that the one in the Fiber is over.
$handler = new OxphpPutBackHandler();
OxphpPutBackWitness::$handler = WeakReference::create($handler);
OxphpPutBackWitness::$stream = fopen('oxphpputback://', 'r');
set_error_handler($handler, E_WARNING | E_USER_ERROR);
unset($handler);

$resumer = new OxphpPutBackResumer();
@ini_set('assert.callback', 'strlen');
@assert_options(ASSERT_CALLBACK, static function () use ($resumer): void {
});

ini_set('zend.exception_ignore_args', '0');
$raise = static function (OxphpPutBackStarter $held): void {
    @trigger_error('kept with its backtrace', E_USER_ERROR);
};
$raise(new OxphpPutBackStarter($resumer));
unset($resumer);

echo 'set';
