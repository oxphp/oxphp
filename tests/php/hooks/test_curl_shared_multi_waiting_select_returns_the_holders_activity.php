<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/net_helper.php';

// Two requests loop on one shared multi handle and take turns in
// curl_multi_select(): while the holder's select is in libcurl, this request's
// waits for it. A transfer of this request ends inside the holder's select, which
// returns on its data, and the holder's curl_multi_exec() finishes it. Handed the
// turn after that, this request's select returns what the holder's returned at
// once, as it would have had it been the one in libcurl, so the loop sees its
// transfer done at once instead of after waiting in libcurl, up to its timeout,
// for data on transfers that have none. It does not pass the count on to the
// holder's next select in turn: the two loops would then hand the turn back and
// forth, every select returning at once and neither waiting for data.
//
// With nothing to read, each select lasts its 1 s timeout. This request adds its
// transfers and lets the holder's loop alone take the wake-ups of their connects,
// so that its own loop starts while the holder is in a select: the holder's are
// then about [0, 1] s and [2, 3] s after the add, and the short transfer, 2.5 s,
// ends inside the second. The long one, 6 s, keeps this request's loop going with
// nothing to read until it stops, 4 s after the add.
//
//   ?scope=other-multi  the short transfer is in a multi handle of its own, driven
//                       by another request (fixture_curl_activity.php): a select
//                       that returns on it says nothing about this multi handle,
//                       and no select of this request's loop returns early.
//   ?timeout=negative   this request's selects are given a timeout ext/curl refuses:
//                       the one that waited is refused with ext/curl's ValueError
//                       too, rather than returning the holder's count.

$otherMulti = ($_GET['scope'] ?? '') === 'other-multi';
$negative = ($_GET['timeout'] ?? '') === 'negative';
$t = new TestCase('curl_shared_multi_waiting_select_returns_the_holders_activity', 'hooks');
$peer = net_peer_ip();

$holder = curl_hold_start('mode=multi&delay=6000&select=1');
$parked = curl_hold_parked($sharedState) && isset($sharedState['curl_mh']);
$t->assertTrue('the holding request reached its curl_multi_select() loop and is parked in it', $parked);
if (!$parked) {
    oxphp_async_await($holder, 12.0);
    $t->done();
}

$mh = $sharedState['curl_mh'];
$open = static function (string $path) use ($peer): \CurlHandle {
    $ch = curl_init("http://{$peer}:8080/{$path}");
    curl_setopt_array($ch, [CURLOPT_RETURNTRANSFER => true, CURLOPT_TIMEOUT => 8]);
    return $ch;
};
$long = $open('6000/long');
$short = $otherMulti ? null : $open('2500/short');
$added = [curl_multi_add_handle($mh, $long)];
if ($short !== null) {
    $added[] = curl_multi_add_handle($mh, $short);
}
$addedAt = microtime(true);
$activity = $otherMulti ? curl_hold_start('delay=2500', 'fixture_curl_activity.php') : null;

oxphp_usleep(300_000);

$selects = [];
$seenAt = null;
$until = $addedAt + 4.0;
while (microtime(true) < $until) {
    curl_multi_exec($mh, $running);
    if ($short !== null && $seenAt === null && curl_multi_getcontent($short) === 'curl-done:/2500/short') {
        $seenAt = microtime(true);
    }
    $started = microtime(true);
    try {
        $returned = curl_multi_select($mh, $negative ? -1.0 : 1.0);
    } catch (\ValueError) {
        $returned = 'ValueError';
    }
    $selects[] = [$started, microtime(true), $returned];
}

$removed = [curl_multi_remove_handle($mh, $long)];
if ($short !== null) {
    $removed[] = curl_multi_remove_handle($mh, $short);
}
$held = oxphp_async_await($holder, 12.0);
$active = $activity !== null ? oxphp_async_await($activity, 12.0) : null;
$heldSelects = $held['selects'] ?? [];

$rel = static fn (array $s): string => sprintf('[%.3f, %.3f] -> %s', $s[0] - $addedAt, $s[1] - $addedAt, $s[2]);
$t->meta('selects', array_map($rel, $selects));
$t->meta('holder_selects', array_map($rel, array_values(array_filter($heldSelects, static fn (array $s): bool => $s[1] >= $addedAt))));

