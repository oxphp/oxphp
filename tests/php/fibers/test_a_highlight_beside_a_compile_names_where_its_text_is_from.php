<?php

declare(strict_types=1);

// PHP displays the warnings of an eval()ed text while it still compiles it, and what they
// are displayed through can call highlight_string(). For the name of the text it
// highlights, PHP takes the name of the one being compiled, without a look at whether
// there is one: with none, the server crashes.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/thread_cell_probe.php';

$from = ($_GET['from'] ?? '') === 'headers' ? 'headers' : 'output';
$t = new TestCase("a_highlight_beside_a_compile_names_where_its_text_is_from ({$from})", 'fibers');

$fixture = '/tests/fibers/fixture_highlights_beside_a_compile.php';
$answer = thread_cell_read(thread_cell_send("{$fixture}?from={$from}"));
$t->assertContains('the request is answered', $answer['headers'], ' 200 ');
$named = json_decode((string) strrchr($answer['body'], "\n"), true);
$t->assertCount('each of ten texts highlighted has the same name', array_unique((array) $named), 1);
$t->assertMatch(
    'after the one being compiled',
    (string) ($named[0] ?? ''),
    "~/fixture_highlights_beside_a_compile\\.php\\(\\d+\\) : eval\\(\\)'d code\\(2\\) : highlighted code$~"
);

$t->done();
