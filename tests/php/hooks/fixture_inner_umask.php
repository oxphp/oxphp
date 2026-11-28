<?php

declare(strict_types=1);

// Inner self-request for hooks/test_umask_is_request_state ?mode=park and
// ?mode=window, served while the outer request is parked: it reports the mask
// umask() reads, the one the kernel holds, the modes of a file and a directory it
// creates, and when it finished. With ?set=<octal> it first sets that mask and
// reports what umask() returned. The outer test asserts on this body.
//
// Must not suspend — no await, no sleep, no socket read. This request exists to
// run to completion inside the outer one's window.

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
