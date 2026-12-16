<?php

declare(strict_types=1);

// Runner-side test: as test_finish_request_in_shutdown_after_a_throw, with a
// status the script set before it threw, which wins over the 500.

register_shutdown_function('oxphp_finish_request');
http_response_code(503);
echo 'body';
throw new RuntimeException('probe');
