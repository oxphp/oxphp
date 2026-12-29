<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// A request that dies in the middle of token_get_all() or PhpToken::tokenize()
// with TOKEN_PARSE takes nothing of the next compile on its worker.
//
// With TOKEN_PARSE the tokenizer has PHP's scanner tell it of every token, and
// points it at a list in its own frame. A fatal in the middle leaves that frame
// without taking the scanner off it, so the next file compiled would write its
// tokens where that frame was.
//
// ?call= picks the function, ?fiber=1 runs it in a Fiber of the application's.

$call = ($_GET['call'] ?? '') === 'tokenize' ? 'tokenize' : 'all';
$fiber = ($_GET['fiber'] ?? '') === '1' ? '1' : '0';
$t = new TestCase("a_token_parse_that_fails_leaves_the_next_compile_its_own ($call, fiber=$fiber)", 'fibers');

$sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
stream_set_timeout($sock, 10);
fwrite($sock, "GET /tests/fibers/fixture_token_parse_fatal.php?call=$call&fiber=$fiber HTTP/1.0\r\n"
    . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
$failed = (string) stream_get_contents($sock);
fclose($sock);
$t->assertContains('a neighbour failed in the middle of the scan', $failed, ' 500 ');

// New to the worker and to OPcache, so each is scanned here.
$sum = 0;
for ($i = 0; $i < 20; $i++) {
    $file = sys_get_temp_dir() . '/ox-token-parse-' . bin2hex(random_bytes(6)) . '.php';
    file_put_contents($file, '<?php return ' . str_repeat('1 + ', 50) . "$i;");
    $sum += include $file;
    unlink($file);
}
$t->assertSame('files compiled on the worker after it are whole', $sum, 20 * 50 + 190);
$t->assertSame('and so is a scan', count(token_get_all('<?php $a = 1;', TOKEN_PARSE)), 7);

$t->done();
