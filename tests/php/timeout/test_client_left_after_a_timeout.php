<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A request its time limit has ended still runs its shutdown functions, and one that
// writes for as long as it has a client hears of that client leaving as any request does:
// connection_aborted() answers 1, or the write ends the request. Nothing else would end
// it, as PHP takes the limit off ahead of the shutdown functions. The test is the client,
// so the request runs on another worker, or on the same one while this waits.

$t = new TestCase('client_left_after_a_timeout', 'timeout');

foreach (['how=stream', 'how=stream&ignore=1', 'how=flush', 'how=flush&ignore=1', 'how=echo', 'how=echo&ignore=1'] as $query) {
    $token = bin2hex(random_bytes(8));
    $file = sys_get_temp_dir() . "/oxphp-client-left-$token.json";
    $read = static function () use ($file): array {
        $state = is_file($file) ? json_decode((string) file_get_contents($file), true) : null;

        return is_array($state) ? $state : ['stage' => 'none', 'writes' => 0];
    };

    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue("{$query}: connected", $sock !== false);
    fwrite($sock, "GET /tests/timeout/fixture_client_left_after_timeout.php?{$query}&token={$token} HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");

    $deadline = microtime(true) + 5.0;
    do {
        usleep(10_000);
        $state = $read();
    } while ($state['writes'] < 5 && microtime(true) < $deadline);
    $t->assertSame("{$query}: its shutdown function writes while it has a client", $state['stage'], 'writing');

    fclose($sock);
    // Over once it says so itself, or once it has stopped writing.
    $deadline = microtime(true) + 2.5;
    do {
        $before = $read();
        usleep(400_000);
        $state = $read();
    } while ($state['stage'] === 'writing' && $state !== $before && microtime(true) < $deadline);
    $t->assertTrue(
        "{$query}: and not once the client has left: " . json_encode($state),
        $state['stage'] === 'told' || ($state['stage'] === 'writing' && $state === $before)
    );
    if (str_contains($query, 'ignore')) {
        $t->assertSame("{$query}: which connection_aborted() tells it", $state['stage'], 'told');
    }
    if (is_file($file)) {
        unlink($file);
    }
}

$t->done();
