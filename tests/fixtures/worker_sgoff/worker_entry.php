<?php

declare(strict_types=1);

// Worker entry for the superglobals_off_worker profile.
//
// It exists separately from tests/fixtures/worker/worker_entry.php because
// that one routes on $_SERVER['REQUEST_URI'], and this profile runs with
// SUPERGLOBALS_ENABLED=false, where a request's $_SERVER holds only the keys
// PHP registers itself — REQUEST_TIME, REQUEST_TIME_FLOAT, and argc and argv
// while register_argc_argv is on — so the dispatcher would find no URI for any
// request and never reach a test file. Routing through the object API is what a
// worker has to do under that setting, so the entry that covers the setting is
// written that way.

// What this bootstrap, which runs before any request, finds in $_SERVER, for
// superglobals_off/test_worker_boot_server to compare with a request's.
$bootServer = $_SERVER;
// And the script's path, which the request object answers there instead.
$bootScript = oxphp_http_request()->scriptFilename();

oxphp_worker(function () use ($bootServer, $bootScript): void {
    $path = oxphp_http_request()->path();

    if (preg_match('#^/tests/.+\.php$#', $path)) {
        $testFile = '/var/www/html/public' . $path;
        if (file_exists($testFile)) {
            include $testFile;
            return;
        }
    }

    header('Content-Type: application/json');
    echo json_encode(['error' => 'no such test', 'path' => $path], JSON_UNESCAPED_SLASHES);
});
