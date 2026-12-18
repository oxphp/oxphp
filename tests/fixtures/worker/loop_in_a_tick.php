<?php

declare(ticks=1);

// Enters the serve loop from inside a declare(ticks) function, for the length of
// which PHP blocks fiber switching, and leaves what starting a Fiber says once
// that function has returned. And registers a shutdown function ahead of the loop,
// which PHP runs as the first request ends.

register_shutdown_function(static function (): void {
    touch(sys_get_temp_dir() . '/oxphp-entry-loop-in-a-tick.boot');
});

$served = false;
register_tick_function($enter = static function () use (&$served, $serve): void {
    if (!$served) {
        $served = true;
        oxphp_worker($serve);
    }
});
$go = 1;
unregister_tick_function($enter);

try {
    (new Fiber(static fn () => null))->start();
    $said = 'started';
} catch (FiberError $e) {
    $said = $e->getMessage();
}
file_put_contents(sys_get_temp_dir() . '/oxphp-entry-loop-in-a-tick.said', $said);
