<?php

declare(strict_types=1);

require_once __DIR__ . '/fixture_settings.php';

// Inner self-request for workerlocale/test_locale_is_request_state ?mode=park and
// ?mode=directive, served while the outer request is parked: it reports the
// settings it starts under, and the value mbstring.substitute_character reads.
// The outer test asserts on this body.
//
// Must not suspend — no await, no sleep, no socket read. This request exists to
// run to completion inside the outer one's window.

echo 'INNER-OK ' . json_encode([
    'read' => workerlocale_read(),
    'substitute_directive' => ini_get('mbstring.substitute_character'),
]) . "\n";
