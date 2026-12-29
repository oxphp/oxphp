<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/ini_put_back_probe.php';

// Follows fibers/test_ini_put_back_fatal_leaves_the_error_handler_whole, on the
// worker that replaced the one it ran on, which left its state in a file on its
// way out: a moment after this request is taken, it can be.

$t = new TestCase('ini_put_back_fatal_leaves_the_error_handler_whole_probe', 'fibers');

$deadline = microtime(true) + 5.0;
while (!is_file(OxphpIniPutBackProbe::HANDLER_STATE) && microtime(true) < $deadline) {
    usleep(50_000);
    clearstatcache();
}
$state = is_file(OxphpIniPutBackProbe::HANDLER_STATE)
    ? json_decode((string) file_get_contents(OxphpIniPutBackProbe::HANDLER_STATE), true)
    : null;

$t->assertTrue('the previous line left its state', is_array($state));
$t->assertSame('its error and the one in its Fiber were handled', $state['calls'] ?? null, 2);
$t->assertTrue('the handler was whole as the worker ended', $state['whole'] ?? null);

$t->done();
