<?php

declare(strict_types=1);

// A fatal error in a cURL debug callback is held while libcurl runs the transfer
// to its end, since that callback has no answer that ends it. On its way into the
// bailout the engine has flagged every object alive on the thread as destructed,
// and an object so flagged is freed without its destructor. So no other request
// runs on the worker until the failed one has been given back: a request parked
// meanwhile resumes after it, with its objects' destructors intact.
//
// This request holds an object, sends the inner request and parks for 0.4 s, while
// the inner request fails at the first header of a transfer that lasts over a
// second.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';
require_once __DIR__ . '/destruct_probe.php';

$t = new TestCase('a_fatal_held_in_a_curl_debug_callback_runs_no_other_request', 'fibers');

OxphpDestructProbe::reset(['parked']);
$parked = new OxphpDestructProbe('parked');

$sent = microtime(true);
$sock = thread_cell_send('/tests/fibers/fixture_curl_debug_held.php', 10.0);
usleep(400_000); // hooked: the inner request runs meanwhile
$resumed = microtime(true) - $sent;
unset($parked);
$inner = thread_cell_read($sock, 10.0);

$t->assertTrue(sprintf("this request resumed once the inner request's transfer was over (%.2f s)", $resumed), $resumed >= 1.0);
$t->assertTrue("the destructor of this request's object ran", OxphpDestructProbe::destructed('parked'));
$t->assertContains('the inner request failed', $inner['headers'], ' 500 ');
$t->assertNotContains('in its debug callback, and went no further', $inner['body'], 'not reached');

$t->done();
