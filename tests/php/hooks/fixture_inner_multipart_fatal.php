<?php

declare(strict_types=1);

// Inner request of hooks/test_multipart_bailout_leaves_parse_usable: parses its
// own chunked multipart PUT with request_parse_body() under a post_max_size its
// body exceeds, and fatals from the error handler on the warning that raises.
// The request carries no Content-Length, so the limit is not checked before the
// parse; rfc1867 raises it at the end of the parse, still inside it, as a
// warning even though request_parse_body() throws its other errors.
// With ?in=shutdown the call is made from a shutdown function, whose fatal the
// worker's handler arm never sees.

if (!function_exists('oxphp_rpb_multipart_fatal')) {
    function oxphp_rpb_multipart_fatal(): void
    {
        class OxphpRpbMultipartFatal
        {
        }
    }
}

$parse = static function (): void {
    set_error_handler(static function (int $errno, string $errstr): bool {
        if (str_contains($errstr, 'Actual POST length does not match Content-Length')) {
            oxphp_rpb_multipart_fatal();
            oxphp_rpb_multipart_fatal();
        }
        return true;
    });
    request_parse_body(['post_max_size' => 64]);
    restore_error_handler();
    echo "INNER-NOT-FATAL\n";
};

if (($_GET['in'] ?? '') === 'shutdown') {
    register_shutdown_function($parse);
} else {
    $parse();
}
