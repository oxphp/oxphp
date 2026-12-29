<?php

declare(strict_types=1);

// Inner self-request for
// fibers/test_ini_a_second_change_paused_in_its_handler_lets_go_of_the_first_once
// and fibers/test_ini_a_first_change_paused_in_its_handler_takes_over_a_neighbours.
//
// Changes session.use_only_cookies while the outer request is paused inside the
// directive's handler: back to the value the worker starts with for ?how=restore,
// to a value of its own, which it leaves in $sharedState, for ?how=set. Must not
// suspend: it has to run and finish inside the window the outer request is parked
// for.

header('Content-Type: application/json');
set_error_handler(null); // the worker can have one of an earlier request standing

$name = 'session.use_only_cookies';
if (($_GET['how'] ?? '') === 'set') {
    $sharedState['ini_neighbours_value'] = str_repeat('0', 701);
    @ini_set($name, $sharedState['ini_neighbours_value']);
} else {
    ini_restore($name);
}

echo json_encode(['length' => strlen((string) ini_get($name))]);
