<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// The file mode mask a request sets with umask() is that request's: it ends with
// the request, as PHP's request shutdown ends it in traditional mode, and it is
// off the process while the request is parked.
//
// The mask is the whole process's, not a thread's, so one request's umask(0)
// left standing has every file and directory any request creates on any worker
// come out world-writable. A worker runs request shutdown once in its life, so
// without a rollback of its own that is what one request's umask(0) did.
//
// The worker entry script sets the mask to OXPHP_TEST_UMASK_BOOT before
// oxphp_worker(): that is the server's mask, the one a request's ends back to.
//
//   boot   — a request reads the bootstrap's mask (the control).
//   seed / expect — a request sets umask(0); the next ones create files and
//            directories under the server's mask, and umask() reads it.
//   park / after_park — a request sets umask(0) and parks; the request the
//            worker serves meanwhile creates under the server's mask; the parked
//            one creates under its own on waking.
//   task   — an oxphp_async() task sets umask(0) and ends; the request that ran
//            it then creates under the server's mask.
//   park_window — a request that set umask(0) takes it off the process as it
//            parks, not when the next request starts on its worker: a task
//            reads the process's mask while it is parked and nothing else runs
//            on the worker.
//   task_park — a task that set umask(0) takes it off the process while it is
//            parked and has it back when it wakes.
//   window — a request that set umask(0) gives the server's mask back as it
//            ends, not when the next request starts on its worker: the inner
//            request sets it and ends while this one awaits a task, which reads
//            the process's mask after that end and before anything else starts
//            or wakes on the worker.
//   between — a umask() made outside every request, by a destructor the worker
//            runs between two slices, gives way to the server's mask before the
//            worker waits, not when it next starts or wakes a request: the inner
//            request ends with a task running whose closure holds an object that
//            calls umask(0) as it is destroyed. The worker lets go of the closure
//            once that task stops, while this request is parked, and a task reads
//            the process's mask well after that.
//   task_release — the same on the async thread: a task returns a generator
//            whose finally block calls umask(0), which runs as the thread lets
//            go of what the task returned, after the task has ended.
//   task_output — the same for the callback of an output buffer that finally
//            block leaves open: it runs as the thread, with no task left,
//            discards the output nobody reads, and calls umask(0).

$t = new TestCase('umask_is_request_state', 'hooks');

$mode = $_GET['mode'] ?? '';
$t->meta('mode', $mode);

$bootSetting = getenv('OXPHP_TEST_UMASK_BOOT');
$t->assertTrue('the profile sets OXPHP_TEST_UMASK_BOOT', is_string($bootSetting) && $bootSetting !== '');
$server = octdec((string) $bootSetting);

/** The process's mask as the kernel holds it, read without umask(). */
$kernelMask = static function (): ?int {
    $status = (string) file_get_contents('/proc/thread-self/status');
    return preg_match('/^Umask:\s+([0-7]+)$/m', $status, $m) === 1 ? octdec($m[1]) : null;
};

/** The modes a file and a directory created now come out with. */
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

$assertServerMask = static function (string $when) use ($t, $server, $kernelMask, $created): void {
    $t->assertSame("umask() reads the server's mask $when", umask(), $server);
    $t->assertSame("the process has the server's mask $when", $kernelMask(), $server);
    $t->assertSame("a file is created under the server's mask $when", $created(), [
        'file' => 0666 & ~$server,
        'dir' => 0777 & ~$server,
    ]);
};

if ($mode === 'seed') {
    $t->assertSame('umask(0) returns the server\'s mask', umask(0), $server);
    $t->assertSame('the process has the mask the request set', $kernelMask(), 0);
    $t->assertSame('a file is created under the mask the request set', $created(), ['file' => 0666, 'dir' => 0777]);
    $t->done();
}

if ($mode === 'park') {
    umask(0);

    // The inner request can only be served while this fiber is parked: one
    // worker, and the request is sent just before the hooked sleep below.
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue('inner self-request socket connected', $sock !== false);
    stream_set_timeout($sock, 5);
    fwrite($sock, "GET /tests/hooks/fixture_inner_umask.php HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");

    sleep(2);                               // hooked: suspends this request fiber

    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    $t->assertContains('inner request ran while this one was parked', $resp, 'INNER-OK ');
    $inner = json_decode(trim(substr($resp, (int) strpos($resp, 'INNER-OK ') + strlen('INNER-OK '))), true);

    $t->assertSame('umask() in the inner request reads the server\'s mask', $inner['umask'] ?? null, $server);
    $t->assertSame('the process had the server\'s mask while this request was parked', $inner['kernel'] ?? null, $server);
    $t->assertSame('the inner request created under the server\'s mask', $inner['created'] ?? null, [
        'file' => 0666 & ~$server,
        'dir' => 0777 & ~$server,
    ]);

    $t->assertSame('this request reads its own mask on waking', umask(), 0);
    $t->assertSame('the process has this request\'s mask again', $kernelMask(), 0);
    $t->assertSame('this request creates under its own mask on waking', $created(), ['file' => 0666, 'dir' => 0777]);
    $t->done();
}

