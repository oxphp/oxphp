<?php

declare(strict_types=1);

// Inner self-request for fibers/test_parked_request_takes_its_filter_input_along: prints
// the query and the cookies filter_input_array() gives it.

echo json_encode(filter_input_array(INPUT_GET)), json_encode(filter_input_array(INPUT_COOKIE));
