<?php

declare(strict_types=1);

// zlib.output_compression in php.ini puts a request under zlib's compressing
// handler as the request starts — zlib's request startup does that, which the
// engine runs for every request — when its client accepts gzip or deflate, and
// leaves the request alone otherwise. A worker that ran that startup once, at
// boot, would compress no request, and would keep the coding one client chose
// for the next.
//
// The suite sends it once from a client that accepts gzip, and once from one
// that accepts nothing.

require_once __DIR__ . '/../test_helper.php';

$accepts = str_contains((string) ($_SERVER['HTTP_ACCEPT_ENCODING'] ?? ''), 'gzip');
$handlers = ob_list_handlers();
$coding = zlib_get_coding_type();

$t = new TestCase('zlib_output_compression_follows_the_ini', 'worker');
$t->meta('accept_encoding', $_SERVER['HTTP_ACCEPT_ENCODING'] ?? null);
$t->meta('handlers', $handlers);

$t->assertTrue('zlib.output_compression is on in php.ini', (bool) ini_get('zlib.output_compression'));
$t->assertSame(
    'the request started under zlib output compression if, and only if, its client accepts gzip',
    in_array('zlib output compression', $handlers, true),
    $accepts
);
$t->assertSame('with the coding its client accepts', $coding, $accepts ? 'gzip' : false);

$t->done();
