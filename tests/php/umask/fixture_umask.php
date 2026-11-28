<?php

declare(strict_types=1);

// The request umask/test_umask_ends_with_its_request asks for on the other PHP
// thread. ?op=read reads umask(), ?op=set0 sets umask(0) and returns what it
// replaced, ?op=create reports the modes of a file and a directory it creates,
// ?op=noop does nothing with the mask. Every answer names the thread.

$op = (string) ($_GET['op'] ?? '');
$report = ['worker' => oxphp_worker_id()];

if ($op === 'read') {
    $report['umask'] = umask();
} elseif ($op === 'set0') {
    $report['umask'] = umask(0);
} elseif ($op === 'create') {
    $path = sys_get_temp_dir() . '/oxphp-umask-other-' . bin2hex(random_bytes(6));
    touch($path);
    mkdir($path . '.d');
    clearstatcache();
    $report['created'] = ['file' => fileperms($path) & 0777, 'dir' => fileperms($path . '.d') & 0777];
    unlink($path);
    rmdir($path . '.d');
}

header('Content-Type: application/json');
echo json_encode($report);
