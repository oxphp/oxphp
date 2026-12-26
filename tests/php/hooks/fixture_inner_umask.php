<?php

declare(strict_types=1);

// Inner self-request for hooks/test_umask_is_request_state ?mode=park,
// ?mode=window and ?mode=between, served while the outer request is parked: it
// reports the mask umask() reads, the one the kernel holds, the modes of a file
// and a directory it creates, and when it finished. With ?set=<octal> it first
// sets that mask and reports what umask() returned. The outer test asserts on
// this body.
//
// Must not suspend — no await, no sleep, no socket read. This request exists to
// run to completion inside the outer one's window.
//
// With ?late=<path> it instead ends with a task running whose closure is the
// only holder of an object that, as it is destroyed, calls umask(0) and records
// in <path> what that returned and when. The worker lets go of the closure once
// the task stops, half a second after it started. A task no async thread has
// started when its request ends is let go of at that end, so this request waits
// for the start, suspending as it does. The end of the request cancels the task,
// which takes the cancellation and goes on: a busy loop, since a suspension
// point would only unwind it again.

if (isset($_GET['late'])) {
    $record = (string) $_GET['late'];
    $box = null;
    $p = oxphp_async(static function (string $started) use (&$box): int {
        touch($started);
        $until = microtime(true) + 0.5;
        while (microtime(true) < $until) {
            try {
                while (microtime(true) < $until) {
                }
            } catch (\Throwable) {
            }
        }
        return 1;
    }, "$record.started");
    // Assigned after the dispatch, which checks only what the closure captured
    // then; the closure is now the only holder.
    $box = new class ($record) {
        public function __construct(private string $record)
        {
        }

        public function __destruct()
        {
            $was = umask(0);
            file_put_contents($this->record, json_encode(['was' => $was, 'at' => microtime(true)]));
        }
    };
    unset($box);
    for ($i = 0; $i < 200 && !is_file("$record.started"); $i++) {
        usleep(10_000);                     // hooked: parks this request
    }
    clearstatcache();
    $started = is_file("$record.started");
    @unlink("$record.started");
    echo 'INNER-OK ' . json_encode(['started' => $started, 'finished' => microtime(true)]) . "\n";
    return;
}

$set = isset($_GET['set']) ? umask((int) octdec((string) $_GET['set'])) : null;

$status = (string) file_get_contents('/proc/thread-self/status');
$kernel = preg_match('/^Umask:\s+([0-7]+)$/m', $status, $m) === 1 ? octdec($m[1]) : null;

$path = sys_get_temp_dir() . '/oxphp-umask-inner-' . bin2hex(random_bytes(6));
touch($path);
mkdir($path . '.d');
clearstatcache();
$created = ['file' => fileperms($path) & 0777, 'dir' => fileperms($path . '.d') & 0777];
unlink($path);
rmdir($path . '.d');

echo 'INNER-OK ' . json_encode([
    'umask' => umask(),
    'kernel' => $kernel,
    'created' => $created,
    'set' => $set,
    'finished' => microtime(true),
]) . "\n";
