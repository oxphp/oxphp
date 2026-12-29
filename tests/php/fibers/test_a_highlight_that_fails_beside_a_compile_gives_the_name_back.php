<?php

declare(strict_types=1);

// A fatal error in the middle of highlight_string(), called while PHP compiles another
// text, leaves the worker no copy of the name of that text.
//
// The name starts with the path of the file that has the text compiled. So the same
// requests are sent for a file with a short path and for one with a path of some 3,800
// characters. PHP itself loses five strings with that path on such an error, in the C code
// it cuts off, and for the long one each takes a page of memory: a copy more would be six.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

$t = new TestCase('a_highlight_that_fails_beside_a_compile_gives_the_name_back', 'fibers');

$root = sys_get_temp_dir() . '/oxphp-highlight-' . bin2hex(random_bytes(4));
$deep = $root . str_repeat('/' . str_repeat('d', 249), 15);
mkdir($deep, 0777, true);
foreach ([$root, $deep] as $dir) {
    copy(__DIR__ . '/fixture_highlights_beside_a_compile.php', $dir . '/fixture.php');
}

$fixture = '/tests/fibers/fixture_highlights_beside_a_compile.php?from=dies&by=';
$requests = 10;
$grown = static function (string $dir) use ($t, $fixture, $requests): int {
    $before = memory_get_usage();
    $answers = [];
    for ($i = 0; $i < $requests; $i++) {
        thread_cell_read(thread_cell_send('/')); // three failures in a row would have the worker replaced
        $sock = thread_cell_send($fixture . urlencode($dir . '/fixture.php'));
        $answers[] = strtok(thread_cell_read($sock)['headers'], "\r\n");
    }
    $grown = memory_get_usage() - $before;
    $t->assertSame('every request ended with its fatal error', array_unique($answers), ['HTTP/1.0 500 Internal Server Error']);

    return $grown;
};

$grown($root); // what the first ones leave for good is not counted
$grown($deep);
$short = $grown($root);
$long = $grown($deep);
$t->assertLessThan('no more of the name stays than PHP loses itself', $long - $short, $requests * 5 * 4_096);

unlink($deep . '/fixture.php');
unlink($root . '/fixture.php');
for ($dir = $deep; $dir !== $root; $dir = dirname($dir)) {
    rmdir($dir);
}
rmdir($root);

$t->done();
