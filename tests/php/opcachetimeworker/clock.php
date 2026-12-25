<?php

declare(strict_types=1);

// Shared by this group's tests. Each test is one request to the only worker,
// and a test that reads what an earlier one wrote first settles that the same
// worker answers both, or that a new one does.
//
// OPcache reads its clock once per PHP request, so within one request it stands
// still in every SAPI. Only a request after the one that wrote a script shows
// whether the worker's clock moved in between.

const OPCACHE_CLOCK_DIR = '/tmp/oxphp-opcache-clock';

function opcache_clock_write(string $name, string $value, ?int $mtime = null): string
{
    is_dir(OPCACHE_CLOCK_DIR) || mkdir(OPCACHE_CLOCK_DIR);
    $file = OPCACHE_CLOCK_DIR . "/$name.php";
    file_put_contents($file, "<?php return '$value';\n");
    if ($mtime !== null) {
        touch($file, $mtime);
    }
    clearstatcache(true, $file);
    return $file;
}

function opcache_clock_file(string $name): string
{
    return OPCACHE_CLOCK_DIR . "/$name.php";
}

/** Records how many requests this worker has served, for the next test to compare. */
function opcache_clock_mark(): void
{
    is_dir(OPCACHE_CLOCK_DIR) || mkdir(OPCACHE_CLOCK_DIR);
    file_put_contents(OPCACHE_CLOCK_DIR . '/count', (string) OxPHP\Server\Worker::current()->requestCount());
}

/** Whether the worker that ran the previous test serves this one too. */
function opcache_clock_same_worker(): bool
{
    $previous = (int) file_get_contents(OPCACHE_CLOCK_DIR . '/count');
    return OxPHP\Server\Worker::current()->requestCount() === $previous + 1;
}
