<?php

declare(strict_types=1);

// A request that has its own Fiber in a variable gets its answer when another request
// collects cycles while it waits. Its variables are those of the worker's handler and of the
// file that one includes: counted for both, the Fiber is garbage, and the request in it is
// never heard of again.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

$t = new TestCase('request_waiting_in_an_include_outlives_a_collection', 'fibers');

$answer = thread_cell_read(thread_cell_send('/tests/fibers/fixture_request_waits_in_an_include.php', 4.0), 4.0);
$t->assertSame('the waiting request is answered', $answer['body'], 'collected, answered');

$t->done();
