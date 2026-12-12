<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A php://input stream reads the request body through a bare pointer, and the
// body is a stream resource like any other, which get_resources() hands out.
// Closing it from the script must not leave a php://input stream opened before
// the close reading freed memory: streams opened after the close take the
// freed blocks, here php://temp streams holding a marker, and a rewind and a
// read through the old pointer land in one of them. The stream reads nothing
// more instead.
//
// ?via= closes the body with fclose() (the default), with pclose(), or with
// fclose() of the memory stream the body encloses.

$t = new TestCase('php_input_reader_after_body_closed', 'input');

$via = (string) ($_GET['via'] ?? 'fclose');
$t->meta('via', $via);

$reader = fopen('php://input', 'r');
$t->assertSame('the reader starts on the body', fread($reader, 6), 'probe=');

$bodyId = null;
foreach (get_resources('stream') as $id => $res) {
    $meta = stream_get_meta_data($res);
    if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($bodyId === null || $id > $bodyId)) {
        $bodyId = $id;
    }
}
$t->assertNotNull('the request body is reachable as a stream resource', $bodyId);

if ($bodyId !== null) {
    $streams = get_resources('stream');
    if ($via === 'inner') {
        // php://temp makes its memory stream right after itself.
        $inner = $streams[$bodyId + 1] ?? null;
        $t->assertSame(
            'the body encloses the memory stream registered after it',
            $inner !== null ? stream_get_meta_data($inner)['stream_type'] : null,
            'MEMORY'
        );
        if ($inner !== null) {
            fclose($inner);
        }
    } elseif ($via === 'pclose') {
        pclose($streams[$bodyId]);
    } else {
        fclose($streams[$bodyId]);
    }
    unset($streams);

    $fillers = [];
    for ($i = 0; $i < 8; $i++) {
        $filler = fopen('php://temp', 'w+');
        fwrite($filler, 'FILLER-MARK-7f3a');
        $fillers[] = $filler;
    }

    rewind($reader);
    $rest = stream_get_contents($reader);
    $t->meta('rest', is_string($rest) ? substr($rest, 0, 64) : $rest);
    $t->assertSame('the reader reads nothing once the body is closed', $rest, '');
}

$t->done();
