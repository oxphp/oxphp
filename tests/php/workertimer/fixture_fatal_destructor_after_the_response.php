<?php

declare(strict_types=1);

// Leaves objects whose destructors leave another behind every time one is let go
// of: one in $_GET registers a shutdown function that holds the next, and that
// one puts another into $_GET and opens an output buffer. The worker recovers
// from a fatal error in anything it lets go of between two requests, but goes
// back over what that leaves a bounded number of times only, so the last buffer
// is still open as it resets the thread for the next request. The reset ends the
// buffer, and the fatal error its handler ends in leaves the worker's serve loop
// by a long jump. A fatal in the cycle collection the worker runs every hundredth
// request would not: that one retires the worker through the end of the loop.
//
// Before that the handler registers a shutdown function, as code that defers
// its work to the end of the script does. Registered where no request is
// running, it is left on the thread when the fatal error ends the loop, and the
// worker script's own shutdown runs it. It runs PHP code for longer than any
// limit the check uses, and says in the log when it started, when it had run for
// a second, and whether it reached its end.
//
// The request raises its own limit first, so that a fatal that names it rather
// than the profile's two seconds would say the worker script was left on that
// request's limit. And it arms the code after the oxphp_worker() call in the
// worker entry script, which the long jump skips: ?action=after_loop, served by
// the worker that replaces this one, says whether that code ran, and whether the
// mark it takes down on its way is still there.
//
// Driven by tests/scripts/verify_worker_shutdown_is_timed_after_a_bailout.sh, not
// by a suite. Included inside the worker's handler, where $requestCount is in
// scope.

require_once __DIR__ . '/../engine_fatal.php';
require_once __DIR__ . '/../fibers/after_loop_probe.php';

header('Content-Type: application/json');

if (($_GET['action'] ?? '') === 'after_loop') {
    clearstatcache();
    echo json_encode([
        'request_count' => $requestCount,
        'armed' => is_file(OxphpAfterLoop::armed()),
        'after_loop' => is_file(OxphpAfterLoop::ran()) ? file_get_contents(OxphpAfterLoop::ran()) : null,
    ]);
    return;
}

if (!class_exists('OxphpWorkerTimerLeavesAnother', false)) {
    final class OxphpWorkerTimerLeavesAnother
    {
        public function __construct(private bool $inGet)
        {
        }

        public function __destruct()
        {
            $next = new self(!$this->inGet);
            if ($this->inGet) {
                register_shutdown_function(static function () use ($next): void {
                });
                return;
            }
            $_GET['leaves_another'] = $next;
            ob_start(self::endsInAFatal(...));
        }

        private static function endsInAFatal(string $buffer): string
        {
            register_shutdown_function(static function (): void {
                $start = microtime(true);
                error_log('oxphp-worker-shutdown-probe: started');
                $saidSecond = false;
                while (($ran = microtime(true) - $start) < 8.0) {
                    if (!$saidSecond && $ran >= 1.0) {
                        error_log('oxphp-worker-shutdown-probe: still running after 1s');
                        $saidSecond = true;
                    }
                }
                error_log(sprintf('oxphp-worker-shutdown-probe: finished after %.1fs', $ran));
            });
            engine_fatal('OxphpWorkerTimerHandlerFatal');

            return $buffer;
        }
    }
}

set_time_limit(7);
OxphpAfterLoop::arm();
$_GET['leaves_another'] = new OxphpWorkerTimerLeavesAnother(true);

echo json_encode(['left' => true, 'request_count' => $requestCount]);
