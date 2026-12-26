<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// Two requests on two workers set one environment variable. The environment is
// the process's, but what each set is its own: when one of them ends, the other
// keeps its value, and once both have ended the variable is as it was before
// either set it.
//
// PHP keeps, per thread, a pointer to the string the environment held before
// its putenv() — which can be the other thread's — and puts it back when its
// request ends. Left to that, the request that set the name first would, ending
// first, remove the variable from under the other, and free its own string, which
// the other's end then puts back.
//
// Needs PHP_WORKERS = 2 and Traditional mode: the inner request runs on the
// other worker while this one waits, and a request sent after it can only run
// there once that worker has finished it, its request shutdown included.
//   first_ends_first — the inner request sets the name, then this one; the inner
//                      one ends; this one still reads its own value.
//   last_ends_first  — this request sets the name, then the inner one, which
//                      ends at once; this one reads its own value again.
//   after            — the next request: every request that set it has ended,
//                      and the variable is unset again.

$t = new TestCase('putenv_same_name_two_threads', 'async');

$mode = $_GET['mode'] ?? 'first_ends_first';
$t->meta('mode', $mode);

$name = 'OX_PUTENV_SHARED';

/** What a child process started now inherits for $name, or null if unset. */
$childSees = static function (string $name): ?string {
    $out = [];
    $rc = -1;
    exec('printenv ' . escapeshellarg($name), $out, $rc);
    return $rc === 0 ? implode("\n", $out) : null;
};

if ($mode === 'after') {
    $t->assertSame('getenv() once every request that set it has ended', getenv($name), false);
    $t->assertNull('a child process inherits nothing once they have ended', $childSees($name));
    $t->done();
}

$t->assertSame('the variable is unset before either request sets it', getenv($name), false);

$id = bin2hex(random_bytes(6));
$base = sys_get_temp_dir() . "/oxphp_putenv_shared_{$id}";
$innerFirst = $mode === 'first_ends_first';

if (!$innerFirst) {
    $t->assertTrue('putenv() here succeeds', putenv("{$name}=outer"));
}

/** Sends a request for the fixture with $query; the socket to read its response from. */
$send = static function (string $query) use ($t) {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue('inner request socket connected', $sock !== false);
    if ($sock === false) {
        $t->done();
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/async/fixture_putenv_holder.php?{$query} HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    return $sock;
};

$sock = $send("id={$id}&hold=" . ($innerFirst ? '1' : '0'));

if ($innerFirst) {
    $deadline = microtime(true) + 5.0;
    while (!is_file("{$base}.inner-set") && microtime(true) < $deadline) {
        usleep(10_000);
    }
    $t->assertSame('this request reads the inner one\'s value', getenv($name), 'inner');
    $t->assertTrue('putenv() of the same name here succeeds', putenv("{$name}=outer"));
    touch("{$base}.outer-set");
}

$resp = (string) stream_get_contents($sock);
fclose($sock);
$t->assertContains(
    'the inner request set the name ' . ($innerFirst ? 'and held it until this one had set its own' : 'over this one\'s'),
    $resp,
    $innerFirst ? 'held-until-outer' : 'ended-at-once:inner'
);

// The end of the inner request, which lets go of its value, can still be running
// once its response is complete: the next request on that worker starts after it.
$probe = $send('probe=1');
$t->assertContains('the other worker has finished the inner request', (string) stream_get_contents($probe), 'probe');
fclose($probe);

$t->assertSame('the inner request\'s end leaves this request\'s value', getenv($name), 'outer');
$t->assertSame('a child process inherits this request\'s value', $childSees($name), 'outer');

foreach (glob("{$base}.*") ?: [] as $file) {
    unlink($file);
}
$t->done();
