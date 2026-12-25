<?php

declare(strict_types=1);

// Opens a session under the client's cookie, writes into it, and parks with it
// open. The request fixture_session_bailout_put_back.php serves, parked when this
// one arrives, ends in a fatal error after its response, while this request is
// parked holding the session — and with it the files handler's lock on the
// session. This one runs to its end all the same, which writes the session.
//
// Driven by tests/scripts/verify_worker_session_closed_after_a_bailout.sh, not
// by a suite. Included inside the worker's handler, where $requestCount is in
// scope.

set_error_handler(null);
set_exception_handler(null);

// PHP 8.6 turns session.use_strict_mode on by default, and strict mode swaps an
// id the store has never seen for a fresh one. The probe looks the session up by
// the client's cookie, so it has to be kept.
ini_set('session.use_strict_mode', '0');
// The destructor in fixture_session_bailout_put_back.php opens a session after
// headers have gone out, which takes cookies off. A request's session.* changes
// go back as it ends unless one still in flight has changed them too, and this
// one is in flight, parked, when the destructor runs; so it takes them off here
// and reads its id from the cookie itself.
ini_set('session.use_cookies', '0');

session_id((string) ($_COOKIE['PHPSESSID'] ?? ''));
session_start();
$_SESSION['marker'] = 'written by the request that held it';
file_put_contents('/tmp/oxphp-session-bailout-held', json_encode([
    'request_count' => $requestCount,
    'id' => session_id(),
]));

// Hooked: parks this request with its session open. Past the fatal error, which
// comes 1.5 s into the other request.
oxphp_sleep(3.0);

header('Content-Type: application/json');
echo json_encode(['reached' => 'the end of the park']);
