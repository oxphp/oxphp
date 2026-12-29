<?php

declare(strict_types=1);

// Worker entry for the workerenv profile: a bootstrap that treats the environment as a
// `.env` loader that does not overwrite does. It sets a variable only where getenv() does
// not find it, and takes one of the container's out only where getenv() does. What each
// boot found goes into the log worker_env_boots() of tests/php/workerenv/lib.php reads.
//
// The bootstrap that finds nothing set also reads two files as such a loader does: the
// second changes what the first one set.

$dir = sys_get_temp_dir() . '/oxphp-worker-env';
if (!is_dir($dir)) {
    @mkdir($dir);
}

// The two workers the server starts with boot at once: neither goes on before both have
// begun, so the one that finds the variables is past the start of its boot by then.
touch($dir . '/started-' . bin2hex(random_bytes(4)));
for ($i = 0; $i < 200 && count(glob($dir . '/started-*')) < 2; $i++) {
    usleep(10_000);
}

$log = fopen($dir . '/boots', 'a');
flock($log, LOCK_EX);
$found = [
    'set' => getenv('OX_WORKER_ENV_SET'),
    'unset' => getenv('OX_WORKER_ENV_UNSET'),
    'late' => getenv('OX_WORKER_ENV_LATE'),
    'revised' => getenv('OX_WORKER_ENV_REVISED'),
    'dropped' => getenv('OX_WORKER_ENV_DROPPED'),
    'each' => getenv('OX_WORKER_ENV_EACH'),
];
if ($found['set'] === false) {
    putenv('OX_WORKER_ENV_SET=boot');
    putenv('OX_WORKER_ENV_REVISED=draft');
    putenv('OX_WORKER_ENV_DROPPED=draft');
}
if ($found['unset'] !== false) {
    putenv('OX_WORKER_ENV_UNSET');
}
fwrite($log, json_encode($found) . "\n");
$workerBoot = count(file($dir . '/boots'));
putenv('OX_WORKER_ENV_EACH=' . $workerBoot);
flock($log, LOCK_UN);
fclose($log);

$workerSetTheVariables = $found['set'] === false;

// The second file, once the other worker is past its own bootstrap: it answers.
if ($workerSetTheVariables) {
    for ($i = 0; $i < 200; $i++) {
        $seen = @file_get_contents('http://127.0.0.1:80/tests/workerenv/fixture_reads_the_drafts.php');
        if ($seen !== false) {
            file_put_contents($dir . '/drafts-seen', $seen);
            break;
        }
        usleep(20_000);
    }
    putenv('OX_WORKER_ENV_REVISED=final');
    putenv('OX_WORKER_ENV_DROPPED');
    putenv('OX_WORKER_ENV_EACH=' . $workerBoot); // over the other's
}

// Armed by a test: the rest of this boot takes a while.
if (is_file($dir . '/slow') && @unlink($dir . '/slow')) {
    usleep(2_000_000);
}

oxphp_worker(static function () use ($workerSetTheVariables, $workerBoot): void {
    $path = parse_url($_SERVER['REQUEST_URI'] ?? '', PHP_URL_PATH);
    include $_SERVER['DOCUMENT_ROOT'] . $path;
});

// What a worker sets past its loop is its own, whoever relies on what its bootstrap set.
if ($workerSetTheVariables) {
    putenv('OX_WORKER_ENV_SET=late');
}

// Armed by a test: this worker sets a variable past its loop, and is there until another
// has looked at the environment in its boot.
if (is_file($dir . '/late') && @unlink($dir . '/late')) {
    $boots = count(file($dir . '/boots'));
    putenv('OX_WORKER_ENV_LATE=late');
    for ($i = 0; $i < 500 && count(file($dir . '/boots')) === $boots; $i++) {
        usleep(10_000);
    }
}
