<?php

declare(strict_types=1);

// Not a TestCase test: the request fatals at its end, after its body has been
// written, so its response is the fatal's. The next suite line,
// hooks/test_worker_serves_after_input_filter_close?case=bodyfatal, says
// whether the worker came through. A filter on the request body runs its
// onClose() when the body is closed at the end of the request, and this one
// fatals there.

set_error_handler(null);

require_once __DIR__ . '/../engine_fatal.php';

if (!class_exists('OxPHPBodyFatalOnCloseFilter', false)) {
    class OxPHPBodyFatalOnCloseFilter extends php_user_filter
    {
        public function onClose(): void
        {
            @file_put_contents('/tmp/oxphp-input-filter-close-bodyfatal', (string) time());

            engine_fatal('OxphpFatalOnBodyFilterClose');
        }

        /** @param resource $in @param resource $out */
        public function filter($in, $out, &$consumed, bool $closing): int
        {
            return PSFS_PASS_ON;
        }
    }
}

if (!in_array('oxphp-body-fatal-on-close', stream_get_filters(), true)) {
    stream_filter_register('oxphp-body-fatal-on-close', OxPHPBodyFatalOnCloseFilter::class);
}

if (is_file('/tmp/oxphp-input-filter-close-bodyfatal')) {
    unlink('/tmp/oxphp-input-filter-close-bodyfatal');
}

$body = null;
foreach (get_resources('stream') as $id => $res) {
    $meta = stream_get_meta_data($res);
    if ($meta['stream_type'] === 'TEMP' && !isset($meta['uri']) && ($body === null || $id > $body)) {
        $body = $id;
    }
}
if ($body === null) {
    echo "NO-BODY\n";
    return;
}
stream_filter_append(get_resources('stream')[$body], 'oxphp-body-fatal-on-close', STREAM_FILTER_READ);

echo "ARMED\n";
