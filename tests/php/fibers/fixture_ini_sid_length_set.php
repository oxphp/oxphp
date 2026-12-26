<?php

declare(strict_types=1);

// Inner self-request for fibers/test_ini_a_refused_change_counts_only_what_its_request_set.
//
// Sets session.sid_length while the outer request is paused inside the
// directive's handler with a change the handler is about to refuse. Silenced:
// the deprecation any value but 32 raises would otherwise be printed into this
// response. Must not suspend: it has to run and finish inside the window the
// outer request is parked for.

header('Content-Type: application/json');

$name = 'session.sid_length';
@ini_set($name, '48');

echo json_encode([$name => ini_get($name)]);
