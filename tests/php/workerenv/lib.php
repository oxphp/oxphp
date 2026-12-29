<?php

declare(strict_types=1);

// Two workers and no runtime hooks: a request holds its worker for as long as it runs, so
// one it sends is served by the other.

/** @return list<array<string, string|false>> what each boot found, once $count of them have looked */
function worker_env_boots(int $count): array
{
    $file = sys_get_temp_dir() . '/oxphp-worker-env/boots';
    $deadline = microtime(true) + 8.0;
    do {
        $boots = is_file($file) ? file($file, FILE_IGNORE_NEW_LINES) : [];
        if (count($boots) >= $count) {
            break;
        }
        usleep(20_000);
    } while (microtime(true) < $deadline);

    return array_map(static fn (string $line): array => json_decode($line, true), $boots);
}

/** Has the other worker exit once it has answered. */
function worker_env_retire_other(): string
{
    return (string) file_get_contents('http://127.0.0.1:80/tests/workerenv/fixture_retire.php');
}

function worker_env_retire_this(): void
{
    OxPHP\Server\Worker::current()->scheduleExit();
}

/** What a child process started now inherits for $name, or null if it is not set. */
function worker_env_child_sees(string $name): ?string
{
    exec('printenv ' . escapeshellarg($name), $out, $rc);

    return $rc === 0 ? implode("\n", $out) : null;
}
