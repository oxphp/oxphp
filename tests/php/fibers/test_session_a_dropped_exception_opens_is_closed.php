<?php

declare(strict_types=1);

// An exception thrown by PHP the worker runs between two slices is dropped ahead of
// the next one, which runs the exception's own destructor. A session that opens there
// belongs to no request: it is written and closed first, and not left to the request
// that runs next, with its data and its lock. So is one that opens as that session goes:
// an object in it throws another such exception.
//
// The line before this one left a task that holds an object whose destructor throws
// such an exception; it is released while this request is parked.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/session_left_open_probe.php';

$t = new TestCase('session_a_dropped_exception_opens_is_closed', 'fibers');

$file = sys_get_temp_dir() . '/oxphp-parked-session';
$t->assertFalse('nothing was released ahead of this request', is_file($file));
OxphpSessionLeftOpenHandler::$calls = [];

for ($i = 0; $i < 250 && !is_file($file); $i++) {
    usleep(20_000);
    clearstatcache();
}
@unlink($file);

$t->assertSame('this request is in no session', [session_status(), session_id()], [PHP_SESSION_NONE, '']);
$t->assertSame('and has none of its data', $_SESSION ?? null, null);
$t->assertSame(
    'both sessions were closed as any other',
    OxphpSessionLeftOpenHandler::$calls,
    ['open', 'write', 'close', 'open', 'write', 'close']
);

$t->done();
