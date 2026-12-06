<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// Runs right after fixture_server_vars_fatal, on the same thread: the profile
// has one worker. The fatal error left the $_SERVER registration by longjmp,
// and request state still borrowed there would abort the process when this
// request, or the end of that one, takes it again.

$t = new TestCase('worker_survives_server_vars_fatal', 'bailout');

$marker = @file_get_contents('/tmp/oxphp-server-vars-marker.json');
$t->assertNotEqual('the request before left its marker', $marker, false);

$error = json_decode((string) $marker, true);
$t->assertSame('its fatal error is the one its handler raises', $error['type'] ?? null, E_USER_ERROR);
$t->assertContains(
    'for the warning the registration of $_SERVER raises',
    (string) ($error['message'] ?? ''),
    'from the handler: eval(): Input variable nesting level exceeded'
);

$t->assertSame('$_SERVER is complete in this one', $_SERVER['REQUEST_METHOD'] ?? null, 'GET');
$t->assertNotEmpty('and so are the headers', oxphp_http_request()->headers());
$t->assertSame('php://input is readable', file_get_contents('php://input'), '');

$t->done();
