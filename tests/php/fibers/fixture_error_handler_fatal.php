<?php

declare(strict_types=1);

// Inner self-request for fibers/test_error_handler_outlives_a_fatal_inside_it.
//
// Raises a warning under the error handler that stands on the worker, or, with
// ?own=1, under one it installs over that one, or, with ?magic=1, under one it
// installs that is reached through __call(). The handler fatals on it
// (OxphpErrorHandlerFatalProbe::handler()), so the request ends inside the call.
//
//   ?nested=1  has the handler install another inside its call first, and raise
//              the error that one fatals on.
//   ?nestedfiber=1  the same, that error raised in a Fiber.
//   ?set=1     has the handler install another inside its call and fatal itself:
//              the one it installed is then the one that stands.
//   ?none=1    has the handler take itself off inside its call and fatal.
//   ?pair=1    has the handler install another inside its call, raise an error
//              that one hears, take it off again and fatal.
//   ?many=1    first sets, calls and takes off eight handlers, one after another.
//   ?park=1    has the handler park inside its call, as it returns.
//   ?refused=1 raises an E_USER_ERROR that the handler leaves to PHP, which ends
//              the request for it once the call has returned.
//   ?fiber=1   raises the warning inside a Fiber of its own.
//   ?suspended=1  has the handler suspend the Fiber it is called in, sets a handler
//              and takes it off again outside, and fatals there.
//   ?dropped=1 raises one the handler returns from, takes the handler off, and
//              fatals with no call of it running.
//   ?waits=1   raises one the handler returns from, parks until the test lets it
//              go on, and fatals with no call of it running.
//   ?waits=1&get=1  the same, parked in a __get() called where the error was raised.

require_once __DIR__ . '/error_handler_fatal_probe.php';

ini_set('display_errors', '0');

$run = (string) ($_GET['run'] ?? '?');
if (isset($_GET['own'])) {
    set_error_handler(OxphpErrorHandlerFatalProbe::handler('own', $run));
}

if (isset($_GET['magic'])) {
    set_error_handler(OxphpErrorHandlerFatalProbe::magicHandler($run));
}

if (isset($_GET['many'])) {
    for ($i = 0; $i < 8; $i++) {
        set_error_handler(static fn (): bool => $i >= 0);
        trigger_error("operation-$run", E_USER_WARNING);
        restore_error_handler();
    }
}

if (isset($_GET['suspended'])) {
    $fiber = new Fiber(static fn () => trigger_error("suspend-$run", E_USER_WARNING));
    $fiber->start();
    set_error_handler(static fn (): bool => true);
    restore_error_handler();
    oxphp_destruct_probe_fatal();
}

if (isset($_GET['dropped']) || isset($_GET['waits'])) {
    $wait = static function (): void {
        OxphpDestructProbe::mark('handler_parked');
        for ($i = 0; $i < 300 && !OxphpDestructProbe::destructed('go_on_1'); $i++) {
            usleep(10_000);
        }
    };
    if (isset($_GET['get'])) {
        $waiting = new class ($wait) {
            public function __construct(private \Closure $wait)
            {
            }

            public function __get(string $name): int
            {
                ($this->wait)();

                return 0;
            }
        };
        // PHP's own warning, raised in this frame: one of trigger_error() is
        // raised in that call's.
        $none = [];
        $value = $none["heard-$run"];
        $value = $waiting->value;
        oxphp_destruct_probe_fatal();
    }
    $raise = static fn () => trigger_error("heard-$run", E_USER_WARNING);
    isset($_GET['fiber']) ? (new Fiber($raise))->start() : $raise();
    if (isset($_GET['dropped'])) {
        set_error_handler(null);
    } else {
        $wait();
    }
    oxphp_destruct_probe_fatal();
}

$mode = 'fatal';
foreach (['nested', 'nestedfiber', 'set', 'none', 'pair', 'park', 'refused'] as $name) {
    if (isset($_GET[$name])) {
        $mode = $name;
    }
}
$raise = static fn () => trigger_error("$mode-$run", $mode === 'refused' ? E_USER_ERROR : E_USER_WARNING);
isset($_GET['fiber']) ? (new Fiber($raise))->start() : $raise();

echo $mode === 'park' ? 'went on' : 'not reached';
