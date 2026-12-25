<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// Follows three requests ended for retrying Fiber::suspend() on the fiber the
// server runs them in. Each answered 500, and none is a failure of the worker:
// the server unwound them with a graceful exit, as exit() does, and a fresh
// worker would run the same code into the same refusals. Counted, the three
// would have retired the worker, and this probe would be answered by its
// replacement.

$test = new TestCase('breaker_suspend_retries_do_not_retire', 'breaker');

$worker = OxPHP\Server\Worker::current();
$test->assertTrue('the worker that ended the three still serves', $worker->requestCount() > 1);

$test->done();
