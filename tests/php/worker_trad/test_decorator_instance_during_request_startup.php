<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A decorated call can run before OxPHP's module has started a request: with
// session.auto_start, PHP wakes the session's objects while the session
// extension starts the request, which it does before OxPHP's. The decorator
// instance that call creates belongs to this request, and the script's own
// call of the same method gets that instance rather than a second one.
//
// This test holds one of the profile's two workers, so both requests it sends
// run one after the other on the other worker.
$t = new TestCase('test_decorator_instance_during_request_startup', 'worker_trad');

$get = static function (string $url, ?string $cookie = null): ?array {
    $ch = curl_init($url);
    curl_setopt_array($ch, [CURLOPT_RETURNTRANSFER => true, CURLOPT_TIMEOUT => 10]);
    if ($cookie !== null) {
        curl_setopt($ch, CURLOPT_COOKIE, $cookie);
    }
    $body = curl_exec($ch);
    $decoded = is_string($body) ? json_decode($body, true) : null;
    return is_array($decoded) ? $decoded : null;
};

$seed = $get('http://127.0.0.1/tests/worker_trad/fixture_autostart_decorator_seed.php');
$t->assertNotNull('the seeding request answered', $seed);
$t->assertSame('the seeding request created its decorator instance', $seed['constructed'] ?? null, 1);
$sid = $seed['sid'] ?? null;
$t->assertType('it opened a session', $sid, 'string');

$probe = $get(
    'http://127.0.0.1/tests/worker_trad/fixture_autostart_decorator_probe.php',
    'PHPSESSID=' . (is_string($sid) ? $sid : '')
);
$t->assertNotNull('the next request answered', $probe);
$t->assertTrue('its session woke the object up', $probe['woken'] ?? null);
$t->assertSame('the wake-up made its decorated call', $probe['log_at_wake'] ?? null, ['before', 'after']);
$t->assertSame('the script made its own', $probe['log'] ?? null, ['before', 'after', 'before', 'after']);
$t->assertSame('one decorator instance served both calls', $probe['constructed'] ?? null, 1);

$t->assertTrue(
    'both requests ran on the same worker, not this one',
    is_int($seed['worker'] ?? null)
        && $seed['worker'] !== oxphp_worker_id()
        && ($probe['worker'] ?? null) === $seed['worker']
);

$t->done();
