<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// An encoding a request sets with mb_internal_encoding() or mb_http_output() ends
// with it, and what the next request reads is the encoding default_charset names
// once the request's own default_charset is put back: mbstring derives its
// encodings from default_charset only while none is set, so a request's has to
// be dropped before its ini is put back, as PHP's request shutdown orders the two.
//
// Listed where the worker's bootstrap sets no encoding, with one PHP worker:
//   set   — changes default_charset, then sets its own encodings;
//   check — the next request reads the encodings default_charset names.
// Both phases record the worker that served them: on two workers `check` would
// pass on any build.

$t = new TestCase('encoding_follows_default_charset_again', 'workerlocale');

$phase = $_GET['phase'] ?? 'set';
$t->meta('phase', $phase);
$ledger = sys_get_temp_dir() . '/oxphp-workerlocale-charset-worker';
$read = fn (): array => [mb_internal_encoding(), mb_http_output()];

if ($phase === 'set') {
    file_put_contents($ledger, (string) oxphp_worker_id());
    $t->assertSame('the worker runs with default_charset UTF-8', ini_get('default_charset'), 'UTF-8');
    $t->assertSame('the encodings follow default_charset', $read(), ['UTF-8', 'UTF-8']);
    ini_set('default_charset', 'ISO-8859-1');
    $t->assertSame('a request moves them with default_charset', $read(), ['ISO-8859-1', 'ISO-8859-1']);
    mb_internal_encoding('SJIS');
    mb_http_output('EUC-JP');
    $t->assertSame('then sets its own', $read(), ['SJIS', 'EUC-JP']);
    $t->done();
}

$servedBy = is_file($ledger) ? file_get_contents($ledger) : null;
if (is_file($ledger)) {
    unlink($ledger);
}
$t->assertSame('the set phase ran on this worker', $servedBy, (string) oxphp_worker_id());
$t->assertSame('default_charset is back to UTF-8', ini_get('default_charset'), 'UTF-8');
$t->assertSame('the next request reads the encodings default_charset names', $read(), ['UTF-8', 'UTF-8']);
$t->done();
