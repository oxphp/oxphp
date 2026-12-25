<?php

declare(strict_types=1);

// Parks for longer than the block it is staged for takes, with a shutdown
// function that schedules the worker's exit. When the breaker retires the
// worker, the worker ends this request at its park, and the shutdown function
// runs then: after the serve loop has stopped for the breaker.

register_shutdown_function(static function (): void {
    OxPHP\Server\Worker::current()->scheduleExit();
});

oxphp_sleep(30.0);

echo "not reached in the suite\n";