// The select of this request that waited behind a select in libcurl ending at $at:
// it began after that one did, and was still going when it ended.
$waiting = static function (array $inLibcurl, float $at) use ($selects): ?array {
    foreach ($selects as $s) {
        if ($s[0] > $inLibcurl[0] && $s[0] < $at && $s[1] >= $at) {
            return $s;
        }
    }
    return null;
};

$t->assertSame('every curl_multi_add_handle() succeeded', $added, array_fill(0, count($added), CURLM_OK));
if (!$negative) {
    $t->assertTrue(sprintf("this request's loop made a handful of curl_multi_select() calls over 3.7 s (%d)",
            count($selects)), count($selects) >= 1 && count($selects) <= 20);
}
$t->assertTrue(sprintf("and so did the holder's over its 6 s (%d)", count($heldSelects)),
    count($heldSelects) >= 1 && count($heldSelects) <= 20);

if (!$otherMulti) {
    // The holder's first select to return activity after the connects: the one the
    // short transfer's answer ended.
    $holderSelect = null;
    foreach ($heldSelects as $s) {
        if ($s[1] >= $addedAt + 1.0 && $s[2] > 0) {
            $holderSelect = $s;
            break;
        }
    }
    $mine = $holderSelect !== null ? $waiting($holderSelect, $holderSelect[1]) : null;
    $t->assertTrue("a select of the holder's returned on the short transfer's answer, while this request's waited for it",
        $holderSelect !== null && $mine !== null);
    if ($holderSelect !== null && $mine !== null && $negative) {
        $t->assertSame("this request's select that waited was refused by ext/curl", $mine[2], 'ValueError');
    } elseif ($holderSelect !== null && $mine !== null) {
        $t->assertTrue(sprintf("this request's select returned activity, as the holder's did (%d, %d)",
                $mine[2], $holderSelect[2]), $mine[2] > 0);
        $t->assertTrue(sprintf('and at once (%.3f s after the holder\'s)', $mine[1] - $holderSelect[1]),
            $mine[1] - $holderSelect[1] < 0.15);
        $t->assertTrue(sprintf('so the loop saw its transfer done %.3f s after the holder\'s select returned on it',
                ($seenAt ?? INF) - $holderSelect[1]), $seenAt !== null && $seenAt - $holderSelect[1] < 0.3);
    }
    $t->assertSame("this request's short transfer completed", curl_multi_getcontent($short), 'curl-done:/2500/short');
} else {
    $activitySelect = null;
    foreach ($active['selects'] ?? [] as $s) {
        if ($s[1] >= $addedAt + 1.0 && $s[2] > 0) {
            $activitySelect = $s;
            break;
        }
    }
    $holderSelect = null;
    foreach ($activitySelect !== null ? $heldSelects : [] as $s) {
        if ($s[0] < $activitySelect[1] && $s[1] >= $activitySelect[1]) {
            $holderSelect = $s;
            break;
        }
    }
    $mine = $holderSelect !== null ? $waiting($holderSelect, $activitySelect[1]) : null;
    $t->meta('activity_selects', array_map($rel, $active['selects'] ?? []));
    $t->assertTrue("the other request's select returned on its transfer's answer while the holder's select was in libcurl and this request's waited for it",
        $mine !== null);
    $early = array_values(array_filter($selects, static fn (array $s): bool => $s[2] !== 0));
    $t->assertSame("no select of this request's loop returned anything but 0: no transfer in its multi handle had data",
        array_map($rel, $early), []);
    $t->assertSame("the other request's transfer completed", $active['body'] ?? $active, 'curl-done:/2500/activity');
}

$t->assertSame('every curl_multi_remove_handle() succeeded', $removed, array_fill(0, count($removed), CURLM_OK));
$t->assertSame("the holder's transfer got its whole answer", $held['body'] ?? $held, 'curl-done:/6000/holder');

unset($sharedState['curl_mh'], $sharedState['curl_ch'], $sharedState['curl_parked'],
    $sharedState['curl_in_select'], $sharedState['curl_select_started']);

$t->done();
