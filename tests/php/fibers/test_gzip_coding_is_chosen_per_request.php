<?php

declare(strict_types=1);

// zlib takes the coding a request's client accepts from its Accept-Encoding the
// first time a zlib handler asks, and keeps it on the thread until its request
// startup, which the engine runs for every request, clears it. Kept past its
// request, ob_gzhandler would answer the next client in gzip whatever it
// accepts.
//
// ?action=prime comes from a client that accepts gzip and has ob_gzhandler
// choose it; ?action=check, the request after it, comes from one that accepts
// nothing. Without an action, one request parks while it compresses through
// ob_gzhandler and another runs to its end meanwhile, in three shapes: what
// zlib decides for each request stays its own.

$action = (string) ($_GET['action'] ?? '');

// What ob_gzhandler makes of $text, taken from a buffer under it rather than
// sent, with the headers it adds taken back.
$throughGzhandler = static function (string $text): string {
    ob_start();
    ob_start('ob_gzhandler');
    echo $text;
    ob_end_flush();
    $out = (string) ob_get_clean();
    header_remove('Content-Encoding');
    header_remove('Vary');

    return $out;
};

// A body as the report can carry it: compressed bytes are not valid JSON text.
$shown = static fn (string $body): string
    => preg_match('//u', $body) === 1 ? $body : sprintf('%d bytes that are not text', strlen($body));

// gzdecode() warns on a body that is not gzip, and an error handler an earlier
// request's TestCase left on the worker throws that warning, @ or not.
$gunzip = static function (string $body): string|false {
    set_error_handler(static fn (): bool => true);
    try {
        return gzdecode($body);
    } finally {
        restore_error_handler();
    }
};

if ($action === 'check') {
    $coding = zlib_get_coding_type();
    $out = $throughGzhandler('plain');

    require_once __DIR__ . '/../test_helper.php';
    $t = new TestCase('gzip_coding_is_chosen_per_request_check', 'fibers');
    $t->assertSame('the request after it starts with no coding chosen', $coding, false);
    $t->assertSame('and is answered as written, as its client accepts', $shown($out), 'plain');
    $t->done();
}

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

if ($action === 'prime') {
    $decoded = $gunzip($throughGzhandler('zipped'));
    $coding = zlib_get_coding_type();

    $t = new TestCase('gzip_coding_is_chosen_per_request_prime', 'fibers');
    $t->assertSame('a client that accepts gzip is answered in gzip', $decoded, 'zipped');
    $t->assertSame('which zlib keeps as the coding chosen', $coding, 'gzip');
    $t->done();
}

$fixture = '/tests/fibers/fixture_gzip_coding.php';
$gzip = "Accept-Encoding: gzip\r\n";

// The fixture with $query parks; a second one, with $ranQuery, runs to its end
// meanwhile; then the first resumes and ends.
$pair = static function (string $query, string $headers, string $ranQuery, string $ranHeaders)
    use (&$sharedState, $fixture): array {
    $sharedState['gz_held'] = false;
    $sharedState['gz_go'] = false;

    $held = thread_cell_send("$fixture?$query", 8.0, $headers);
    $parked = thread_cell_wait_for($sharedState, 'gz_held');
    $ran = thread_cell_read(thread_cell_send("$fixture?$ranQuery", 8.0, $ranHeaders));
    $sharedState['gz_go'] = true;

    return ['parked' => $parked, 'held' => thread_cell_read($held), 'ran' => $ran];
};

$encoding = static fn (array $response): ?string
    => preg_match('/^Content-Encoding:\s*(\S+)/mi', $response['headers'], $m) === 1 ? strtolower($m[1]) : null;

// The parked request's client accepts nothing; the one run meanwhile, gzip.
$coding = $pair('hold=1', '', '', $gzip);
$codingRan = $gunzip($coding['ran']['body']);
// The other way round, with a request run meanwhile that opens no zlib
// handler, as one that opens one would turn zlib's compression back on for the
// parked one: the parked one still compresses as it resumes.
$chunk = $pair('hold=1', $gzip, 'plain=1', '');
$chunkHeld = $gunzip($chunk['held']['body']);
// ob_gzhandler() as a function, from two clients that accept gzip: each
// request's stream stays its own, the parked one's too.
$stream = $pair('hold=1&fn=1', $gzip, 'fn=1', $gzip);

$t = new TestCase('gzip_coding_is_chosen_per_request', 'fibers');
$t->meta('coding', ['held' => $coding['held']['headers'], 'ran' => $coding['ran']['headers']]);
$t->meta('chunk', ['held' => $chunk['held']['headers'], 'ran' => $chunk['ran']['headers']]);

$t->assertTrue('a request parked with ob_gzhandler open', $coding['parked']);
$t->assertSame('one run meanwhile for a client that accepts gzip was answered in gzip', $encoding($coding['ran']), 'gzip');
$t->assertSame('its body decodes', $codingRan, 'ran');
$t->assertSame('the parked one, whose client accepts nothing, is not', $encoding($coding['held']), null);
$t->assertSame('and is answered as written', $shown($coding['held']['body']), 'held');

$t->assertTrue('a request for a client that accepts gzip parked with ob_gzhandler open', $chunk['parked']);
$t->assertSame('one run meanwhile for a client that accepts nothing was answered as written', $shown($chunk['ran']['body']), 'ran');
$t->assertSame('the parked one was answered in gzip as it resumed', $encoding($chunk['held']), 'gzip');
$t->assertSame('its body decodes', $chunkHeld, 'held');

$t->assertTrue('a request parked inside a stream of ob_gzhandler()', $stream['parked']);
$t->assertSame('the one run meanwhile finished its own', $shown($stream['ran']['body']), 'ran-tail');
$t->assertSame('the parked one finished the stream it started', $shown($stream['held']['body']), 'held-tail');

$t->done();
