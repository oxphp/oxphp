<?php

declare(strict_types=1);

// A request that restricts itself to app/public, then waits as long as it is told to.
//   path   names the directory
//   text   by the text the bootstrap has its own by, from the directory below
//   restore  as text, and puts the directive back: PHP resolves the bootstrap's value anew,
//            from where the request stands, and leaves the directive as if it had not changed
//   again    to what it is restricted to already, and puts the directive back

require_once __DIR__ . '/lib.php';

set_error_handler(null); // one of a request before can throw, for @ too

$by = $_GET['by'] ?? 'path';
if ($by === 'path') {
    $set = ini_set('open_basedir', WORKER_BASEDIR . '/app/public:/var/www/html');
} elseif ($by === 'again') {
    $set = ini_set('open_basedir', ini_get('open_basedir'));
} else {
    chdir(WORKER_BASEDIR . '/app/public/deep');
    $set = ini_set('open_basedir', '..:/var/www/html');
}
if ($by === 'restore' || $by === 'again') {
    ini_restore('open_basedir');
}

$before = worker_basedir_seen();
oxphp_sleep((float) ($_GET['wait'] ?? 0.0));

echo json_encode(['set' => $set !== false, 'before' => $before, 'after' => worker_basedir_seen()]);
