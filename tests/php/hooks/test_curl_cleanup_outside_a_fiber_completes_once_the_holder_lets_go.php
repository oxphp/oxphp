<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/net_helper.php';
require_once __DIR__ . '/../fibers/session_inner_request.php';

// PHP that runs in no request — here a session save handler's destructor the worker
// runs between two slices — cleans up a transfer in a multi handle another request
// is in curl_multi_select() on, as Symfony HttpClient's CurlResponse does for a
// response destroyed there (fixture_curl_outside_fiber.php, ?via=cleanup). It
// cannot wait for the holder, and taking the transfer out while the holder is
// inside libcurl on the multi handle is what libcurl refuses. So
// curl_multi_remove_handle() returns CURLM_OK and the options then set on that
// handle return true, and both are carried out by the first call that takes the
// multi handle free: the holder's next curl_multi_exec(), whose loop then ends with
// its own transfer rather than with the one taken out. CURLOPT_PRIVATE and
// CURLOPT_VERBOSE are set at once, even on the handle taken out: ext/curl keeps the
// first to itself, and libcurl only reads the second to log, and a client that
// turns it off and then closes the stream libcurl logs to, as Symfony HttpClient
// does, would otherwise have the removal log there. Taking the handle out of a
// multi handle it is not in is refused, as any other call on it is while it is in
// the held one.
// ?call=closure: the destructor takes the handle out through a Closure of
// curl_multi_remove_handle() that is freed before the holder's call carries it out,
// and a Closure of another function takes its memory; the call carried out is still
// curl_multi_remove_handle().
// ?then=setopt: the holder then suspends between its select and its next
// curl_multi_exec(), no call on the multi handle, and PHP outside any request sets
// the URL of the handle taken out; that comes after the calls carried out for the
// cleanup, which take the handle out and set the URL the cleanup gave it.

$byClosure = ($_GET['call'] ?? '') === 'closure';
$thenSetopt = ($_GET['then'] ?? '') === 'setopt';
$t = new TestCase('curl_cleanup_outside_a_fiber_completes_once_the_holder_lets_go', 'hooks');

unset($sharedState['curl_outside'], $sharedState['curl_outside_neighbour'], $sharedState['curl_in_select'],
    $sharedState['curl_outside_late'], $sharedState['curl_gap'], $sharedState['curl_gapped']);
$peer = net_peer_ip();
$startedAt = microtime(true);
$holder = curl_hold_start('mode=multi&delay=3000' . ($thenSetopt ? '&gap=3000' : ''));
$parked = curl_hold_parked($sharedState) && isset($sharedState['curl_mh']);
$t->assertTrue('the holding request is parked in its curl_multi_select() loop', $parked);
if (!$parked) {
    oxphp_async_await($holder, 12.0);
    $t->done();
}

$mh = $sharedState['curl_mh'];
// Long enough to keep the holder's loop going past its gap, were it not taken out.
$victimDelay = $thenSetopt ? 7500 : 6000;
$victim = curl_init("http://{$peer}:8080/{$victimDelay}/victim");
curl_setopt_array($victim, [CURLOPT_RETURNTRANSFER => true, CURLOPT_TIMEOUT => 8]);
// A debug log, as Symfony HttpClient keeps one for each response.
$debug = fopen('php://temp', 'w+');
curl_setopt($victim, CURLOPT_STDERR, $debug);
curl_setopt($victim, CURLOPT_VERBOSE, true);
$added = curl_multi_add_handle($mh, $victim);
$sharedState['curl_victim'] = $victim;
$sharedState['curl_victim_debug'] = $debug;
// No call is on it, and the victim is not in it: taking the victim out of it is not
// the cleanup of a transfer in curl_mh.
$sharedState['curl_other_mh'] = curl_multi_init();

$neighbourSock = session_inner_send('/tests/hooks/fixture_curl_outside_fiber.php?role=neighbour', str_repeat('c3', 16), 8.0);
$deadline = microtime(true) + 3.0;
while (!isset($sharedState['curl_outside_neighbour']) && microtime(true) < $deadline) {
    oxphp_usleep(10_000);
}
$sessionSock = session_inner_send('/tests/hooks/fixture_curl_outside_fiber.php?role=holder&via=cleanup'
    . ($byClosure ? '&call=closure' : '') . ($thenSetopt ? '&then=setopt' : ''), str_repeat('d4', 16), 8.0);
// Parked, so that nothing of this request is what the worker runs when the session
// holder lets go of its handler.
oxphp_sleep(2.0);

