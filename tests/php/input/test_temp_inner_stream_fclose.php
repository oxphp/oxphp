<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// php://temp is a stream over a memory stream of its own, and both are
// registered resources, so get_resources() hands the inner one out. Freeing the
// inner one alone would leave the outer stream using it, and closing it a
// second time when it is closed itself. fclose() — and gzclose(), which is the
// same function — close the outer stream instead, which closes the inner one
// with it, as pclose() and the end of a request already do.

$t = new TestCase('temp_inner_stream_fclose', 'input');

$via = (string) ($_GET['via'] ?? 'fclose');
$t->meta('via', $via);

$before = array_keys(get_resources('stream'));
$outer = fopen('php://temp', 'r+');
fwrite($outer, 'outer');
$inner = null;
foreach (get_resources('stream') as $id => $res) {
    if (!in_array($id, $before, true) && stream_get_meta_data($res)['stream_type'] === 'MEMORY') {
        $inner = $res;
    }
}
$t->assertNotNull('the inner memory stream is reachable as a resource', $inner);

if ($inner !== null) {
    $closed = $via === 'gzclose' ? gzclose($inner) : fclose($inner);
    $t->assertTrue("{$via}() of the inner stream succeeds", $closed);
    $t->assertFalse('and closes the stream it is inside of', is_resource($outer));
}

$t->done();
