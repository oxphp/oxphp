<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// To put an element in its place, SplHeap and SplPriorityQueue move others one by one,
// and have one in two places at once while compare() runs. A fatal in there ended the
// request, the heap was released with it, and that element freed twice: the server crashed.
// One that the worker keeps stayed locked, and refused every change from then on, as an
// ArrayObject did after a fatal in the callback of its uasort().

// Null when the inner request could not be sent.
$send = static function (string $path): mixed {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return null;
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/fibers/{$path} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    return $sock;
};
$read = static function (mixed $sock): ?string {
    if ($sock === null) {
        return null;
    }
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$get = static fn (string $path): ?string => $read($send($path));

$t = new TestCase('fatal_while_a_heap_is_put_in_order_keeps_the_server', 'fibers');

$all = range(10, 150, 10);
$cases = [];
foreach (['heap', 'queue'] as $of) {
    foreach (['insert', 'extract', 'next', 'each', 'to_array', 'unpack', 'wrapped'] as $do) {
        // At the last, the element on the move has passed others on its way.
        foreach ($do === 'insert' ? [1, 2, 4] : [1, 2, 3, 6] as $at) {
            $left = $do === 'insert' ? [0, ...$all] : array_slice($all, 1);
            $cases[] = [$of, $do, $at, implode(' ', $left) . ' corrupted 1'];
        }
    }
}
// Where an element was going is not known when PHP does the comparing: the heap is emptied.
foreach (['insert', 'extract', 'next', 'each', 'to_array', 'unpack', 'wrapped'] as $do) {
    $cases[] = ['text', $do, 2, 'corrupted 1'];
}
foreach (['sorted', 'iterated'] as $of) {
    $cases[] = [$of, 'sort', 3, implode(' ', [...$all, 160])];
}

foreach ($cases as [$of, $do, $at, $held]) {
    $query = "fixture_fatal_in_a_heap.php?of={$of}&do={$do}&key={$at}";
    $name = "{$of}, {$do}, comparison {$at}";
    $t->assertContains("{$name}: a fatal ends it", (string) $get("{$query}&at={$at}"), 'OxphpHeapFatal');
    $get('fixture_fatal.php'); // so that the fatals do not add up to having the worker replaced
    $t->assertContains("{$name}: and it ends one that is kept", (string) $get("{$query}&at={$at}&kept=1"), 'OxphpHeapFatal');
    $get('fixture_fatal.php');
    $t->assertContains("{$name}: which holds each of its elements once", (string) $get("{$query}&kept=1"), "HELD:{$held}\n");
}

// The heap of a request that waits in its compare() is none of another one's.
$query = 'fixture_fatal_in_a_heap.php?of=heap&do=insert&key=waits&kept=1';
$waiting = $send("{$query}&at=2&waits=1");
$fatal = (string) $get('fixture_fatal_in_a_heap.php?of=text&do=insert&key=beside&at=2');
$answered = [$waiting];
$none = null;
$t->assertContains('a fatal while another request waits in a comparison', $fatal, 'OxphpHeapFatal');
$t->assertSame('that one still waits', stream_select($answered, $none, $none, 0), 0);
$t->assertContains('it goes on', (string) $read($waiting), "SPARED\n");
$t->assertContains('and its heap is whole', (string) $get($query), 'HELD:' . implode(' ', [0, ...$all]) . " whole 1\n");

$t->done();
