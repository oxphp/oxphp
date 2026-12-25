<?php

declare(strict_types=1);

// PHP takes an error handler off the thread for the length of its call, so that an
// error raised inside it is not handed back to it. A fatal that PHP caught itself
// earlier in the request leaves that as it is, also for a handler that waits inside
// its call: whether the call goes on cannot be told from outside while it waits in
// the destructor of a variable of the handler's own, which PHP runs as the call
// returns and before it puts the handler back, and it does.
//
// ?run=<run> is the request it is in, which answers 500, as one does that a fatal
// was caught in.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/destruct_probe.php';

if (isset($_GET['run'])) {
    $run = (string) $_GET['run'];
    $heard = [];
    $shown = '';
    $hear = static function (int $severity, string $message) use (&$heard, &$shown, $run): bool {
        if (str_ends_with($message, $run)) {
            $heard[] = $message;
        }
        if ($message === "outer-$run") {
            $leaving = new class (static function () use (&$shown, $run): void {
                usleep(20_000); // parks this request
                ob_start();
                ini_set('display_errors', '1');
                trigger_error("inside-$run", E_USER_WARNING);
                ini_set('display_errors', '0');
                $shown = (string) ob_get_clean();
            }) {
                public function __construct(private readonly Closure $then)
                {
                }

                public function __destruct()
                {
                    ($this->then)();
                }
            };
        }

        return true;
    };
    set_error_handler($hear);
    ini_set('display_errors', '0');

    $file = sys_get_temp_dir() . '/oxphp-left-' . bin2hex(random_bytes(4));
    $caught = new OxphpCompileFatalOnRelease($file);
    unset($caught);
    unlink($file);

    trigger_error("outer-$run", E_USER_WARNING);
    trigger_error("after-$run", E_USER_WARNING);
    restore_error_handler();
    echo json_encode(['heard' => $heard, 'shown' => $shown]);

    return;
}

OxphpDestructProbe::reset(['compile-failed']);
$t = new TestCase('error_handler_waiting_past_a_caught_fatal_stays_out_of_itself', 'fibers');

$run = bin2hex(random_bytes(4));
$body = fiber_inner_request('/tests/fibers/' . basename(__FILE__) . "?run=$run", 10.0);
$said = json_decode($body, true);

$t->assertTrue('PHP caught a fatal in the request', OxphpDestructProbe::destructed('compile-failed'));
$t->assertSame(
    'its handler is not called from inside its own call, and is back once that has returned',
    $said['heard'] ?? $body,
    ["outer-$run", "after-$run"]
);
$t->assertContains('PHP reports the error raised inside it itself', (string) ($said['shown'] ?? ''), "inside-$run");

OxphpDestructProbe::reset(['compile-failed']);
$t->done();