if ($mode === 'task') {
    $returned = oxphp_async_await(oxphp_async(static fn (): int => umask(0)), 10.0);
    $t->assertSame('umask(0) in a task returns the server\'s mask', $returned, $server);
    $assertServerMask('after a task that set umask(0) has ended');
    $t->done();
}

if ($mode === 'park_window') {
    umask(0);
    $read = oxphp_async_await(oxphp_async(static function (): array {
        $t0 = microtime(true);
        oxphp_sleep(0.5);                   // past the request's park in the await below
        $status = (string) file_get_contents('/proc/thread-self/status');
        return [
            'kernel' => preg_match('/^Umask:\s+([0-7]+)$/m', $status, $m) === 1 ? (int) octdec($m[1]) : null,
            'slept' => microtime(true) - $t0,
        ];
    }), 10.0);
    $t->assertTrue('the task read the mask after sleeping past the park', ($read['slept'] ?? 0.0) >= 0.4);
    $t->assertSame('the process had the server\'s mask while this request was parked', $read['kernel'] ?? null, $server);
    $t->assertSame('this request reads its own mask on waking', umask(), 0);
    $t->assertSame('the process has this request\'s mask again', $kernelMask(), 0);
    $t->done();
}

if ($mode === 'task_park') {
    $task = oxphp_async(static function (): array {
        umask(0);
        $setAt = microtime(true);
        oxphp_sleep(1.0);                   // parked while the request reads the mask
        $status = (string) file_get_contents('/proc/thread-self/status');
        return [
            'set_at' => $setAt,
            'umask' => umask(),
            'kernel' => preg_match('/^Umask:\s+([0-7]+)$/m', $status, $m) === 1 ? (int) octdec($m[1]) : null,
        ];
    });
    usleep(500000);                         // hooked: this request parks too; the task is parked by now
    $readAt = microtime(true);
    $whileParked = $kernelMask();
    $woke = oxphp_async_await($task, 10.0);
    // The read counts only if it fell inside the task's sleep: after its
    // umask(0), and well before it woke.
    $t->assertTrue(
        'the request read the mask while the task that set umask(0) slept',
        is_float($woke['set_at'] ?? null) && $readAt - $woke['set_at'] >= 0.1 && $readAt - $woke['set_at'] <= 0.8
    );
    $t->assertSame('the process has the server\'s mask while the task that set umask(0) is parked', $whileParked, $server);
    $t->assertSame('the task reads its own mask on waking', $woke['umask'] ?? null, 0);
    $t->assertSame('the process had the task\'s mask again when it woke', $woke['kernel'] ?? null, 0);
    $assertServerMask('after a task that set umask(0) and parked has ended');
    $t->done();
}

if ($mode === 'window') {
    $task = oxphp_async(static function (): array {
        oxphp_sleep(1.0);
        $status = (string) file_get_contents('/proc/thread-self/status');
        return [
            'kernel' => preg_match('/^Umask:\s+([0-7]+)$/m', $status, $m) === 1 ? (int) octdec($m[1]) : null,
            'read_at' => microtime(true),
        ];
    });

    // Served while this request is parked in the await below: one worker.
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue('inner self-request socket connected', $sock !== false);
    stream_set_timeout($sock, 5);
    fwrite($sock, "GET /tests/hooks/fixture_inner_umask.php?set=0 HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");

    $read = oxphp_async_await($task, 10.0);
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    $t->assertContains('inner request ran while this one was parked', $resp, 'INNER-OK ');
    $inner = json_decode(trim(substr($resp, (int) strpos($resp, 'INNER-OK ') + strlen('INNER-OK '))), true);

    $t->assertSame('the inner request set umask(0) over the server\'s mask', $inner['set'] ?? null, $server);
    $t->assertTrue(
        'the inner request had finished well before the task read the mask',
        is_float($inner['finished'] ?? null) && is_float($read['read_at'] ?? null)
            && $read['read_at'] - $inner['finished'] >= 0.5
    );
    $t->assertSame('the process had the server\'s mask once that request had ended', $read['kernel'] ?? null, $server);
    $t->done();
}

/** What the umask(0) made outside every request recorded in $record: what it returned, and when. */
$readRecord = static function (string $record): ?array {
    $late = is_file($record) ? json_decode((string) file_get_contents($record), true) : null;
    @unlink($record);
    return is_array($late) ? $late : null;
};

