<?php

declare(strict_types=1);

// A cURL debug callback has no answer that ends a transfer. A fatal error held
// in one ends the transfer at its next wait for the network, rather than once
// the server has sent everything, which is never for a stream.
//
// On its way into the bailout the engine has flagged every object alive on the
// thread as destructed, and an object so flagged is freed without its
// destructor. So until the transfer ends no other request runs on the worker,
// even while PHP the transfer writes to waits: a request parked meanwhile
// resumes once the failed one has been given back, with its objects'
// destructors intact.
//
// This request holds an object, sends the inner request and parks for 0.3 s.
// The inner request fails at the first bytes of a transfer that would last over
// 4 s, and the stream wrapper those bytes go to then sleeps for 1 s.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';
require_once __DIR__ . '/destruct_probe.php';

$t = new TestCase('a_curl_transfer_a_debug_callback_failed_in_ends_at_its_next_wait', 'fibers');

$page = curl_init('http://127.0.0.1:9090/metrics');
curl_setopt($page, CURLOPT_RETURNTRANSFER, true);
$length = strlen((string) curl_exec($page));
$t->assertTrue("the page takes the inner request over 4 s at 3000 bytes a second ($length bytes)", $length > 12_000);

OxphpDestructProbe::reset(['parked']);
$parked = new OxphpDestructProbe('parked');

$sent = microtime(true);
$sock = thread_cell_send('/tests/fibers/fixture_curl_debug_held.php', 10.0);
usleep(300_000); // hooked: the inner request runs meanwhile
$resumed = microtime(true) - $sent;
unset($parked);
$inner = thread_cell_read($sock, 10.0);
$answered = microtime(true) - $sent;

$t->assertTrue(sprintf("this request resumed once the inner request's stream had slept (%.2f s)", $resumed), $resumed >= 0.9);
$t->assertTrue("the destructor of this request's object ran", OxphpDestructProbe::destructed('parked'));
$t->assertContains('the inner request failed', $inner['headers'], ' 500 ');
$t->assertNotContains('in its debug callback, and went no further', $inner['body'], 'not reached');
$t->assertTrue(sprintf('its transfer ended long before the page was sent (%.2f s)', $answered), $answered < 2.5);

$t->done();
