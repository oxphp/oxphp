<?php

declare(strict_types=1);

const WORKER_BASEDIR = '/tmp/oxphp-worker-basedir';

/** @return array{value: string, public: bool, app: bool, other: bool} what this request can read now */
function worker_basedir_seen(): array
{
    $reads = static fn (string $file): bool => @file_get_contents(WORKER_BASEDIR . $file) !== false;

    return [
        'value' => (string) ini_get('open_basedir'),
        'public' => $reads('/app/public/f'),
        'app' => $reads('/app/f'),
        'other' => $reads('/other/f'),
    ];
}

/** @return resource the answer to it, still to be read */
function worker_basedir_send(string $path)
{
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/workerbasedir/$path HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");

    return $sock;
}

/** @param resource $sock */
function worker_basedir_answer($sock): mixed
{
    $raw = (string) stream_get_contents($sock);
    fclose($sock);

    return json_decode(substr($raw, (int) strpos($raw, "\r\n\r\n") + 4), true) ?? $raw;
}