$session = json_decode(session_inner_read($sessionSock, 8.0), true);
$neighbour = json_decode(session_inner_read($neighbourSock, 8.0), true);
$late = null;
if ($thenSetopt) {
    $deadline = microtime(true) + 3.0;
    while (!isset($sharedState['curl_gapped']) && microtime(true) < $deadline) {
        oxphp_usleep(10_000);
    }
    unset($sharedState['curl_outside_neighbour']);
    $neighbourSock = session_inner_send('/tests/hooks/fixture_curl_outside_fiber.php?role=neighbour', str_repeat('e5', 16), 8.0);
    $deadline = microtime(true) + 3.0;
    while (!isset($sharedState['curl_outside_neighbour']) && microtime(true) < $deadline) {
        oxphp_usleep(10_000);
    }
    $sessionSock = session_inner_send('/tests/hooks/fixture_curl_outside_fiber.php?role=holder&via=late', str_repeat('f6', 16), 8.0);
    oxphp_sleep(2.0);
    session_inner_read($sessionSock, 8.0);
    session_inner_read($neighbourSock, 8.0);
    $late = $sharedState['curl_outside_late'] ?? null;
}
$held = oxphp_async_await($holder, 12.0);
$outside = $sharedState['curl_outside'] ?? null;

$t->meta('outside', $outside);
if ($thenSetopt) {
    $t->meta('late', $late);
    $t->meta('gapped', $sharedState['curl_gapped'] ?? null);
}
$t->meta('holder_finished_after', isset($held['finished']) ? round($held['finished'] - $startedAt, 3) : $held);
$t->assertSame('curl_multi_add_handle() succeeded', $added, CURLM_OK);
$t->assertSame('the session holder answered', $session['who'] ?? $session, 'holder');
$t->assertTrue('the neighbour let go of its handler', $neighbour['configured'] ?? false);
$t->assertTrue('the destructor ran', is_array($outside));
$t->assertTrue('while the holding request was in curl_multi_select()', $outside['in_select'] ?? false);

$t->assertSame('curl_setopt() of CURLOPT_PRIVATE went ahead', $outside['private'] ?? null, 'returned true');
$t->assertSame('curl_multi_remove_handle() returned CURLM_OK', $outside['remove'] ?? null, 'returned 0');
$t->assertSame('curl_setopt_array() on the handle taken out returned true', $outside['setopt_array'] ?? null, 'returned true');
$t->assertSame('curl_setopt() of CURLOPT_VERBOSE went ahead', $outside['verbose'] ?? null, 'returned true');
$t->assertSame('curl_setopt() of CURLOPT_STDERR returned true', $outside['stderr'] ?? null, 'returned true');
if ($byClosure) {
    $t->assertTrue('the Closure of strlen() took the place of the one the removal was made through',
        $outside['closure_slot_reused'] ?? false);
}
$t->assertContains('curl_multi_remove_handle() of it from a multi handle it is not in was refused',
    $outside['other_mh'] ?? '', 'another fiber is in the middle of a cURL call');

if ($thenSetopt) {
    $t->assertTrue('the later curl_setopt() ran while the holder was between two calls on the multi handle',
        $late['in_gap'] ?? false);
    $t->assertSame('and returned true', $late['setopt'] ?? null, 'returned true');
}

// Still in the multi handle, the taken-out transfer would keep the holder's loop
// going until it answers, $victimDelay ms after it was added.
$t->assertTrue('the holder\'s loop ended with its own transfer, the other one taken out by then',
    isset($held['finished']) && $held['finished'] - $startedAt < ($thenSetopt ? 6.5 : 5.0));
$t->assertSame("the holder's transfer got its whole answer", $held['body'] ?? $held, 'curl-done:/3000/holder');
$t->assertSame("and every one of the holder's curl_multi_exec() calls succeeded", $held['codes'] ?? null, [CURLM_OK]);

$t->assertSame('CURLOPT_PRIVATE holds what the destructor set', curl_getinfo($victim, CURLINFO_PRIVATE), '_0');
// Symfony HttpClient closes the log right after turning CURLOPT_VERBOSE off: what
// the removal logged when it was carried out would have gone to a closed stream.
rewind($debug);
$logged = (string) stream_get_contents($debug);
$debugLength = strlen($logged);
$t->meta('logged_after_the_destructor', substr($logged, $outside['debug_length'] ?? 0, 400));
$t->assertTrue('the transfer had logged to its debug log before the destructor ran', ($outside['debug_length'] ?? 0) > 0);
$t->assertSame('and nothing after the destructor turned CURLOPT_VERBOSE off', $debugLength, $outside['debug_length'] ?? null);
// Out of the multi handle, with the URL and CURLOPT_RETURNTRANSFER set by the
// curl_setopt_array() that was carried out after it was taken out.
$t->assertSame('the handle runs a transfer of its own with the options set after it was taken out',
    curl_exec($victim), $thenSetopt ? 'curl-done:/100/late' : 'curl-done:/100/replayed');

curl_multi_remove_handle($mh, $victim);
unset($sharedState['curl_outside'], $sharedState['curl_outside_neighbour'], $sharedState['curl_ch'],
    $sharedState['curl_mh'], $sharedState['curl_parked'], $sharedState['curl_victim'], $sharedState['curl_victim_debug'],
    $sharedState['curl_other_mh'], $sharedState['curl_outside_late'], $sharedState['curl_gap'], $sharedState['curl_gapped']);

$t->done();
