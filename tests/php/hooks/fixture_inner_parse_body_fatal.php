<?php

declare(strict_types=1);

// Inner request of hooks/test_request_parse_body_fatal_leaves_no_options: parses
// its own urlencoded PUT body with request_parse_body(['max_input_vars' => 1]) and
// fatals from inside the call, on the warning that limit raises.

if (!function_exists('oxphp_rpb_options_fatal')) {
    function oxphp_rpb_options_fatal(): void
    {
        class OxphpRpbOptionsFatal
        {
        }
    }
}

set_error_handler(static function (): bool {
    oxphp_rpb_options_fatal();
    oxphp_rpb_options_fatal();
    return true;
});
request_parse_body(['max_input_vars' => 1]);
restore_error_handler();
echo "INNER-NOT-FATAL\n";
