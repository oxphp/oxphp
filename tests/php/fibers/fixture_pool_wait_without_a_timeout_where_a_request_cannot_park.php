<?php

declare(strict_types=1);

// Inner request for
// fibers/test_a_pool_wait_without_a_timeout_throws_where_a_request_cannot_park.
// Asks the pool the driver leaves in $sharedState['forever_pool'] for a slot from a
// point where this request cannot park, which ?case= starts with:
//
// - eval: in the error handler a deprecation calls in the middle of a compile;
// - highlight: in the output handler highlight_string() prints through;
// - filter: in a FILTER_CALLBACK of filter_input_array() given a definitions array.
//
// It asks with acquire(), with with() where ?case= ends in "-with", and with
// acquireTimeout() where it ends in "-timeout". The outcome goes to $sharedState
// under pool_forever_<case>.

$case = (string) ($_GET['case'] ?? '');
$pool = $sharedState['forever_pool'];

$probe = static function () use ($case, $pool, &$sharedState): void {
    $start = microtime(true);
    try {
        if (str_ends_with($case, '-with')) {
            $outcome = $pool->with(static fn (\stdClass $slot): string => 'a slot');
        } else {
            $handle = str_ends_with($case, '-timeout') ? $pool->acquireTimeout(100) : $pool->acquire();
            $handle->release();
            $outcome = 'a slot';
        }
    } catch (\Throwable $e) {
        $outcome = get_class($e) . ': ' . $e->getMessage();
    }
    $sharedState["pool_forever_$case"] = ['outcome' => $outcome, 'elapsed' => microtime(true) - $start];
};

if (str_starts_with($case, 'eval')) {
    set_error_handler(static function () use ($probe): bool {
        $probe();

        return true;
    });
    eval('function oxphp_pool_wait_' . bin2hex(random_bytes(4)) . '($a = 1, $b) {}');
    restore_error_handler();
} elseif (str_starts_with($case, 'highlight')) {
    ob_start(static function (string $output) use ($probe): string {
        static $asked = false;
        if (!$asked) {
            $asked = true;
            $probe();
        }

        return $output;
    }, 1);
    highlight_string("<?php\necho 'one';\n");
    ob_end_flush();
} else {
    filter_input_array(INPUT_GET, ['k' => ['filter' => FILTER_CALLBACK, 'options' => static function (string $v) use ($probe): string {
        $probe();

        return $v;
    }]]);
}
