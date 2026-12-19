<?php

declare(ticks=1);

// Enters the serve loop from inside a declare(ticks) function, for the length of
// which PHP blocks fiber switching, and leaves what starting a Fiber says once
// that function has returned. It does not guard itself against being entered again:
// PHP does, by the mark of a running call. And registers a shutdown function ahead
// of the loop, which PHP runs as the first request ends.

register_shutdown_function(static function (): void {
    touch(sys_get_temp_dir() . '/oxphp-entry-loop-in-a-tick.boot');
});

// One that is registered too but not running as the loop is entered.
require_once __DIR__ . '/../public/tests/fibers/tick_probe.php';
register_tick_function([OxphpTickProbe::class, 'tick']);

$enter = static function () use ($serve): void {
    oxphp_worker($serve);
};
// The call after this one takes it off, ahead of the next tick.
register_tick_function($enter);
unregister_tick_function($enter);

try {
    (new Fiber(static fn () => null))->start();
    $said = 'started';
} catch (FiberError $e) {
    $said = $e->getMessage();
}
file_put_contents(sys_get_temp_dir() . '/oxphp-entry-loop-in-a-tick.said', $said);
