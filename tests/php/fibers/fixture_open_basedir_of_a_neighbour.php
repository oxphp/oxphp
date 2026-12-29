<?php

declare(strict_types=1);

// Inner self-request for fibers/test_open_basedir_is_the_requests_own.
//
// Reports the open_basedir it finds at its own start, then restricts itself to
// a directory other than the outer request's and to the web root, waits, and
// reports what it can read before and after the wait. The outer request sets
// its own restriction, and ends or goes on, while this one waits.

header('Content-Type: application/json');

set_error_handler(null); // an earlier line's can still stand, and TestCase has one that throws, for @ too
$reads = static fn (string $path): bool => @file_get_contents($path) !== false;

$report = [
    'found' => ini_get('open_basedir'),
    'found_outside' => $reads('/etc/passwd'),
];
$own = (string) $_GET['own'];
$report['set'] = ini_set('open_basedir', $own . ':/var/www/html');
$report['before'] = [
    'own' => $reads($own . '/f'),
    'other' => $reads($_GET['other'] . '/f'),
    'outside' => $reads('/etc/passwd'),
];
oxphp_sleep((float) ($_GET['wait'] ?? 0.0));
$report['after'] = [
    'value' => ini_get('open_basedir'),
    'own' => $reads($own . '/f'),
    'other' => $reads($_GET['other'] . '/f'),
    'outside' => $reads('/etc/passwd'),
];

echo json_encode($report);
