<?php

declare(strict_types=1);

// Inner request for fibers/test_a_token_parse_that_fails_leaves_the_next_compile_its_own.
//
// Fails with a fatal error in the middle of token_get_all() of a script with
// TOKEN_PARSE, or of PhpToken::tokenize() for ?call=tokenize; in a Fiber of its
// own for ?fiber=1. The scanner's warning about an octal escape is displayed
// through an output handler, and that is what fails. Never answers 200.

require_once __DIR__ . '/../engine_fatal.php';

$scan = static fn () => ($_GET['call'] ?? '') === 'tokenize'
    ? PhpToken::tokenize('<?php $a = "\400"; $b = 1;', TOKEN_PARSE)
    : token_get_all('<?php $a = "\400"; $b = 1;', TOKEN_PARSE);

ini_set('display_errors', '1');
set_error_handler(null); // the worker can have one of an earlier request standing
ob_start(static function (string $output): string {
    engine_fatal('OxphpTokenParseFatal');
}, 1);
($_GET['fiber'] ?? '') === '1' ? (new Fiber($scan))->start() : $scan();
ob_end_clean();

echo 'the scan went through';
