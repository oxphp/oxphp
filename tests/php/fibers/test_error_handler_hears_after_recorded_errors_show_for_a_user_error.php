<?php

declare(strict_types=1);

// From PHP 8.5 an error of the fatal class shows the errors PHP has kept first,
// with the application's error handler deaf to them. An E_USER_ERROR is of that
// class and need not end anything: once they are shown, the handler takes it and
// the request goes on, hearing again. Also when an output handler that showed one of
// them has set an error handler, which the request takes off later.
//
// Here an autoloader raises the E_USER_ERROR, called while PHP links a class whose
// deprecation it has kept.

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('error_handler_hears_after_recorded_errors_show_for_a_user_error', 'fibers');

$heard = [];
$hear = static function (string $as) use (&$heard): Closure {
    return static function (int $severity, string $message) use (&$heard, $as): bool {
        if ($severity !== E_DEPRECATED) {
            $heard[] = "$as:$message";
        }

        return true;
    };
};
set_error_handler($hear('first'));

$set = false;
$display = ini_set('display_errors', '1');
ob_start(static function (string $buffer) use (&$set, $hear): string {
    if (!$set && str_contains($buffer, 'getIterator')) {
        $set = true;
        set_error_handler($hear('second'));
    }

    return '';
}, 1);
$autoload = static function (string $class): void {
    if ($class === 'OxphpRecordedAutoloadMade') {
        trigger_error('raised while linking', E_USER_ERROR);
        eval('class OxphpRecordedAutoloadMade extends OxphpRecordedAutoloadParent {}');
    }
};
spl_autoload_register($autoload);
include __DIR__ . '/recorded_error_then_autoload.inc.php';
spl_autoload_unregister($autoload);
ob_end_clean();
ini_set('display_errors', (string) $display);

$while = $heard;
$heard = [];
if ($set) {
    restore_error_handler();
}
@trigger_error('after', E_USER_WARNING);
set_error_handler($hear('third'));
restore_error_handler();
@trigger_error('after another', E_USER_WARNING);
restore_error_handler();

$t->assertTrue('the class was linked', class_exists('OxphpRecordedAutoloadChild', false));
if (PHP_VERSION_ID >= 80500) {
    $t->assertTrue('an output handler that showed the kept error set a handler', $set);
    $t->assertSame('which heard the error of the autoloader', $while, ['second:raised while linking']);
}
$t->assertSame("with it off, this request's own hears again", $heard, ['first:after', 'first:after another']);

$t->done();
