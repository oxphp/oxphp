<?php

declare(strict_types=1);

// A request that changes the directory and nothing else. From where it stands, the
// bootstrap's `..` would name the directory above the one the worker is restricted to.

require_once __DIR__ . '/lib.php';

set_error_handler(null); // one of a request before can throw, for @ too
chdir(WORKER_BASEDIR . '/app');

echo json_encode(worker_basedir_seen());
