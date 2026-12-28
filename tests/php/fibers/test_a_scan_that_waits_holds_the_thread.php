<?php

declare(strict_types=1);

// User code that runs while one of PHP's scanners is in the middle of a text holds the
// worker thread when it waits, rather than letting another request run: an error handler
// called in the middle of a compile or of an INI parse, and an output handler that what a
// highlight or a tokenizer prints goes through. The scanners' state is the thread's.
// Another request that scanned while the first waited, and waited in the middle of its
// own scan, would have the first go on with its text, and each end with the other's.
//
// One inner request scans and sleeps 0.4 s in the middle of it. Another scans and sleeps
// 0.6 s; this request sends it as soon as it runs again, which is 0.1 s on if the first
// lets the thread go, and once the first is through if it holds it. ?kind= picks the
// call, one of those in the fixture.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

$kind = (string) ($_GET['kind'] ?? '');
$t = new TestCase("a_scan_that_waits_holds_the_thread ({$kind})", 'fibers');

unset($sharedState['scan_waits']);
$fixture = "/tests/fibers/fixture_scanner_waits.php?kind={$kind}";

$first = thread_cell_send("{$fixture}&name=first&sleep=0.4", 10.0);
usleep(100_000); // hooked: the first is in the middle of its scan
$second = thread_cell_send("{$fixture}&name=second&sleep=0.6", 10.0);
$firstBody = thread_cell_read($first, 10.0)['body'];
$secondBody = thread_cell_read($second, 10.0)['body'];
$waits = $sharedState['scan_waits'] ?? [];

$t->meta('first', $firstBody);
$t->meta('second', $secondBody);
$t->meta('waits', $waits);

$t->assertContains('the first scanned its own text', $firstBody, 'scan_first');
$t->assertNotContains('and not the other\'s', $firstBody, 'scan_second');
$t->assertContains('the second scanned its own text', $secondBody, 'scan_second');
$t->assertNotContains('and not the other\'s', $secondBody, 'scan_first');
$t->assertTrue('both waited', isset($waits['first']['to'], $waits['second']['from']));
$t->assertTrue(
    'the second began its wait once the first had ended its own',
    isset($waits['first']['to'], $waits['second']['from']) && $waits['second']['from'] >= $waits['first']['to'],
);

$t->done();
