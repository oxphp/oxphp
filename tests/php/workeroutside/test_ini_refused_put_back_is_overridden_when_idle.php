<?php

declare(strict_types=1);

// A directive whose handler refuses to be put back keeps its request's value only
// until the worker has nothing in flight: then it is put back over the refusal,
// as PHP's own request shutdown puts it back. opcache.jit refuses every value
// once a request has set it to disable, so without that the worker would try it
// again — and log it — at every pass for the rest of its life.
//
//   ?step=disable  turns the JIT off (the premise: it was on)
//   ?step=check    the next request, after the worker went idle in between
//
// Last in its suite: the JIT stays off on this worker from then on.

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('ini_refused_put_back_is_overridden_when_idle', 'workeroutside');
// TestCase sets handlers of its own, which would outlive this request on the
// worker and stand in front of the boot's.
restore_error_handler();
restore_exception_handler();

if (($_GET['step'] ?? '') === 'disable') {
    $status = function_exists('opcache_get_status') ? opcache_get_status(false) : false;
    $t->assertTrue('the JIT is on to begin with', is_array($status) && ($status['jit']['enabled'] ?? false) === true);
    $t->assertSame('the baseline value', ini_get('opcache.jit'), 'tracing');
    ini_set('opcache.jit', 'disable');
    $t->assertSame('the request turned it off', ini_get('opcache.jit'), 'disable');
} else {
    $t->assertSame('the next request reads the baseline value', ini_get('opcache.jit'), 'tracing');
}

$t->done();
