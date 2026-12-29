<?php

declare(strict_types=1);

// The errors PHP kept while it compiled a file are displayed one by one, and what they are
// displayed through can have another file compiled, which keeps and gives up errors of its
// own: the ones still to be displayed must stand.
//
// ?meanwhile=warns: that other file raises warnings. ?meanwhile=broken: it fails.
// ?compiles=1: the file whose errors are displayed compiled; otherwise it failed as well,
// and they are displayed ahead of that error.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

$meanwhile = ($_GET['meanwhile'] ?? '') === 'broken' ? 'broken' : 'warns';
$compiles = ($_GET['compiles'] ?? '') === '1' ? '1' : '0';
$t = new TestCase("recorded_errors_outlive_a_compile_beside_their_display ({$meanwhile}, compiles={$compiles})", 'fibers');

$answer = thread_cell_read(thread_cell_send(
    "/tests/fibers/fixture_shows_recorded_errors.php?errors=40&meanwhile={$meanwhile}&compiles={$compiles}"
));
$compiles === '1'
    ? $t->assertContains('the file was loaded', $answer['body'], 'loaded')
    : $t->assertContains('the request ended with the failure of its file', $answer['headers'], ' 500 ');
$shown = implode('', $sharedState['recorded_errors_shown'] ?? []);
unset($sharedState['recorded_errors_shown']);
preg_match_all('~Octal escape sequence overflow .*/oxphp-recorded-\w{8}\.php on line (\d+)~', $shown, $of);
$t->assertSame('every error of the file was displayed, once and in turn', array_map(intval(...), $of[1]), range(2, 41));
if ($compiles === '0') {
    $t->assertMatch('and then the failure', $shown, '/Fatal error: Abstract function OxphpRecorded\w+::f\(\) cannot contain body.*$/s');
}

$t->done();
