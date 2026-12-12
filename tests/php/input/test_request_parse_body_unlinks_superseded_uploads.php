<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// request_parse_body() on a multipart POST parses the body a second time and
// replaces the request's registry of uploaded files with its own, without
// deleting what the first parse uploaded: the end of the request then deletes
// only the files of the second registry. The files of the first are still the
// request's — $_FILES names them — and have to go with it.
//
// Two sightings: a POST that records its upload in a marker file and a GET
// that checks it is gone. Not by worker-scope state, since traditional routing
// keeps none.

$t = new TestCase('request_parse_body_unlinks_superseded_uploads', 'input');

$marker = sys_get_temp_dir() . '/oxphp-classic-superseded-upload';
$sighting = (int) ($_GET['sighting'] ?? 0);
$t->assertGreaterThan('the suite line names this sighting', $sighting, 0);

if ($sighting === 1) {
    $tmp = (string) ($_FILES['doc']['tmp_name'] ?? '');
    $t->assertTrue('the request\'s own parse registered the upload', is_uploaded_file($tmp));

    $parsed = request_parse_body();

    $t->assertSame('the second parse finds the body already read', $parsed, [[], []]);
    $t->assertTrue('the upload stays on disk while its request runs', is_file($tmp));
    file_put_contents($marker, $tmp);
} else {
    $t->assertTrue('the POST before this request recorded its upload', is_file($marker));
    $tmp = is_file($marker) ? (string) file_get_contents($marker) : '';
    if (is_file($marker)) {
        unlink($marker);
    }
    $t->meta('upload', $tmp);
    $t->assertFalse('the end of that request deleted the replaced upload', $tmp !== '' && file_exists($tmp));
}

$t->done();
