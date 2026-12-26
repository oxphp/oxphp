<?php

declare(strict_types=1);

// Inner self-requests for workerlocale/test_output_conversion_is_request_state.
//
//   part=a — sends its body through mb_output_handler() in two pieces and parks
//            between them; records when it was parked.
//   part=b — served meanwhile: first asks the handler for a piece with no first
//            one, which converts nothing, then runs a whole conversion of its own.

$window = sys_get_temp_dir() . '/oxphp-workerlocale-conversion-window.json';
mb_internal_encoding('UTF-8');
mb_http_output('SJIS');

if (($_GET['part'] ?? '') === 'b') {
    $unstarted = mb_output_handler("\u{3046}", PHP_OUTPUT_HANDLER_WRITE);
    $whole = mb_output_handler("\u{3046}", PHP_OUTPUT_HANDLER_START | PHP_OUTPUT_HANDLER_END);
    echo json_encode([
        'at' => microtime(true),
        'unstarted' => bin2hex($unstarted),
        'whole' => bin2hex($whole),
    ]);
    return;
}

ob_start('mb_output_handler', 1024);
echo str_repeat("\u{3042}", 512);            // past the chunk size: the handler starts
$parked = microtime(true);
usleep(1200000);                            // hooked: suspends this request fiber
file_put_contents($window, json_encode(['from' => $parked, 'to' => microtime(true)]));
echo str_repeat("\u{3044}", 16);
