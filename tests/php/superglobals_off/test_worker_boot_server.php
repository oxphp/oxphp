<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// Under SUPERGLOBALS_ENABLED=false the worker's bootstrap, which runs before
// any request, gets the $_SERVER a request gets: the keys PHP registers itself,
// and neither the process environment nor the server's placeholder request
// keys. The worker entry of this profile hands over what its bootstrap found as
// $bootServer and $bootScript, and the profile puts SECRET_PROBE into the
// environment.

$test = new TestCase('worker_boot_server', 'superglobals_off');

$boot = isset($bootServer) && is_array($bootServer) ? $bootServer : null;
$test->assertNotNull('the worker entry handed over the bootstrap $_SERVER', $boot);
$test->assertSame('the probe is in the process environment', getenv('SECRET_PROBE'), 'leaked');

$bootKeys = array_keys($boot ?? []);
sort($bootKeys);
$requestKeys = array_keys($_SERVER);
sort($requestKeys);
$test->assertSame('the bootstrap gets the keys a request gets', $bootKeys, $requestKeys);
$test->assertFalse('no process environment', array_key_exists('SECRET_PROBE', $boot ?? []));
$test->assertFalse('no placeholder REQUEST_URI', array_key_exists('REQUEST_URI', $boot ?? []));

// The script's own path is on the request object, filled for the boot either way.
$test->assertSame(
    'the bootstrap reads its script from the request object',
    $bootScript ?? null,
    '/var/www/html/worker/worker_entry.php',
);

$test->done();
