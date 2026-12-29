<?php

declare(strict_types=1);

// The errors PHP records while it links a class, to display them once that is done or to
// keep them with the class in OPcache's cache, stay with the request that links it. The
// list of them is the thread's.
//
// ?step=overlap: two inner requests link a class each, and wait in the output handler
// their errors are displayed through. The first is over with the second in the middle of
// its own. ?step=recycle has the worker replaced, for ?step=cached to load both classes
// from that cache, with the errors kept there. ?step=fatal: the first ends with a fatal
// error as the first of its own is displayed, and the second with one that has nothing to
// do with any class. ?step=dies: linking the first's class fails, and the second links its
// own while the first waits in what displays its first error, which from PHP 8.5 on is kept
// until that failure. ?step=fiber: both link theirs in a Fiber, and that error ends it. The
// names of the classes are long, and so are the errors.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

$step = (string) ($_GET['step'] ?? '');
$t = new TestCase("errors_of_a_class_being_linked_stay_with_their_request ({$step})", 'fibers');

if ($step === 'recycle') {
    OxPHP\Server\Worker::current()->scheduleExit();
    $t->assertTrue('the worker is to be replaced', true);
    $t->done();
}

$list = sys_get_temp_dir() . '/oxphp-linked-classes.json';
$methods = ['offsetExists($at)', 'offsetGet($at)', 'offsetSet($at, $to)', 'offsetUnset($at)', 'count()']; // in the order PHP checks them
if ($step !== 'cached') {
    $ids = ['first' => 'first_' . bin2hex(random_bytes(4)), 'second' => 'second_' . bin2hex(random_bytes(4))];
    file_put_contents($list, json_encode($ids));
    foreach ($ids as $id) {
        $file = sys_get_temp_dir() . "/oxphp-linked-{$id}.php";
        $name = $id . ($step === 'fiber' ? str_repeat('x', 100_000) : '');
        file_put_contents($file, "<?php\nclass OxphpLinked_{$name} extends OxphpLinkedClassParent implements ArrayAccess, Countable\n{\n    function "
            . implode(" {}\n    function ", $step === 'dies' && $id === $ids['first'] ? array_slice($methods, 0, 2) : $methods)
            . " {}\n}\n");
    }
} else {
    $ids = json_decode((string) file_get_contents($list), true);
    unlink($list);
}

$fixture = '/tests/fibers/fixture_links_a_class_with_errors_shown_through_a_wait.php';
if ($step === 'fatal') {
    $first = thread_cell_read(thread_cell_send("{$fixture}?id={$ids['first']}&fatal=1"));
    $second = thread_cell_read(thread_cell_send($fixture));
    $t->assertContains('the first ended with its fatal error', $first['headers'], '500 ');
    $t->assertContains('and the second with its own', $second['body'], 'OxphpLinkedTwice');
    $t->assertNotContains('it is shown none of the first', $second['body'], 'OxphpLinked_');
    array_map(static fn (string $id) => unlink(sys_get_temp_dir() . "/oxphp-linked-{$id}.php"), $ids);
    unlink($list);
    $t->done();
}
if ($step === 'dies') {
    $first = thread_cell_send("{$fixture}?id={$ids['first']}&dies=1&wait=0.2", 10.0);
    usleep(50_000); // hooked: the first waits at its first error
    $second = json_decode(thread_cell_read(thread_cell_send("{$fixture}?id={$ids['second']}"))['body'], true);
    $first = thread_cell_read($first, 10.0)['body'];
    $t->assertCount('the second was shown the errors of its own class', $second ?? [], count($methods));
    preg_match_all('/OxphpLinked_(\w+)::(\w+)\([^)]*\) should/', $first, $of);
    $t->assertSame(
        'the first was shown those of its own',
        [$of[1], $of[2]],
        [[$ids['first'], $ids['first']], ['offsetExists', 'offsetGet']]
    );
    $t->assertContains('and the failure', $first, "Class OxphpLinked_{$ids['first']} contains 3 abstract methods");
    array_map(static fn (string $id) => unlink(sys_get_temp_dir() . "/oxphp-linked-{$id}.php"), $ids);
    unlink($list);
    $t->done();
}
if ($step === 'fiber') {
    $used = [];
    foreach ($ids as $id) {
        $before = memory_get_usage();
        $ended = thread_cell_read(thread_cell_send("{$fixture}?id={$id}&fatal=1&fiber=1"));
        $used[] = memory_get_usage() - $before;
        $t->assertContains('the request ended with its fatal error', $ended['headers'], '500 ');
        unlink(sys_get_temp_dir() . "/oxphp-linked-{$id}.php");
    }
    unlink($list);
    $t->assertLessThan('the errors go with the Fiber', $used[1], 650_000); // five of them, and what a fatal error costs
    $t->done();
}
if ($step === 'overlap') {
    $first = thread_cell_send("{$fixture}?id={$ids['first']}&wait=0.1", 10.0);
    usleep(50_000); // hooked: the first waits at its first error
    $second = thread_cell_send("{$fixture}?id={$ids['second']}&wait=0.3", 10.0);
} else {
    $first = thread_cell_send("{$fixture}?id={$ids['first']}", 10.0);
    $second = thread_cell_send("{$fixture}?id={$ids['second']}", 10.0);
}
foreach (['first' => $first, 'second' => $second] as $name => $sock) {
    $body = thread_cell_read($sock, 10.0)['body'];
    $shown = json_decode($body, true);
    $t->assertTrue("the {$name} answered", is_array($shown));
    preg_match_all('/Return type of OxphpLinked_(\w+)::(\w+)/', implode('', $shown ?? []), $of, PREG_SET_ORDER);
    $t->assertSame(
        "the {$name} was shown the errors of its own class, each once",
        array_map(static fn (array $one): array => [$one[1], $one[2]], $of),
        array_map(static fn (string $method): array => [$ids[$name], strstr($method, '(', true)], $methods)
    );
}

if ($step === 'cached') {
    array_map(static fn (string $id) => unlink(sys_get_temp_dir() . "/oxphp-linked-{$id}.php"), $ids);
}

$t->done();
