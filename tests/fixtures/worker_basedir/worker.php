<?php

declare(strict_types=1);

// Worker entry for the workerbasedir profile: a bootstrap that stands in app/public and
// restricts the worker to the directory above it and to the web root, by a relative path;
// or, once a request has asked for that, leaves it under the open_basedir of php.ini.

$dir = sys_get_temp_dir() . '/oxphp-worker-basedir';
foreach (['/app/public/deep', '/other'] as $sub) {
    is_dir($dir . $sub) || mkdir($dir . $sub, recursive: true);
}
foreach (['/app/f', '/app/public/f', '/other/f'] as $file) {
    file_put_contents($dir . $file, 'x');
}

chdir($dir . '/app/public');
define('OX_WORKER_BASEDIR_VALUE', (string) @file_get_contents('value') ?: 'computed');
// A literal OPcache keeps for good. A value made at runtime PHP frees with the request that
// made it, so the server gives that one a copy.
if (OX_WORKER_BASEDIR_VALUE === 'literal') {
    ini_set('open_basedir', '..:/var/www/html');
} elseif (OX_WORKER_BASEDIR_VALUE === 'computed') {
    ini_set('open_basedir', '..:' . getenv('OX_WORKER_BASEDIR_WEB_ROOT'));
}

register_shutdown_function(static function () use ($dir): void {
    chdir($dir . '/app');
    file_put_contents($dir . '/app/public/stopped', json_encode([
        'app' => @file_get_contents($dir . '/app/f') !== false,
        'other' => @file_get_contents($dir . '/other/f') !== false,
    ]));
});

oxphp_worker(static function (): void {
    include $_SERVER['DOCUMENT_ROOT'] . parse_url($_SERVER['REQUEST_URI'] ?? '', PHP_URL_PATH);
});
