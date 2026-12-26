<?php

declare(strict_types=1);

// Inner self-request for the fibers tests of a change paused in its handler
// that another request puts back.
//
// Puts session.use_only_cookies back to the value the worker starts with while
// the outer request is paused inside the directive's handler: with
// ini_restore() for ?how=restore, by setting that value again for ?how=set.
// Must not suspend: it has to run and finish inside the window the outer
// request is parked for.

header('Content-Type: application/json');

$name = 'session.use_only_cookies';
if (($_GET['how'] ?? '') === 'set') {
    ini_set($name, '1');
} else {
    ini_restore($name);
}

echo json_encode([$name => ini_get($name)]);
