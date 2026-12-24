<?php

declare(strict_types=1);

// Inner request for fibers/test_stat_cache_starts_empty_for_each_request.
//
// ?read=1 answers the size lstat() gives for the probe file. It does that
// before anything else, ahead of every require: opening a file through a plain
// stream empties PHP's stat cache, and the point is to see what the request
// found in that cache as it started.
//
// ?leave=1 leaves the cache holding a size the file no longer has, then keeps
// the worker busy without parking: it truncates the file to 100 bytes, has
// lstat() cache that, and grows the file to 500 bytes through the handle it
// already holds, which PHP does not take as a reason to empty the cache.

$probe = sys_get_temp_dir() . '/oxphp-stat-cache-probe';

if (isset($_GET['read'])) {
    $size = lstat($probe)['size'] ?? null;
    $premise = [
        'busy_done' => $sharedState['cell_busy_done'] ?? null,
        'reader_resumed' => $sharedState['cell_reader_resumed'] ?? null,
    ];
    echo json_encode(['size' => $size, 'premise' => $premise]);

    return;
}

require_once __DIR__ . '/thread_cell_probe.php';

$h = fopen($probe, 'c+');
ftruncate($h, 100);
$cached = lstat($probe)['size'];
ftruncate($h, 500);
fclose($h);
$stale = lstat($probe)['size'];

thread_cell_busy($sharedState, (int) ($_GET['busy'] ?? 0));

echo json_encode(['cached' => $cached, 'stale' => $stale]);