if ($mode === 'between') {
    $record = sys_get_temp_dir() . '/oxphp-umask-between-' . bin2hex(random_bytes(6));
    $task = oxphp_async(static function (): array {
        // Outlasts the inner request, which a worker still on its first request
        // holds back a quarter of a second, the half second its task runs after
        // that, and the gap asserted below.
        oxphp_sleep(1.5);
        $status = (string) file_get_contents('/proc/thread-self/status');
        return [
            'kernel' => preg_match('/^Umask:\s+([0-7]+)$/m', $status, $m) === 1 ? (int) octdec($m[1]) : null,
            'read_at' => microtime(true),
        ];
    });

    // Served while this request is parked in the await below: one worker.
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue('inner self-request socket connected', $sock !== false);
    stream_set_timeout($sock, 5);
    fwrite($sock, "GET /tests/hooks/fixture_inner_umask.php?late=" . rawurlencode($record) . " HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");

    $read = oxphp_async_await($task, 10.0);
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    $t->assertContains('inner request ran while this one was parked', $resp, 'INNER-OK ');
    $inner = json_decode(trim(substr($resp, (int) strpos($resp, 'INNER-OK ') + strlen('INNER-OK '))), true);
    $late = $readRecord($record);

    $t->assertTrue('the inner request ended with its task started', ($inner['started'] ?? false) === true);
    $t->assertTrue('the destructor that calls umask(0) ran', $late !== null);
    $t->assertSame('its umask(0) replaced the server\'s mask', $late['was'] ?? null, $server);
    $t->assertTrue(
        'it ran after the inner request had ended, while this one was parked',
        is_float($inner['finished'] ?? null) && is_float($late['at'] ?? null)
            && $late['at'] - $inner['finished'] >= 0.2
            && is_float($read['read_at'] ?? null) && $read['read_at'] - $late['at'] >= 0.3
    );
    $t->assertSame('the process had the server\'s mask once the worker had run it', $read['kernel'] ?? null, $server);
    $t->done();
}

if ($mode === 'task_release') {
    $record = sys_get_temp_dir() . '/oxphp-umask-task-release-' . bin2hex(random_bytes(6));
    $p = oxphp_async(static function (string $record): \Generator {
        $g = (static function () use ($record): \Generator {
            try {
                yield 1;
            } finally {
                $was = umask(0);
                file_put_contents($record, json_encode(['was' => $was, 'at' => microtime(true)]));
            }
        })();
        $g->current();

        return $g;
    }, $record);
    try {
        oxphp_async_await($p, 10.0);
    } catch (\Throwable) {
        // A generator cannot cross threads; the async thread lets go of it.
    }
    $readAt = microtime(true);
    $kernel = $kernelMask();
    $late = $readRecord($record);

    $t->assertTrue('the finally block that calls umask(0) ran', $late !== null);
    $t->assertTrue('it ran before the mask was read', is_float($late['at'] ?? null) && $late['at'] <= $readAt);
    $t->assertSame('its umask(0) replaced the server\'s mask', $late['was'] ?? null, $server);
    $t->assertSame('the process has the server\'s mask once the async thread let go of the generator', $kernel, $server);

    // The thread's next task starts with the server's mask in any case, so a
    // failure above does not carry into the tests after this one.
    oxphp_async_await(oxphp_async(static fn (): int => 1), 10.0);
    $t->done();
}

if ($mode === 'task_output') {
    $record = sys_get_temp_dir() . '/oxphp-umask-task-output-' . bin2hex(random_bytes(6));
    $p = oxphp_async(static function (string $record): \Generator {
        $g = (static function () use ($record): \Generator {
            try {
                yield 1;
            } finally {
                ob_start(static function () use ($record): string {
                    $was = umask(0);
                    file_put_contents($record, json_encode(['was' => $was, 'at' => microtime(true)]));
                    return '';
                });
                echo 'x';
            }
        })();
        $g->current();

        return $g;
    }, $record);
    try {
        oxphp_async_await($p, 10.0);
    } catch (\Throwable) {
        // As above: the generator stays on the async thread.
    }
    // The output is discarded after the result is sent, so the callback may not
    // have run yet, and the thread puts the mask back once it has returned.
    for ($i = 0; $i < 200 && !is_file($record); $i++) {
        usleep(10_000);
    }
    usleep(200_000);
    $kernel = $kernelMask();
    $late = $readRecord($record);

    $t->assertTrue('the output callback that calls umask(0) ran', $late !== null);
    $t->assertSame('its umask(0) replaced the server\'s mask', $late['was'] ?? null, $server);
    $t->assertSame('the process has the server\'s mask once the async thread discarded the output', $kernel, $server);

    // As above: the next task puts the server's mask back in any case.
    oxphp_async_await(oxphp_async(static fn (): int => 1), 10.0);
    $t->done();
}

// ?mode=boot, ?mode=expect, ?mode=after_park — a request that sets no mask.
$assertServerMask($mode === 'boot' ? 'as the bootstrap set it' : 'after a request that set umask(0) has ended');
$t->done();
