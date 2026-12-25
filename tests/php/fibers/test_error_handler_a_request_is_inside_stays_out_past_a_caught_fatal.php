<?php

declare(strict_types=1);

// While a request is parked inside its error handler, in the destructor of a
// variable of the handler's own that PHP runs as the call returns, the worker has
// no handler: the park cannot be told from code run once the call is over. It
// called that handler itself before, for an error in a destructor it ran between
// two requests, and that call returned: a fatal that PHP catches itself while
// there is no handler did not cut it short, and does not put the handler back.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';
require_once __DIR__ . '/destruct_probe.php';

$marks = ['left_destructed', 'compile-failed'];
OxphpDestructProbe::reset($marks);
$t = new TestCase('error_handler_a_request_is_inside_stays_out_past_a_caught_fatal', 'fibers');

$run = bin2hex(random_bytes(4));
$fixture = '/tests/fibers/fixture_header_callback_left_fatal.php?do=caught';
$heard = [];
$hear = static function (int $severity, string $message) use (&$heard, $run, $fixture): bool {
    if (str_ends_with($message, $run)) {
        $heard[] = $message;
    }
    if ($message === "outer-$run") {
        $leaving = new class (static function () use ($fixture, $run): void {
            fiber_inner_request($fixture, 10.0);
            fiber_inner_request("$fixture&run=second-$run", 10.0);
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
fiber_inner_request("$fixture&run=first-$run", 10.0);
trigger_error("outer-$run", E_USER_WARNING);
restore_error_handler();

$t->assertTrue('PHP caught a fatal between two requests', OxphpDestructProbe::destructed('compile-failed'));
$t->assertSame(
    'the worker had the handler before this request was inside it, and not then',
    $heard,
    ["between-first-$run", "outer-$run"]
);
$ref = WeakReference::create($hear);
unset($hear);
$t->assertTrue('the handler is freed once it is taken off', $ref->get() === null);

foreach (['', "first-$run", "second-$run"] as $name) {
    $file = sys_get_temp_dir() . "/oxphp-left-$name";
    if (is_file($file)) {
        unlink($file);
    }
}
OxphpDestructProbe::reset($marks);
$t->done();
