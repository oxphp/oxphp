<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

use OxPHP\Server\Worker;

// A umask() made with no request in flight — here by a Shared\Pool's $destroy,
// which the idle-timeout eviction runs on a worker waiting for its next request —
// is the whole process's mask until the worker puts the server's back. It does
// so before it goes on waiting, not when its next request starts: until then
// every thread of the server creates files under it.
//
// This profile runs two workers and no runtime hooks. This request blocks the
// worker it runs on for as long as it lasts, so the fixture lands on the other
// one, which then waits; the mask is read here, from a request that sets none.

$t = new TestCase('umask_outside_a_request', 'worker');

$run = bin2hex(random_bytes(4));
$me = Worker::current()->id();
$record = sys_get_temp_dir() . "/oxphp-pool-idle-umask-$run";

/** One request to this server, read to its end. */
$get = static function (string $query): string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return "connect failed: $errstr";
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/worker/fixture_shared_pool_idle.php?$query HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    $resp = (string) stream_get_contents($sock);
    fclose($sock);

    return $resp;
};

/** The process's mask as the kernel holds it, read without umask(). */
$kernelMask = static function (): ?int {
    $status = (string) file_get_contents('/proc/thread-self/status');
    return preg_match('/^Umask:\s+([0-7]+)$/m', $status, $m) === 1 ? octdec($m[1]) : null;
};

$server = $kernelMask();
$t->assertTrue('the process has a mask to read', $server !== null);

$resp = $get("case=umask&run=$run");
$owner = preg_match('/^OK worker=(\d+)$/m', $resp, $m) ? (int) $m[1] : null;
$t->assertTrue('the fixture ran on the other worker', $owner !== null && $owner !== $me);

// Blocks this worker, on purpose: nothing reaches the other one meanwhile.
$deadline = microtime(true) + 5.0;
while (!is_file($record) && microtime(true) < $deadline) {
    usleep(50_000);
}
$t->assertTrue('the idle slot was destroyed while its worker waited', is_file($record));
usleep(300_000);                            // past the end of $destroy, back into the wait
clearstatcache();

$t->assertSame("the destroy callback's umask(0) replaced the server's mask", (int) file_get_contents($record), $server);
$t->assertSame("the process has the server's mask while that worker waits", $kernelMask(), $server);
@unlink($record);

// The other worker's next request starts with the server's mask in any case, so
// a failure above does not carry into the tests after this one.
$get("case=none&run=$run");
$t->done();
