<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('mysqli_failed_connect_on_a_closed_object_returns_false', 'hooksdb');

// A connect that fails on a closed mysqli object returns false with errors not
// reported, as mysqli's own does, and leaves the object closed. What the hook
// reads after a call must not raise the Error a closed object raises when asked
// for its connection.
$host = getenv('DB_MYSQL_HOST') ?: 'hooksdb-mysql';
$user = getenv('DB_USER') ?: 'appuser';
$pass = getenv('DB_PASS') ?: 'apppass';
$name = getenv('DB_NAME') ?: 'appdb';

mysqli_report(MYSQLI_REPORT_OFF);
try {
    $m = new mysqli($host, $user, $pass, $name);
    $m->close();
    $threw = '';
    // mysqlnd warns of a failed connect whatever the report mode; this request's
    // handler would turn that into an exception.
    set_error_handler(static fn (): bool => true, E_WARNING);
    try {
        $result = $m->connect($host, $user, 'not-the-password', $name);
    } catch (\Throwable $e) {
        $result = null;
        $threw = get_class($e) . ': ' . $e->getMessage();
    } finally {
        restore_error_handler();
    }
    $t->assertSame("connect() returned false: {$threw}", [$result, $threw], [false, '']);
    $t->assertTrue('and failed for the reason given it', mysqli_connect_errno() !== 0);
} finally {
    // The mode is the thread's: put back for whatever runs on it next.
    mysqli_report(MYSQLI_REPORT_ERROR | MYSQLI_REPORT_STRICT);
}

$t->done();
