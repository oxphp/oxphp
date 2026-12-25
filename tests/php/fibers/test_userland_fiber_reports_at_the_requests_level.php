<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// A Fiber the application starts reports errors at the request's level. PHP 8.6 seeds a
// new Fiber's level from the error_reporting directive alone, and nothing in this profile
// sets it: left unset, every Fiber here would run at 0, and an error handler that checks
// error_reporting(), as frameworks' handlers do, would skip what is raised inside it.

$t = new TestCase('userland_fiber_reports_at_the_requests_level', 'fibers');

$outside = error_reporting();
$inside = null;
(new Fiber(static function () use (&$inside): void {
    $inside = error_reporting();
}))->start();

$t->assertSame('the request reports everything', $outside, E_ALL);
$t->assertSame('a Fiber it starts reports at the same level', $inside, $outside);

$heard = [];
set_error_handler(static function (int $type, string $message) use (&$heard): bool {
    if ((error_reporting() & $type) === 0) {
        return false;
    }
    $heard[] = $message;

    return true;
});
try {
    (new Fiber(static function (): void {
        trigger_error('raised inside the Fiber', E_USER_WARNING);
    }))->start();
} finally {
    restore_error_handler();
}

$t->assertSame('a handler that checks the level hears a warning raised in it', $heard, ['raised inside the Fiber']);

$t->done();
