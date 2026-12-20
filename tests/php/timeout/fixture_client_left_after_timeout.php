<?php

declare(strict_types=1);

// Inner request for timeout/test_client_left_after_a_timeout.
//
// Its time limit ends it, and a shutdown function then writes for as long as it has a
// client: by ?how=stream flushed as a stream, by flush flushed, by echo not flushed at
// all. With ?ignore=1 it called ignore_user_abort(true) ahead. Where it has got to goes
// into the file ?token= names, as the test that reads it has left as the client.

$file = sys_get_temp_dir() . '/oxphp-client-left-'
    . preg_replace('/[^0-9a-f]/', '', (string) ($_GET['token'] ?? '')) . '.json';
$how = (string) ($_GET['how'] ?? '');

// Written whole and renamed into place, so the test never reads half of it.
$publish = static function (string $stage, int $writes) use ($file): void {
    file_put_contents("$file.tmp", json_encode(['stage' => $stage, 'writes' => $writes]));
    rename("$file.tmp", $file);
};

if (isset($_GET['ignore'])) {
    ignore_user_abort(true);
}

register_shutdown_function(static function () use ($publish, $how): void {
    // A bound of its own, so that the worker comes back where nothing else ends the loop.
    $until = microtime(true) + 3.0;
    for ($writes = 1; !connection_aborted(); $writes++) {
        if (microtime(true) > $until) {
            $publish('not told', $writes);
            return;
        }
        echo "shutdown\n";
        match ($how) {
            'stream' => oxphp_stream_flush(),
            'flush' => flush(),
            default => null,
        };
        $publish('writing', $writes);
        usleep(20_000);
    }
    $publish('told', $writes);
});

if ($how === 'stream') {
    echo "started\n";
    oxphp_stream_flush();
}

(static function (): void {
    set_time_limit(1);
    while (true) {
    }
})();
