<?php

// For the workeroutside profile: a session save handler of the application's, on
// top of PHP's own, a session name, a session setting PHP deprecates, which PHP
// says so about every time the directive's value is applied, and then the error
// handler an application installs as it boots — configuration first, as most do.
// The deprecation is shown, which sends the headers: the session module refuses a
// change of its settings after that.
// The handler silences an error of its own with `@`, as handlers often do, which
// writes error_reporting into the set of changed directives.
//
// Each call is recorded with whether a request was running: what the worker runs
// between requests, and as it takes the boot's settings for the baseline before
// the first one, is no request's.

final class OxphpIniIdleProbe
{
    /** @var list<array{outside: bool, message: string}> */
    public static array $calls = [];
    public static int $baseline = 0;
    public static string $sessionName = '';
    public static bool $bootSentHeaders = false;
    public static string $bootId = '';
    public static int $handlerOpens = 0;
    public static int $assertCalls = 0;
}

// Each method it inherits calls the module that stood when a handler was
// registered: PHP's files handler, for the bootstrap's.
final class OxphpIniIdleSaveHandler extends SessionHandler
{
    public function open(string $path, string $name): bool
    {
        OxphpIniIdleProbe::$handlerOpens++;

        return parent::open($path, $name);
    }
}

// Its destructor runs as the worker stops, and says so in a file named after the
// worker's boot.
final class OxphpIniIdleFarewell
{
    public static function file(string $bootId): string
    {
        return sys_get_temp_dir() . '/oxphp-workeroutside-stopped-' . $bootId;
    }

    public function __destruct()
    {
        file_put_contents(self::file(OxphpIniIdleProbe::$bootId), '1');
    }
}

OxphpIniIdleProbe::$bootId = bin2hex(random_bytes(6));
$oxphpIniIdleFarewell = new OxphpIniIdleFarewell();

// Run as the worker stops, past its loop, over more than one page of the VM stack
// (256 KB): left with its top on a page that is not the current one, the stack
// would be written past its end.
register_shutdown_function($oxphpIniIdleDescend = static function (int $left) use (&$oxphpIniIdleDescend): void {
    if ($left > 0) {
        $oxphpIniIdleDescend($left - 1);
    }
}, 8000);
// Before anything is output, which the session module requires of it: the
// baseline of session.save_handler is then "user".
session_set_save_handler(new OxphpIniIdleSaveHandler(), true);

// A string of its own, which nothing but the directive holds.
$oxphpIniIdleName = random_int(100000, 999999);
OxphpIniIdleProbe::$sessionName = 'OXIDLE' . $oxphpIniIdleName;
ini_set('session.name', 'OXIDLE' . $oxphpIniIdleName);

// Made at runtime: OPcache keeps a literal for good, and the baseline leaves such
// a value alone instead of applying it again.
ini_set('session.sid_length', (string) random_int(48, 48));

// The directive takes a name only, so an object goes over it: assert() calls the
// object, and the directive goes on reading the name — made at runtime, as above.
ini_set('assert.callback', 'oxidle' . $oxphpIniIdleName);
assert_options(ASSERT_CALLBACK, static function (): void {
    OxphpIniIdleProbe::$assertCalls++;
});

set_error_handler(static function (int $no, string $message): bool {
    OxphpIniIdleProbe::$calls[] = [
        'outside' => Fiber::getCurrent() === null,
        'message' => $message,
    ];
    @$oxphpIniIdleUnset;

    return true;
});

OxphpIniIdleProbe::$baseline = error_reporting();
OxphpIniIdleProbe::$bootSentHeaders = headers_sent();
