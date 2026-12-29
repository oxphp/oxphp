<?php

declare(strict_types=1);

// Inner request for the tests a_highlight_beside_a_compile_names_where_its_text_is_from and
// a_highlight_that_fails_beside_a_compile_gives_the_name_back.
//
// Has PHP display a warning of a text it is still compiling, and calls highlight_string()
// meanwhile: from the output handler the warning goes through, or for ?from=headers from
// the callback PHP calls ahead of the first output. The text highlighted has a warning of
// its own, and PHP says of it where the text came from: that is the answer, as JSON.
//
// ?from=dies: from that callback too, and the highlighted text goes through an output
// handler that ends the request with a fatal error. Never answers 200.
//
// &by=<file> has the copy of this file at that path do it.

if (isset($_GET['by']) && $_GET['by'] !== __FILE__) {
    include $_GET['by'];

    return;
}

ini_set('display_errors', '1');
set_error_handler(null); // the worker can have one of an earlier request standing

$from = (string) ($_GET['from'] ?? '');
$named = [];
$highlight = static function () use (&$named, $from): void {
    if ($named !== []) {
        return;
    }
    $named[] = 'highlighting';
    if ($from === 'dies') {
        require_once $_SERVER['DOCUMENT_ROOT'] . '/tests/engine_fatal.php';
        ob_start(static function (string $output): string {
            engine_fatal('OxphpHighlightFatal');
        }, 1);
    }
    $named = [];
    $kept = [];
    for ($i = 0; $i < 10; $i++) { // each gives back the name it was lent, and no more
        highlight_string('<?php "\\400";');
        $named[] = $last = (string) (error_get_last()['file'] ?? '');
        // Into the memory of the name, were it given up.
        $kept[] = str_repeat('j', strlen((string) strstr($last, '(2) : highlighted', true)));
    }
};
if ($from === 'output') {
    ob_start(static function (string $output) use ($highlight): string {
        $highlight();

        return '';
    }, 1);
} else {
    header_register_callback($highlight);
}
eval("\$text = <<<TEXT\n\\400\nTEXT;\n");
while (ob_get_level() > 0) {
    ob_end_clean();
}

echo "\n", json_encode($named);
