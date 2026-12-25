<?php

declare(strict_types=1);

// Inner self-request for fibers/test_ini_a_neighbour_changed_too_stays_until_it_ends
// and fibers/test_ini_restored_by_a_neighbour_is_held_no_longer.
//
// Sets the two directives the parked request also set, and ends without putting
// them back. Must not suspend: it has to run and finish inside the window the
// outer request is parked for.

header('Content-Type: application/json');

ini_set('memory_limit', '640M');
ini_set('session.name', 'OXPHPINNERSID');

echo json_encode([
    'memory_limit' => ini_get('memory_limit'),
    'session.name' => ini_get('session.name'),
]);
