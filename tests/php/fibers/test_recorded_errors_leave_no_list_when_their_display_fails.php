<?php

declare(strict_types=1);

// A fatal error in what PHP displays its kept errors through, as it displays them ahead of
// another one, leaves the worker no list of them.
//
// Two ways to tell. Were it left where PHP keeps such errors, the next request to have some
// would take it over and free it with its own, and the worker's memory would fall. Were it
// left where nothing finds it, every such request would cost as much as the list: PHP 8.6
// makes room in it for 2,398 errors and then for 3,597, so that one error more would cost
// some 10,000 bytes.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

$t = new TestCase('recorded_errors_leave_no_list_when_their_display_fails', 'fibers');

$grown = static function (int $errors) use ($t): int {
    thread_cell_read(thread_cell_send('/')); // three failures in a row would have the worker replaced
    $before = memory_get_usage();
    $answer = thread_cell_read(thread_cell_send("/tests/fibers/fixture_shows_recorded_errors.php?errors={$errors}&meanwhile=dies"));
    $t->assertContains('the request ended with a fatal error', $answer['headers'], ' 500 ');

    return memory_get_usage() - $before;
};

$grown(2_398); // what the first one leaves for good is not counted
$fits = $grown(2_398);
$over = $grown(2_399);
$t->assertLessThan('one error more costs no more than an error', $over - $fits, 4_000);

$answer = thread_cell_read(thread_cell_send('/tests/fibers/fixture_memory_over_a_kept_error.php'));
$measured = json_decode($answer['body'], true);
$t->assertSame('premise: the next request had an error kept', $measured['errors'] ?? null, 1);
$t->assertLessThan('and freed no more than it took', -($measured['grown'] ?? -1_000_000), 4_000);
unset($sharedState['recorded_errors_shown']);

$t->done();
