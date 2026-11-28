<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// In traditional mode, with two PHP threads: the end of a request puts the
// process back to the server's file mode mask only if that request set one, and
// to the server's mask, not to one another request was holding.
//
// The mask is the whole process's; PHP keeps, per thread, the mask it found the
// first time umask() was called there, and puts it back at the end of every
// later request on that thread. A thread whose first umask() — a read is
// enough — came while a request on another thread held umask(0) took that 0 for
// its own and put it back at the end of each of its requests from then on, until
// the server was restarted.
//
// This request runs on one thread and holds umask(0) while it asks for requests
// that land on the other one, the only one free.

$t = new TestCase('umask_ends_with_its_request', 'locale');

$kernelMask = static function (): ?int {
    $status = (string) file_get_contents('/proc/thread-self/status');
    return preg_match('/^Umask:\s+([0-7]+)$/m', $status, $m) === 1 ? octdec($m[1]) : null;
};

$created = static function (): array {
    $path = sys_get_temp_dir() . '/oxphp-umask-' . bin2hex(random_bytes(6));
    touch($path);
    mkdir($path . '.d');
    clearstatcache();
    $modes = ['file' => fileperms($path) & 0777, 'dir' => fileperms($path . '.d') & 0777];
    unlink($path);
    rmdir($path . '.d');
    return $modes;
};

$other = static function (string $op) use ($t): array {
    $ch = curl_init('http://127.0.0.1/tests/umask/fixture_umask.php?op=' . $op);
    curl_setopt_array($ch, [CURLOPT_RETURNTRANSFER => true, CURLOPT_TIMEOUT => 10]);
    $body = curl_exec($ch);
    $decoded = is_string($body) ? json_decode($body, true) : null;
    $t->assertType("the request on the other thread answered ($op)", $decoded, 'array');
    $t->assertTrue(
        "the request ($op) ran on the other thread",
        is_array($decoded) && is_int($decoded['worker'] ?? null) && $decoded['worker'] !== oxphp_worker_id()
    );
    return is_array($decoded) ? $decoded : [];
};

$server = $kernelMask();
$t->assertTrue('the server\'s mask is one umask(0) changes', is_int($server) && $server !== 0);
$serverModes = ['file' => 0666 & ~$server, 'dir' => 0777 & ~$server];

$old = umask(0);
$t->assertSame('umask(0) returns the server\'s mask', $old, $server);

$read = $other('read');
$t->assertSame('umask() on the other thread reads the server\'s mask, not this request\'s', $read['umask'] ?? null, $server);

umask($old);
$first = $other('create');
$second = $other('create');
$t->assertSame('the requests ran on one thread', [$first['worker'] ?? null, $second['worker'] ?? null], [$read['worker'] ?? null, $read['worker'] ?? null]);
$t->assertSame('the next request on that thread creates under the server\'s mask', $first['created'] ?? null, $serverModes);
$t->assertSame('and so does the one after it', $second['created'] ?? null, $serverModes);

$set = $other('set0');
$t->assertSame('a request on the other thread sets umask(0)', $set['umask'] ?? null, $server);
$after = $other('create');
$t->assertSame('the end of that request puts back the server\'s mask', $after['created'] ?? null, $serverModes);

umask(0);
$other('noop');
$t->assertSame('the end of a request that set no mask leaves this request\'s', $kernelMask(), 0);
$t->assertSame('this request still creates under its own mask', $created(), ['file' => 0666, 'dir' => 0777]);
umask($old);

$t->done();
