<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fixture_settings.php';

// The encodings a request sets with mbstring.internal_encoding and
// mbstring.http_output are its own where the worker's bootstrap set none. Each
// directive moves the encoding in force and the one mbstring falls back to, and the
// first moves mb_regex's as well, while the directives stay on the worker as long
// as any request is in flight.
//
// Listed where the bootstrap sets no encoding, with one PHP worker. Each line
// first reads the encodings the lines before it left:
//   directive — a request sets them and parks; the one served meanwhile reads
//               default_charset's, the parked one its own on waking;
//   ended     — one sets them and ends while this one is in flight; the next one
//               reads default_charset's although the directives still stand;
//   regex     — a request sets mb_regex_encoding() alone and parks;
//   check     — a request that sets nothing.

$t = new TestCase('encoding_directive_is_request_state', 'workerlocale');

$mode = $_GET['mode'] ?? 'check';
$t->meta('mode', $mode);

$encodings = static fn (?array $read): array => array_values(array_intersect_key(
    $read ?? [],
    ['internal' => true, 'http_output' => true, 'regex' => true]
));
$default = ['UTF-8', 'UTF-8', 'UTF-8'];

// Another request, served on this worker while this one waits for its response.
$inner = static function (string $query = '') use ($t): ?array {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue('inner self-request socket connected', $sock !== false);
    stream_set_timeout($sock, 5);
    fwrite($sock, "GET /tests/workerlocale/fixture_inner_locale.php$query HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    $resp = (string) stream_get_contents($sock);        // hooked: suspends this request fiber
    fclose($sock);
    $t->assertContains('inner request ran while this one was parked', $resp, 'INNER-OK ');
    return json_decode(trim(substr($resp, (int) strpos($resp, 'INNER-OK ') + strlen('INNER-OK '))), true);
};

$t->assertSame('the request starts under default_charset\'s encodings', $encodings(workerlocale_read()), $default);

if ($mode === 'directive') {
    // Both are deprecated, and the tests' error handler throws a deprecation
    // whatever `@` says.
    set_error_handler(static fn (): bool => true, E_DEPRECATED);
    ini_set('mbstring.internal_encoding', 'SJIS');
    ini_set('mbstring.http_output', 'EUC-JP');
    restore_error_handler();
    $own = $encodings(workerlocale_read());
    $t->assertSame('the directives moved the encodings', $own, ['SJIS', 'EUC-JP', 'SJIS']);
    $t->assertSame('the request served meanwhile starts under default_charset\'s', $encodings($inner()['read'] ?? null), $default);
    $t->assertSame('this request reads its own on waking', $encodings(workerlocale_read()), $own);
}

if ($mode === 'ended') {
    $inner('?set=1');
    $next = $inner();
    $t->assertSame('the directive still stands on the worker', $next['internal_directive'] ?? null, 'SJIS');
    $t->assertSame('the request after the one that set it starts under default_charset\'s', $encodings($next['read'] ?? null), $default);
}

if ($mode === 'regex') {
    workerlocale_regex_encoding('SJIS');
    $t->assertSame('the request served meanwhile starts under default_charset\'s', $encodings($inner()['read'] ?? null), $default);
    $t->assertSame('this request reads its own on waking', workerlocale_regex_encoding(), 'SJIS');
}

$t->done();
