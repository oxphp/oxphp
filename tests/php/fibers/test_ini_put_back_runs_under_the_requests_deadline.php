<?php

declare(strict_types=1);

// What a request's end runs as its ini is put back runs under that request's
// time limit, whichever directive is put back first. Without it, a destructor
// that never returns would hold the worker for good.
//
// This request sets a time limit of one second, and only then leaves a
// destructor that spins for three as the assert callback — so max_execution_time
// comes before assert.callback in the set of changed directives, and is put back
// first. Putting it back stops the engine's timer; the request's own deadline
// has to be armed again for the destructor that putting assert.callback back
// runs next. The deadline ends the destructor, which retires the worker as any
// fatal in a put-back does, and the request is answered as any request out of
// time is, so the suite line expects 504; the probe on the next line reads that
// the destructor started and did not finish, and that the worker was recycled
// on its own schedule.

require_once __DIR__ . '/ini_put_back_probe.php';

set_error_handler(null);
set_exception_handler(null);

if (!class_exists('OxphpIniPutBackSpinner', false)) {
    final class OxphpIniPutBackSpinner
    {
        public function __destruct()
        {
            $state = json_decode((string) file_get_contents(OxphpIniPutBackProbe::DEADLINE_STATE), true);
            $state['started'] = true;
            file_put_contents(OxphpIniPutBackProbe::DEADLINE_STATE, json_encode($state));

            $end = microtime(true) + 3.0;
            while (microtime(true) < $end) {
            }

            $state['finished'] = true;
            file_put_contents(OxphpIniPutBackProbe::DEADLINE_STATE, json_encode($state));
        }
    }
}

file_put_contents(OxphpIniPutBackProbe::DEADLINE_STATE, json_encode([
    'started' => false,
    'finished' => false,
    'scheduled' => oxphp_ini_put_back_scheduled_recycles(),
]));

set_time_limit(1);

// Both calls are deprecated; the deprecations are not what this is about.
@ini_set('assert.callback', 'strlen');
$spinner = new OxphpIniPutBackSpinner();
@assert_options(ASSERT_CALLBACK, static function () use ($spinner): void {
});
unset($spinner);

echo 'set';
