<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A multipart parse keeps a table of the names it has registered for the
// duration of the parse, and a warning it raises halfway runs the error handler
// inside that window. request_parse_body() from there would start a parse of
// its own over the same table, and end it by freeing it under the outer parse.
// The call is refused there instead, with the exception request_parse_body()
// uses for every call it cannot serve.
//
// Three sightings on one worker (PHP_WORKERS=1), in this order:
//   arm   — installs the error handler the next request's body parse calls;
//   probe — a multipart body with more uploads than max_file_uploads, whose
//           warning comes from inside the parse;
//   check — reads what the nested call did and takes the handler down.

$t = new TestCase('request_parse_body_nested_in_multipart', 'hooks');

$phase = (string) ($_GET['phase'] ?? '');

if ($phase === 'arm') {
    unset($sharedState['rpb_nested_multipart']);
    set_error_handler(static function (int $errno, string $errstr) use (&$sharedState): bool {
        if (!str_contains($errstr, 'Maximum number of allowable file uploads')
            || isset($sharedState['rpb_nested_multipart'])) {
            return true;
        }
        try {
            request_parse_body();
            $sharedState['rpb_nested_multipart'] = 'returned';
        } catch (\Throwable $e) {
            $sharedState['rpb_nested_multipart'] = get_class($e) . ': ' . $e->getMessage();
        }
        return true;
    });
    // TestCase installs a handler of its own: put the armed one back on top.
    $t->assertTrue('armed', true);
    $t->done();
} elseif ($phase === 'probe') {
    $t->meta('files', count($_FILES));
    $t->assertGreaterThan('the outer parse kept the uploads it took', count($_FILES), 0);
} else {
    $seen = $sharedState['rpb_nested_multipart'] ?? null;
    unset($sharedState['rpb_nested_multipart']);
    $t->meta('nested_call', $seen);
    $t->assertTrue(
        'request_parse_body() inside a multipart parse is refused',
        is_string($seen) && str_starts_with($seen, 'RequestParseBodyException: ')
    );
}

$t->done();
