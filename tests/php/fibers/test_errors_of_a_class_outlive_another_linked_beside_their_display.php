<?php

declare(strict_types=1);

// The errors PHP kept while it linked a class are displayed one by one, and what they are
// displayed through can have another class linked, which keeps and gives up errors of its
// own: the ones of the first must stand, and be freed once they are done with.
//
// ?step=held: OPcache holds the classes, and keeps their errors. With the worker replaced
// ?step=cached loads them again, to have those displayed. ?step=dropped: linked in a Fiber
// that is suspended in that display when a fatal error ends the request. ?step=fails: the
// display of the other class's errors ends in one.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

$step = (string) ($_GET['step'] ?? '');
$t = new TestCase("errors_of_a_class_outlive_another_linked_beside_their_display ({$step})", 'fibers');

$body = static fn (string $query = ''): string => thread_cell_read(
    thread_cell_send("/tests/fibers/fixture_links_a_class_beside_a_display.php{$query}")
)['body'];
$links = static fn (string $query = ''): mixed => json_decode($body($query), true);
$all = ['current', 'next', 'key', 'valid', 'rewind'];

if ($step === 'fails') {
    $body('?fails=1'); // what the first one leaves for good is not counted
    $before = memory_get_usage();
    $body('?fails=1');
    $grown = memory_get_usage() - $before;
    $t->assertTrue('premise: the errors of the other class were displayed', $sharedState['nested_display_fails'] ?? false);
    unset($sharedState['nested_display_fails']);
    // As below, and what PHP's C code held of the errors it was displaying. PHP 8.4 displays
    // them as it finds them, and holds what it wrote them from as well.
    $t->assertLessThan('neither class left its errors', $grown, PHP_VERSION_ID < 80500 ? 1_150_000 : 800_000);
    $t->done();
}
if ($step === 'dropped') {
    $body('?dropped=1'); // what the first one leaves for good is not counted
    $before = memory_get_usage();
    $body('?dropped=1');
    $grown = memory_get_usage() - $before;
    $t->assertTrue('premise: the Fiber was suspended', $sharedState['fiber_waits_in_a_display'] ?? false);
    unset($sharedState['fiber_waits_in_a_display']);
    // As below for one class, and what the C code of the Fiber held of the error displayed.
    $t->assertLessThan('the errors went with the Fiber', $grown, 650_000);
    $t->done();
}
if ($step !== '') {
    $kept = sys_get_temp_dir() . '/oxphp-beside-a-display-id';
    if ($step === 'held') {
        file_put_contents($kept, bin2hex(random_bytes(4)));
    }
    $id = (string) file_get_contents($kept);
    $t->assertSame('every error of the class was displayed, once and in turn', $links("?held={$id}"), $all);
    if ($step === 'cached') {
        array_map(unlink(...), [$kept, ...glob(sys_get_temp_dir() . "/oxphp-*-a-display-{$id}.php")]);
    }
    $t->done();
}

$t->assertSame('every error of the class was displayed, once and in turn', $links(), $all);
$before = memory_get_usage();
$links();
// Both classes stay declared, and the name of each takes 100,000 bytes twice. An error left
// behind takes them once, and each class has five.
$t->assertLessThan('and none of them left in memory', memory_get_usage() - $before, 600_000);

$t->done();
