<?php

declare(strict_types=1);

require_once __DIR__ . '/fixture_settings.php';

// Inner self-request for workerlocale/test_locale_is_request_state ?mode=park and
// ?mode=directive and for test_encoding_directive_is_request_state, served while
// the outer request is parked: it reports the settings it starts under, and the
// values two of mbstring's directives read. The outer test asserts on this body.
// With ?set=1 it then sets mbstring's encodings through their directives and ends.
//
// Must not suspend — no await, no sleep, no socket read. This request exists to
// run to completion inside the outer one's window.

echo 'INNER-OK ' . json_encode([
    'read' => workerlocale_read(),
    'substitute_directive' => ini_get('mbstring.substitute_character'),
    'internal_directive' => ini_get('mbstring.internal_encoding'),
]) . "\n";

if (isset($_GET['set'])) {
    // Deprecated, and an error handler an earlier test left throws a deprecation.
    set_error_handler(static fn (): bool => true, E_DEPRECATED);
    ini_set('mbstring.internal_encoding', 'SJIS');
    ini_set('mbstring.http_output', 'EUC-JP');
    restore_error_handler();
}
