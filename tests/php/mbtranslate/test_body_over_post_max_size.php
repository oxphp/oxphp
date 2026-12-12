<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// With mbstring.encoding_translation on, urlencoded bodies are parsed by
// mbstring's handler, which rewinds the buffered body without checking that
// there is one. A body over post_max_size is refused before it is buffered;
// handed none, the handler takes the whole server down with the thread that
// called it. Three ways in, one per suite line:
//   post   — the body parse the request starts with;
//   put    — request_parse_body() on a PUT, which reads and parses on demand;
//   within — a body under the limit, so the translating handler is shown to be
//            the one in use; on its own it passes on any build.
// An over-limit body is not lost: php://input still reads it, as it does
// without mbstring.

$t = new TestCase('body_over_post_max_size', 'mbtranslate');

$case = (string) ($_GET['case'] ?? '');
$t->assertSame('encoding translation is on in this profile', ini_get('mbstring.encoding_translation'), '1');
$t->meta('case', $case);
$t->meta('mb_http_input', mb_http_input('P'));

if ($case === 'post') {
    $t->assertSame('an over-limit body leaves $_POST empty', $_POST, []);
    $t->assertSame(
        'and php://input still reads the body',
        file_get_contents('php://input'),
        'a=12345678901234567890'
    );
} elseif ($case === 'put') {
    $warnings = [];
    set_error_handler(static function (int $errno, string $errstr) use (&$warnings): bool {
        $warnings[] = $errstr;
        return true;
    });
    try {
        $parsed = request_parse_body();
    } finally {
        restore_error_handler();
    }
    $t->meta('warnings', $warnings);
    $t->assertSame('request_parse_body() of an over-limit body parses nothing', $parsed, [[], []]);
    $t->assertTrue(
        'and says why',
        count(array_filter($warnings, static fn (string $w): bool => str_contains($w, 'exceeds the limit'))) === 1
    );
} elseif ($case === 'within') {
    $t->assertSame('a body under the limit is parsed', $_POST, ['a' => '1']);
} else {
    $t->assertTrue('the suite line names a case', false);
}

$t->done();
