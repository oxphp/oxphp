<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// What filter_input() reads belongs to a request, and goes with it: PHP code that runs on
// the worker with no request in flight must not be answered from the last one's.
//
// ?step=leave&secret=… drops an object in a cycle and ends in a fatal, after which the
// worker collects cycles before it takes another request. The object's destructor asks for
// the input there. ?step=look, with no request between the two, says what it was told.

if (!class_exists('OxphpInputAsker', false)) {
    final class OxphpInputAsker
    {
        public static ?array $told = null;
        public ?self $self = null;

        public function __destruct()
        {
            self::$told = [
                'input' => filter_input(INPUT_GET, 'secret'),
                'has' => filter_has_var(INPUT_GET, 'secret'),
                'get' => $_GET['secret'] ?? null,
            ];
        }
    }

    function oxphp_input_asker_fatal(): void
    {
        class OxphpInputAskerFatal
        {
        }
    }
}

if (($_GET['step'] ?? '') === 'leave') {
    OxphpInputAsker::$told = null;
    $asker = new OxphpInputAsker();
    $asker->self = $asker;
    unset($asker);
    oxphp_input_asker_fatal();
    oxphp_input_asker_fatal();
}

$t = new TestCase('the_input_of_a_request_is_gone_between_requests', 'fibers');
$t->assertNotNull('code ran between the requests', OxphpInputAsker::$told);
$t->assertNull('filter_input() told it nothing', OxphpInputAsker::$told['input'] ?? null);
$t->assertFalse('nor did filter_has_var()', OxphpInputAsker::$told['has'] ?? true);
$t->assertNull('nor $_GET', OxphpInputAsker::$told['get'] ?? null);
$t->done();
