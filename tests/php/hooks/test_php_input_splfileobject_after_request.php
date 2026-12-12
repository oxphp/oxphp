<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// SplFileObject marks its stream as one fclose() may not close, so the end of
// a request cannot close a php://input it holds the way it closes every other
// php://input handle: the object would be left holding a freed stream. The
// handle is retired in place instead — it stays a stream the object can hold,
// but it reads nothing more and reports end of file, rather than going on
// reading the body its request has released.
//
// Two sightings on one worker (PHP_WORKERS=1): the first opens the object and
// parks it in worker-scope state without reading, the second asks it whether it
// is at end of file — a question that reads nothing — and only on a yes asks it
// to read, which must then give nothing: SplFileObject::fgets() at end of file
// throws RuntimeException before PHP 8.6 and returns an empty string from 8.6.

$t = new TestCase('php_input_splfileobject_after_request', 'hooks');

$sighting = (int) ($_GET['sighting'] ?? 0);
$t->assertGreaterThan('the suite line names this sighting', $sighting, 0);

if ($sighting === 1) {
    $sharedState['php_input_spl'] = new SplFileObject('php://input');
    $t->assertFalse('the object is not at end of file inside its own request', $sharedState['php_input_spl']->eof());
} else {
    $t->assertKeyExists(
        'the request before this one left its object in worker-scope state',
        $sharedState,
        'php_input_spl'
    );
    $spl = $sharedState['php_input_spl'] ?? null;
    unset($sharedState['php_input_spl']);

    $atEnd = $spl instanceof SplFileObject && $spl->eof();
    $t->assertTrue('a php://input object that outlived its request is at end of file', $atEnd);
    if ($atEnd && PHP_VERSION_ID >= 80600) {
        $t->assertSame('and reading it gives nothing', $spl->fgets(), '');
    } elseif ($atEnd) {
        $t->assertThrows('and reading it refuses', static fn () => $spl->fgets(), RuntimeException::class);
    }
    unset($spl);
}

$t->done();
