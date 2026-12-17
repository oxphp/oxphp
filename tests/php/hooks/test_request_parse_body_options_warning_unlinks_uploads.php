<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// The upload half of a body made in the error handler that request_parse_body()
// runs while it is still reading its options. On a multipart PUT the handler's
// own request_parse_body() writes the upload to disk and registers it, and the
// outer call's parse adds to that registry rather than replacing it
// (main/rfc1867.c, PHP 8.4.29 / 8.5.14 / 8.6.1). A worker ends the request
// itself, so the handler's file has to be deleted there, once, or it stays on
// disk for good.
//
// Two sightings on one worker (PHP_WORKERS=1 in this profile): the PUT records
// where its upload went, and the GET after it asks whether the file is gone.

$t = new TestCase('request_parse_body_options_warning_unlinks_uploads', 'hooks');

$sighting = (int) ($_GET['sighting'] ?? 0);
$t->assertGreaterThan('the suite line names this sighting', $sighting, 0);

if ($sighting === 1) {
    $inner = null;
    $registeredInHandler = false;
    set_error_handler(static function () use (&$inner, &$registeredInHandler): bool {
        if ($inner === null) {
            $inner = request_parse_body();
            $registeredInHandler = is_uploaded_file((string) ($inner[1]['doc']['tmp_name'] ?? ''));
        }
        return true;
    });
    try {
        request_parse_body(['max_input_vars' => '1000Q']);
    } finally {
        restore_error_handler();
    }

    $tmp = (string) ($inner[1]['doc']['tmp_name'] ?? '');
    $t->meta('upload', $tmp);
    // The premise: the handler's call registered the upload, and the registry
    // the end of the request reads still names it after the outer call's parse.
    $t->assertTrue('the handler\'s call registered the upload', $registeredInHandler);
    $t->assertTrue('and the outer call\'s parse keeps it registered', is_uploaded_file($tmp));
    $t->assertTrue('the upload stays on disk while its request runs', is_file($tmp));

    $sharedState['request_parse_body_options_warning_upload'] = $tmp;
} else {
    $t->assertKeyExists(
        'the PUT before this request recorded its upload',
        $sharedState,
        'request_parse_body_options_warning_upload'
    );
    $tmp = (string) ($sharedState['request_parse_body_options_warning_upload'] ?? '');
    unset($sharedState['request_parse_body_options_warning_upload']);

    $t->meta('upload', $tmp);
    $t->assertFalse('the end of that request deleted the upload', $tmp !== '' && file_exists($tmp));
}

$t->done();
