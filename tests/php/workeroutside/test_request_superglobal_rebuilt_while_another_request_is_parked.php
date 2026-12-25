<?php

declare(strict_types=1);

// The worker rebuilds $_REQUEST for each request only once a script on it has
// used $_REQUEST: until then there is nothing to rebuild. The first script to
// use it is this one, which then parks — and a parked request takes its
// superglobals off the thread. The request that starts while it is parked still
// gets a $_REQUEST of its own.
//
// Its script is in OPcache already, compiled below: compiled in the request, it
// would build $_REQUEST by itself, as compiling any script that names it does.
// OPcache, loading a cached one, builds it only while a mask it resets once per
// worker still allows, so whether it does here depends on what the worker loaded
// before; the worker's own rebuild must not.
//
// First in its suite, on a worker no script has used $_REQUEST on before; the
// suite line gives this request ?ox_req=outer.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/../fibers/fiber_park_registry.php';

$t = new TestCase('request_superglobal_rebuilt_while_another_request_is_parked', 'workeroutside');
// TestCase sets handlers of its own, which would outlive this request on the
// worker and stand in front of the boot's.
restore_error_handler();
restore_exception_handler();

$mine = $_REQUEST['ox_req'] ?? null;
$fixture = __DIR__ . '/fixture_request_superglobal.php';
$cached = function_exists('opcache_compile_file') && opcache_compile_file($fixture)
    && opcache_is_script_cached($fixture);
// Parked here, while the inner request runs on this worker.
$inner = fiber_inner_request('/tests/workeroutside/fixture_request_superglobal.php?ox_req=inner');

$t->assertTrue('the inner request\'s script is in OPcache', $cached);
$t->assertSame('this request reads its own $_REQUEST', $mine, 'outer');
$t->assertSame('the request started while it was parked reads its own', $inner, 'inner');
$t->assertSame('and this request has its own back', $_REQUEST['ox_req'] ?? null, 'outer');

$t->done();
