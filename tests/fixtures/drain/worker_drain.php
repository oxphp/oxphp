<?php
// Worker-mode fixture for tests/graceful_drain.sh. Each route parks the
// request in a different long-lived shape so the drain test can assert that
// SIGTERM cancels every one of them — and spares the short-lived one.

// What /retain keeps for the life of the worker.
final class DrainKept
{
    public static array $held = [];
}

oxphp_worker(function () {
    $path = parse_url($_SERVER['REQUEST_URI'] ?? '/', PHP_URL_PATH);
    switch ($path) {
        case '/sse': // streaming + cooperative sleep (fiber SLEEP suspend)
            header('Content-Type: text/event-stream');
            for ($i = 0; ; $i++) {
                echo "data: tick $i\n\n";
                oxphp_stream_flush();
                oxphp_sleep(0.5);
            }
            // unreachable

        case '/retain': // keeps well over the 4 MiB a worker may grow by before a
                        // request ended inside an internal function is taken to
                        // have left something behind, then streams and sleeps.
                        // The drain ends it in the worker's own sleep, which is
                        // an internal function, and the worker must not mistake
                        // that for a leak and retire itself in the middle of the
                        // shutdown.
            DrainKept::$held[] = str_repeat('k', 6 * 1024 * 1024);
            header('Content-Type: text/event-stream');
            for ($i = 0; ; $i++) {
                echo "data: tick $i\n\n";
                oxphp_stream_flush();
                oxphp_sleep(0.5);
            }
            // unreachable

        case '/await': // fiber AWAIT suspend on a promise that never settles in time
            header('Content-Type: text/event-stream');
            echo "data: awaiting\n\n";
            oxphp_stream_flush();
            oxphp_async_await(oxphp_async(function (): int {
                oxphp_sleep(3600.0);
                return 1;
            }));
            echo "data: unreachable\n\n";
            return;

        case '/empty': // streaming whose later flushes carry no bytes
            header('Content-Type: text/event-stream');
            echo "data: first\n\n";
            oxphp_stream_flush();
            for (;;) {
                oxphp_sleep(0.5);
                oxphp_stream_flush(); // nothing buffered — drain must still cancel
            }
            // unreachable

        case '/catch': // userland tries to swallow the drain bail
            header('Content-Type: text/event-stream');
            for ($i = 0; ; $i++) {
                try {
                    echo "data: tick $i\n\n";
                    oxphp_stream_flush();
                    oxphp_sleep(0.5);
                } catch (\Throwable $e) {
                    // must never swallow the shutdown bail
                }
            }
            // unreachable

        case '/bg':   // stream that finishes its response, then does background
                      // work. The closing flush inside oxphp_finish_request()
                      // must not self-cancel it while draining, and after
                      // finish the suspended fiber counts as ordinary — the
                      // soft sweep must spare it so 'bg-done' gets logged.
            header('Content-Type: text/event-stream');
            echo "data: bg-start\n\n";
            oxphp_stream_flush();
            usleep((int)($_GET['ms'] ?? 2500) * 1000); // native: spans SIGTERM
            if (isset($_GET['implicit'])) {
                // Its last event waits in an output buffer, so the flush that
                // sends it is made by oxphp_finish_request() closing that
                // buffer, before the call has finished.
                ob_implicit_flush(true);
                ob_start();
                echo "data: bg-end\n\n";
            }
            oxphp_finish_request();
            oxphp_sleep(2.0); // post-response work, cooperatively suspended
            error_log('bg-done');
            return;

        case '/bgh':  // stream whose output handler is suspended while
                      // oxphp_finish_request() closes its buffer: the drain's
                      // sweep finds it inside the call and must spare it, as
                      // it spares one past the call.
            header('Content-Type: text/event-stream');
            echo "data: bgh-start\n\n";
            oxphp_stream_flush();
            $s = (float)($_GET['s'] ?? 3);
            ob_start(static function (string $buffer) use ($s): string {
                oxphp_sleep($s); // cooperative: spans SIGTERM
                return $buffer;
            });
            echo "data: bgh-end\n\n";
            oxphp_finish_request();
            error_log('bgh-done');
            return;

        case '/bgplain': // ORDINARY (non-streaming) response finished early,
                         // then long background work. Unlike /bg this takes the
                         // early-send oneshot path: the whole response goes out
                         // at once, the connection winds down, and the live
                         // connection count reaches zero while the worker is
                         // still executing post-response work. The drain must
                         // still apply its deadline to that work.
            echo 'bgplain-start';
            oxphp_finish_request();
            oxphp_sleep((float)($_GET['post'] ?? 30));
            error_log('bgplain-done');
            return;

        case '/tight': // streaming request that never suspends: it flushes in a
                       // loop with a native usleep, so the scheduler's drain
                       // sweep never sees it. Only the stream-flush path's
                       // self-cancel can end it — and that unwind must count as
                       // an administrative drain kill, not a handler failure,
                       // or three of them in a row trip the worker's
                       // consecutive-error breaker.
            header('Content-Type: text/event-stream');
            for ($i = 0; ; $i++) {
                echo "data: tick $i\n\n";
                oxphp_stream_flush();
                usleep(20000); // native: does NOT suspend the fiber
            }
            // unreachable

        case '/abandon': // stream whose client leaves: the next write ends
                         // the request, and its shutdown function then runs
                         // far past the drain window. The deadline must still
                         // end that cleanup — the first unwind does not exempt
                         // it.
            register_shutdown_function(function () {
                error_log('abandon-cleanup-start');
                $until = microtime(true) + 60;
                while (microtime(true) < $until) {
                }
                error_log('abandon-cleanup-done');
            });
            header('Content-Type: text/event-stream');
            for ($i = 0; ; $i++) {
                echo "data: tick $i\n\n";
                oxphp_stream_flush();
                usleep(100000); // native: the client's leaving is met at a write
            }
            // unreachable

        case '/awaitcleanup': // stream ended by the soft drain whose shutdown
                              // functions then park: two sleeps and an await
                              // of a promise that has already settled. Ending
                              // the stream is all the drain does to it before
                              // its deadline, so the cleanup runs to its end,
                              // and the shutdown function after it runs too.
            $p = oxphp_async(function (): string {
                return 'settled';
            });
            register_shutdown_function(function () use ($p) {
                error_log('awaitcleanup-start');
                oxphp_sleep(0.2);
                oxphp_sleep(0.2);
                error_log('awaitcleanup-done ' . oxphp_async_await($p));
            });
            register_shutdown_function(function () {
                error_log('awaitcleanup-second');
            });
            header('Content-Type: text/event-stream');
            for ($i = 0; ; $i++) {
                echo "data: tick $i\n\n";
                oxphp_stream_flush();
                oxphp_sleep(0.5);
            }
            // unreachable

        case '/ending': // stream the soft drain ends, logging what runs after
            require __DIR__ . '/ending.php';
            return;

        case '/split': // stream that writes after the drain found it, before
                       // the interrupt ends it with the drain's error
            require __DIR__ . '/split.php';
            return;

        case '/splitend': // stream whose last statements are writes made after
                          // the drain found it, with nothing after them
            require __DIR__ . '/split_end.php';
            return;

        case '/flood': // stream for a client that reads nothing: its flush
                       // waits for room in its queue, and the soft drain must
                       // end it there
            require __DIR__ . '/flood.php';
            return;

        case '/exitlater': // ordinary request that recycles its worker once
                           // it is done, after a native wait the drain begins in
            \OxPHP\Server\Worker::current()->scheduleExit();
            usleep((int)($_GET['ms'] ?? 3000) * 1000);
            echo 'exitlater-done';
            return;

        case '/awaitblock': // ordinary request awaiting a task that sits in a
                            // native wait past the drain deadline
            $ms = (int)($_GET['ms'] ?? 15000);
            $p = oxphp_async(static function () use ($ms): string {
                usleep($ms * 1000);
                return 'awaitblock-done';
            });
            error_log('awaitblock-started');
            echo oxphp_async_await($p);
            return;

        case '/short': // ordinary request: native blocking sleep, no flush
            usleep((int)($_GET['ms'] ?? 3000) * 1000);
            echo 'short-done';
            return;

        case '/pause': // ordinary request suspended cooperatively, NO streaming —
                       // the soft drain phase must leave it alone (only the
                       // deadline sweep may kill it)
            oxphp_sleep((float)($_GET['s'] ?? 2));
            echo 'pause-done';
            return;

        case '/chdir_pause': // /pause from another directory, for Scenario N:
                             // the deadline sweep resumes it with the drain's
                             // interrupt raised on a worker that has run no
                             // PHP since, and moving it back into its directory
                             // must leave that interrupt to the request
            ini_set('display_errors', '0');
            chdir('/tmp');
            register_shutdown_function(static function (): void {
                error_log('chdir-pause-shutdown ' . getcwd() . ' ' . (error_get_last()['message'] ?? 'no error'));
            });
            error_log('chdir-pause-started');
            oxphp_sleep((float)($_GET['s'] ?? 60));
            echo 'pause-done';
            return;

        case '/poolfatal': // parks a Shared\Pool slot whose $destroy ends in a
                           // fatal error and returns, so the slot goes stale a
                           // second later on a worker with nothing in flight. A
                           // drain under way by then must not run the eviction:
                           // the fatal error would retire the worker, and the
                           // pool's monitor would boot a replacement in the
                           // middle of the shutdown.
            $pool = \OxPHP\Shared\Registry::pool('drain-idle-fatal', static fn (): \OxPHP\Shared\Pool => new \OxPHP\Shared\Pool(
                factory: static fn (): \stdClass => new \stdClass(),
                destroy: static function (\stdClass $r): void {
                    error_log('drain-idle-fatal: destroy ran');
                    // A compile error, which no error handler sees.
                    eval('abstract class DrainIdleFatal { abstract public function f() {} }');
                },
                maxSize: 1,
                idleTimeoutMs: 1000,
            ));
            $pool->acquire()->release();
            echo 'pool-parked';
            return;

        case '/writeforever': // ended by its time limit, with a shutdown function
                              // whose C loop never returns to the engine: only a
                              // write of its own can end it
            register_shutdown_function(static function (): void {
                error_log('writeforever-started');
                passthru('while :; do echo x; sleep 0.01; done');
            });
            set_time_limit(1);
            for (;;) {
            }
            // unreachable

        case '/asyncoutput': // leaves a task that waits in its own output handler and
                             // goes back to waiting whenever it is cancelled
            oxphp_async(static function (): void {
                require_once '/var/www/html/settings.php';
                drain_settings_set();
                ob_start(static function (): string {
                    error_log('asyncoutput-waiting');
                    try {
                        for (;;) {
                            try {
                                oxphp_sleep(60.0);
                            } catch (\Throwable) {
                            }
                        }
                    } finally {
                        error_log('asyncoutput-level=' . ob_get_level());
                        error_log('asyncoutput-settings=' . drain_settings());
                    }
                });
                echo 'x';
                ob_end_flush();
            });
            oxphp_sleep(0.5);
            echo 'asyncoutput-done';
            return;

        case '/unwindsettings': // ends its worker while it waits, and waits again in
                                // each output handler its end comes to: more waits
                                // than the worker resumes what it leaves for
            require_once __DIR__ . '/settings.php';
            drain_settings_set();
            for ($i = 0; $i < 8; $i++) {
                ob_start(static function (): string {
                    error_log('unwindsettings-waiting');
                    try {
                        oxphp_sleep(60.0);
                    } finally {
                        error_log('unwindsettings-settings=' . drain_settings());
                    }
                    return '';
                });
            }
            \OxPHP\Server\Worker::current()->scheduleExit();
            oxphp_sleep(60.0);
            // unreachable

        case '/spin': // CPU-bound loop: only a vm_interrupt kick can reach it
            for (;;) {
                // burn until cancelled
            }
            // unreachable

        default:
            echo 'ok';
            return;
    }
});

// What a stop that ends the worker shows in the log (Scenario S3): the code
// after oxphp_worker(), and a shutdown function it registers, which runs as the
// worker's script ends.
register_shutdown_function(static function (): void {
    error_log('worker-shutdown-function');
});
error_log('worker-loop-ended');
