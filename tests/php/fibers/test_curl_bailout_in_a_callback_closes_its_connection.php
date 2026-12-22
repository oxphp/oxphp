<?php

declare(strict_types=1);

// A request ended inside a cURL transfer by a fatal or its time limit, raised in
// one of the transfer's callbacks, lets go of the handle and of the connection
// it held. A bailout that left through libcurl would leave libcurl's call on the
// handle's own call stack, and libcurl then refuses to free that handle at all
// (lib/api.c Curl_eapi_enter(), 8.23.0): every such request would keep a socket
// open for the life of the process, and replacing the worker would not close it.
//
// ?step=arm counts the process's sockets, each ?step=fail ends a request inside
// a transfer on a handle nothing else holds — through curl_exec(), with
// &via=multi through curl_multi_exec(), with &via=timeout by the time limit,
// with &via=abort by a write to a client that gave up at 0.3 s — and ?step=probe
// counts again. The peer is the server's internal listener.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/destruct_probe.php';

// Not a function or a constant: a worker keeps what one request declares, and
// the next request through this file would redeclare it.
$state = '/tmp/oxphp_curl_bailout_sockets';
// The helper's error handler throws even on a silenced warning, and readlink()
// warns on '.', '..' and on a descriptor another thread has just closed.
$sockets = static function (): int {
    $n = 0;
    set_error_handler(static fn (): bool => true);
    foreach (scandir('/proc/self/fd') ?: [] as $fd) {
        if (str_starts_with((string) readlink('/proc/self/fd/' . $fd), 'socket:')) {
            $n++;
        }
    }
    restore_error_handler();

    return $n;
};

$step = $_GET['step'] ?? 'fail';

if ($step === 'arm') {
    file_put_contents($state, (string) $sockets());
    if (is_file("$state.went-on")) {
        unlink("$state.went-on");
    }
    echo 'armed';

    return;
}

if ($step === 'probe') {
    $t = new TestCase('curl_bailout_in_a_callback_closes_its_connection', 'fibers');
    $before = @file_get_contents($state);
    $t->assertTrue('the arm step counted the sockets', is_string($before) && $before !== '');
    $t->assertFalse('no request went on past a write to a client that had left', file_exists("$state.went-on"));
    // Both ends of a connection to the internal listener are this process's,
    // and the listener closes its end a moment after the client has.
    $deadline = microtime(true) + 3.0;
    do {
        $now = $sockets();
        if ($now <= (int) $before + 1) {
            break;
        }
        usleep(50_000);
    } while (microtime(true) < $deadline);
    $t->assertTrue("no socket is left from the requests ended inside a transfer ($before before, $now now)", $now <= (int) $before + 1);
    $t->done();

    return;
}

$via = $_GET['via'] ?? 'easy';
$h = curl_init('http://127.0.0.1:9090/metrics');
curl_setopt($h, CURLOPT_WRITEFUNCTION, static function ($h, string $data) use ($via, $state): int {
    if ($via === 'abort') {
        sleep(1);
        echo 'x';
        flush();
        file_put_contents("$state.went-on", '1');

        return strlen($data);
    }
    if ($via === 'timeout') {
        set_time_limit(1);
        $spin = 0;
        while (true) {
            $spin++;
        }
    }
    oxphp_destruct_probe_fatal();

    return strlen($data);
});
if ($via === 'multi') {
    $mh = curl_multi_init();
    curl_multi_add_handle($mh, $h);
    do {
        $status = curl_multi_exec($mh, $running);
        if ($running) {
            curl_multi_select($mh, 1.0);
        }
    } while ($running && $status === CURLM_OK);
} else {
    curl_exec($h);
}

echo 'not reached';
