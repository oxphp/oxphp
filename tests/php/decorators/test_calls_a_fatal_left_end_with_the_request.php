<?php

declare(strict_types=1);

// Reads what the Rust decorator was told for the decorated calls the previous
// lines of the suite left to the end of their requests:
// decorators/test_fatal_leaves_decorated_calls_to_the_request_end and
// decorators/test_fatal_in_a_session_write_leaves_its_decorated_call_to_the_request_end.

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('calls_a_fatal_left_end_with_the_request', 'decorators');

// The previous requests end their calls in their shutdown, which can still be
// running on another thread when this one starts.
$outcomes = [];
$deadline = hrtime(true) + 2_000_000_000;
do {
    foreach (explode(',', \OxPHP\Test\decorator_outcomes()) as $outcome) {
        if ($outcome !== '') {
            $outcomes[] = $outcome;
        }
    }
    if (count($outcomes) >= 4) {
        break;
    }
    usleep(20_000);
} while (hrtime(true) < $deadline);
sort($outcomes);

$t->assertSame(
    'every call ended, as failed',
    $outcomes,
    ['fataled-in-session-write:fail', 'fataled-in-shutdown:fail', 'suspended-in-a-fiber:fail', 'suspended-in-eval-code:fail']
);

$t->done();
