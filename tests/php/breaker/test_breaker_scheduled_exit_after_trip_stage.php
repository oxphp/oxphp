<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// Stages a request parked beside the run of fatals that follows: see
// breaker_parked_schedules_exit.php. Its connection is kept in a static
// property, which outlives this request on the worker, so that its client is
// still there when the worker ends it.

if (!class_exists('BreakerParkedExitHolder', false)) {
final class BreakerParkedExitHolder
{
    /** @var resource|null */
    public static $sock = null;
}
}

$t = new TestCase('breaker_scheduled_exit_after_trip_stage', 'breaker');

$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
$t->assertTrue("the parked request's connection opened ({$errstr})", $sock !== false);
if ($sock !== false) {
    fwrite($sock, "GET /tests/breaker/breaker_parked_schedules_exit.php HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    BreakerParkedExitHolder::$sock = $sock;
}

// Parked, so the worker takes the request above and parks it in turn before
// the fatals arrive.
oxphp_sleep(0.5);

$t->done();
