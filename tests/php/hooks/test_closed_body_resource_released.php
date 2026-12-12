<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// fclose() on the request body, which get_resources() hands out, closes the
// stream but leaves its resource in the worker's resource list: closing a
// handle by fclose() keeps the resource, and the reference it was registered
// with is dropped only when the request ends. In worker mode the request's end
// is the body's release, which has to drop it for a closed stream too.
//
// Three POSTs on one worker (PHP_WORKERS=1), each closing its own body: the
// number of closed resources the worker holds must not grow from the second to
// the third. Counted at the start of each request, before its own close.

$t = new TestCase('closed_body_resource_released', 'hooks');

$sighting = (int) ($_GET['sighting'] ?? 0);
$t->assertGreaterThan('the suite line names this sighting', $sighting, 0);

$retired = count(get_resources('Unknown'));

$body = null;
foreach (get_resources('stream') as $id => $res) {
    $meta = stream_get_meta_data($res);
    if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($body === null || $id > $body)) {
        $body = $id;
    }
}
$t->assertNotNull('the request body is reachable as a stream resource', $body);
if ($body !== null) {
    fclose(get_resources('stream')[$body]);
}

$seen = (array) ($sharedState['closed_body_retired'] ?? []);
$seen[$sighting] = $retired;
$sharedState['closed_body_retired'] = $seen;
$t->meta('retired_at_start', $seen);

if ($sighting === 3) {
    unset($sharedState['closed_body_retired']);
    $t->assertSame(
        'a closed body leaves no resource behind once its request is over',
        $seen[3] ?? null,
        $seen[2] ?? null
    );
}

$t->done();
