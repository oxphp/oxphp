<?php

declare(strict_types=1);

// Inner self-request for fibers/test_fatal_closing_a_session_no_request_holds.
//
// Has the end of the request open a session again once it has given its own back,
// and leave it to the worker to close, through a save handler whose close()
// fatals. From PHP 8.5 the backtrace of a fatal an error handler took over keeps
// the arguments of the call it was raised in, and the end of the request lets go
// of it after the session: the destructor that opens one runs there. Before 8.5
// it runs as that call returns, and the session is the request's own.
//
// Headers are out by then, so nothing the session needs can be set that late.

require_once __DIR__ . '/session_close_fatal_handler.php';

if (!class_exists('OxphpSessionOpener', false)) {
    final class OxphpSessionOpener
    {
        public function __destruct()
        {
            if (session_start()) {
                OxphpDestructProbe::mark('session_opened');
            }
        }
    }
}

ini_set('display_errors', '0');
ini_set('zend.exception_ignore_args', '0');
ini_set('session.use_cookies', '0');
ini_set('session.cache_limiter', '');
session_set_save_handler(new OxphpSessionCloseFatalHandler(), false);

echo 'went on';

// Nothing may raise an error after this one: any error lets go of the backtrace.
set_error_handler(static fn (): bool => true);
(static function (OxphpSessionOpener $opener): void {
    trigger_error('oxphp-session-opener: taken over by the error handler', E_USER_ERROR);
})(new OxphpSessionOpener());
restore_error_handler();
