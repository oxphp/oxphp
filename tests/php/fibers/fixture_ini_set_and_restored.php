<?php

declare(strict_types=1);

// Inner self-request for fibers/test_ini_restored_by_a_neighbour_is_held_no_longer.
//
// Changes the two directives the parked request changed and puts them back with
// ini_restore(), which takes them back to the values the worker started with,
// from under the parked request too. Must not suspend: it has to run and finish
// inside the window the outer request is parked for.

header('Content-Type: application/json');

ini_set('memory_limit', '768M');
ini_set('session.name', 'OXPHPRESTOREDSID');
ini_restore('memory_limit');
ini_restore('session.name');

echo json_encode([
    'memory_limit' => ini_get('memory_limit'),
    'session.name' => ini_get('session.name'),
]);
