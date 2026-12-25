<?php

declare(strict_types=1);

// The worker puts the ini directives back outside every request: the boot's as it
// takes them for the baseline, and a request's between requests. Putting one back
// can raise a diagnostic — here the deprecation of a session setting that php.ini
// or the boot gave a deprecated value — and that belongs to no request. Handed to
// the application's error handler, it runs that handler outside every request, as
// PHP-FPM never does; and a handler that silences an error of its own with `@`
// writes error_reporting into the set the worker is going through, past where the
// walk ends. The entry is then marked changed and in no set, so no later change
// to it is ever put back: a request's error_reporting(0) stays the worker's.
//
// The baseline applies each of the boot's values again, as a copy that outlives
// the request: a handler that refuses it — the session module's do once headers
// have gone out — goes on naming the original, which therefore has to stay. The
// session name the boot set is read back.
//
//   ?step=lower  lowers error_reporting and changes the deprecated setting
//   ?step=check  reads them back, and what the boot's handler was called for

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('ini_put_back_outside_requests_reaches_no_handler', 'workeroutside');
// TestCase sets handlers of its own, which would outlive this request on the
// worker and stand in front of the boot's.
restore_error_handler();
restore_exception_handler();

if (($_GET['step'] ?? '') === 'lower') {
    error_reporting(0);
    ini_set('session.trans_sid_tags', 'area=href');
    $t->assertSame('error_reporting is lowered', error_reporting(), 0);
    $t->assertSame('the setting is changed', ini_get('session.trans_sid_tags'), 'area=href');
    $t->done();
    return;
}

trigger_error('oxphp-ini-idle-probe', E_USER_DEPRECATED);
$last = OxphpIniIdleProbe::$calls[array_key_last(OxphpIniIdleProbe::$calls)] ?? null;
$outside = array_column(array_filter(OxphpIniIdleProbe::$calls,
    static fn (array $c): bool => $c['outside']), 'message');

$t->assertTrue('the boot had sent its headers', OxphpIniIdleProbe::$bootSentHeaders);
$t->assertSame('the boot\'s handler is the one in force', $last['message'] ?? null, 'oxphp-ini-idle-probe');
$t->assertSame('the deprecated setting is back', ini_get('session.trans_sid_tags'), 'a=href');
$t->assertSame('the boot\'s session name stands', session_name(), OxphpIniIdleProbe::$sessionName);
$t->assertSame('error_reporting is back at the boot\'s level', error_reporting(), OxphpIniIdleProbe::$baseline);
$t->assertSame('the handler was not called outside every request', array_values($outside), []);

$t->done();
