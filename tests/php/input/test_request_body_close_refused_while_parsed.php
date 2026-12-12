<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// The application's error handler must not be able to close the request body
// while request_parse_body() is reading it: PHP reads on once the handler
// returns, and a freed body faults the process.
//
// Three routes, one per way PHP holds the body across a warning:
//   length  — sapi_read_standard_form_data() warns that a chunked body exceeds
//             post_max_size, then rewinds SG(request_info).request_body without
//             checking it;
//   nesting — php_std_post_handler() warns about a variable nested too deeply
//             (only with display_errors off) and goes on reading the stream it
//             took from SG() into a local before the loop;
//   nested  — the same warning on a chunked body; the handler calls
//             request_parse_body() itself, which puts a new body in SG() while
//             the outer handler still reads its own, named nowhere but in its
//             local. The nested call warns that the body exceeds its limit, and a
//             handler installed for it closes bodies too: one parse inside
//             another, each reading a body of its own.
//
// The handlers close every request body they can find (TEMP streams with no
// URI) and record what fclose() answered. Every close must be refused, and the
// parse must have read the whole body. Run in the classic mode (default) and in
// worker mode (hooks).

$route = (string) ($_GET['route'] ?? '');
$t = new TestCase('request_body_close_refused_while_parsed', 'input');

$trigger = $route === 'length' ? 'Actual POST length does not match' : 'nesting level exceeded';
$closes = [];
$switchBlocked = null;
$nested = null;
$fired = false;

$closeBodies = static function () use (&$closes): void {
    foreach (get_resources('stream') as $res) {
        // A close of a body closes the stream inside it, listed after it.
        if (get_resource_type($res) !== 'stream') {
            continue;
        }
        $meta = stream_get_meta_data($res);
        if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri'])) {
            $closes[] = @fclose($res);
        }
    }
};

set_error_handler(static function (int $errno, string $errstr) use (
    $route, $trigger, $closeBodies, &$closes, &$switchBlocked, &$nested, &$fired
): bool {
    if (!str_contains($errstr, $trigger) || $fired) {
        return true;
    }
    $fired = true;
    if ($route === 'nested') {
        set_error_handler(static function (int $errno, string $errstr) use ($closeBodies): bool {
            if (str_contains($errstr, 'Actual POST length does not match')) {
                $closeBodies();
            }
            return true;
        });
        $nested = request_parse_body(['post_max_size' => '1']);
        restore_error_handler();
    }
    try {
        (new \Fiber(static function (): void {
        }))->start();
        $switchBlocked = false;
    } catch (\FiberError) {
        $switchBlocked = true;
    }
    $closeBodies();
    return true;
});

ini_set('display_errors', '0');
$result = request_parse_body($route === 'length' ? ['post_max_size' => '1'] : []);
restore_error_handler();

$t->meta('closes', $closes);
// nested: two bodies seen by the nested call's handler, two by the outer one.
$t->assertGreaterThan('the error handlers found the bodies being parsed', count($closes), $route === 'nested' ? 3 : 0);
$t->assertSame('every close of a body being parsed was refused', array_values(array_filter($closes)), []);
$t->assertSame('fiber switching is blocked inside the parse', $switchBlocked, true);
if ($route === 'nested') {
    $t->assertType('the nested call returned', $nested, 'array');
}
if ($route !== 'length') {
    $t->assertCount('the parse read the body to its end', $result[0]['c'] ?? [], 300);
}
$t->done();
