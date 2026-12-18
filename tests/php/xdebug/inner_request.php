<?php

declare(strict_types=1);

// Declared conditionally: the worker keeps this process across requests.
if (!function_exists('oxphp_xdebug_get')) {
    function oxphp_xdebug_get(string $path): string
    {
        $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
        if ($sock === false) {
            return '';
        }
        stream_set_timeout($sock, 10);
        fwrite($sock, "GET /tests/xdebug/{$path} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        // Hooked: parks this request while the one worker serves the inner one.
        $resp = (string) stream_get_contents($sock);
        fclose($sock);
        return $resp;
    }
}
