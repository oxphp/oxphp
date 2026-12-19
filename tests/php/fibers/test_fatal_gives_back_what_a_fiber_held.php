<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// What the frames of a Fiber hold goes with the request a fatal ends, as what the
// request's own frames hold does: the engine frees the Fiber's VM stack on the way out
// of it and gives back nothing that stood there, and a Fiber still waiting at a
// suspend keeps even its stacks. The C stack is mapped apart from the heap, so a
// worker that loses one at every fatal runs out of mappings with its heap unmoved.

// Null when the inner request could not be sent.
$get = static function (string $path): ?string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return null;
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/fibers/{$path} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};

$t = new TestCase('fatal_gives_back_what_a_fiber_held', 'fibers');

$forms = [
    'fiber' => 'request,function',
    'nested' => 'request,function',
    'generator' => 'request,generator,subject,function',
    'delegated' => 'request,delegating,generator,subject,function',
    'included' => 'request,function,script',
    'autoloaded' => 'request,function,script',
    'pending' => 'request,function,argument',
    'waiting' => 'request,function',
    'included_waiting' => 'request,function,script',
    'autoloaded_waiting' => 'request,function,script',
    'pending_waiting' => 'request,function,argument',
];
foreach ($forms as $form => $held) {
    $resp = (string) $get("fixture_fatal_fiber_frames.php?form={$form}");
    // So that the fatals do not add up to having the worker replaced.
    $get('fixture_fatal.php');

    $made = preg_match('/^MADE:(.*)$/m', $resp, $m) ? explode(',', $m[1]) : [];
    sort($made);
    $expected = explode(',', $held);
    sort($expected);
    $t->assertContains("{$form}: the request ended in the fatal", $resp, 'ERROR:Cannot');
    $t->assertSame("{$form}: with every frame in place", $made, $expected);
    $t->assertContains("{$form}: nothing they held outlives it", $resp, "STANDING:\n");
}

$mappings = static fn (): int => count(file('/proc/self/maps'));
$before = $mappings();
for ($i = 0; $i < 20; $i++) {
    $get('fixture_fatal_fiber_frames.php?form=waiting');
    $get('fixture_fatal.php');
    $get('fixture_fatal_fiber_frames.php?form=cycle');
    $get('fixture_fatal.php');
}
$went = (string) $get('fixture_fatal_fiber_frames.php?form=let_go');
$t->assertContains('let_go: the request ended in the fatal', $went, 'ERROR:Cannot');
$t->assertContains('let_go: and its Fiber was started', $went, 'MADE:request,function');
$t->assertContains('let_go: the code that let go of it went on', $went, 'WENT-ON:16000');
$t->assertContains('let_go: and what it held is gone', $went, "STANDING:\n");
$get('fixture_fatal.php');

$displayed = (string) $get('fixture_fatal_fiber_frames.php?form=displayed');
$t->assertContains('displayed: the request ended in the fatal', $displayed, 'ERROR:Cannot');
$t->assertContains('displayed: and Fibers were started as it was displayed', $displayed, 'MADE:request,function');
gc_collect_cycles(); // this request keeps the worker from its own
$grown = $mappings() - $before;
// A stack and its guard page make two.
$t->assertTrue("40 Fibers left waiting keep no C stack mapped ({$grown} mappings more)", $grown < 20);

$displayed = (string) $get('fixture_fatal_fiber_frames.php?form=displayed_generator');
$t->assertContains('displayed_generator: the request ended in the fatal', $displayed, 'ERROR:Cannot');
$t->assertContains('displayed_generator: and the Fiber waits in its generator', $displayed, 'MADE:request,function');
$collected = (string) $get('fixture_fatal_fiber_frames.php?form=collected');
$t->assertContains('displayed_generator: calls go on where they were once it is collected', $collected, 'COLLECTED:16000');

$t->assertTrue('the worker still serves this request', oxphp_is_worker());

$t->done();
