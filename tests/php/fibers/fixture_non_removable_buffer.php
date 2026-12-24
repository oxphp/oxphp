<?php

declare(strict_types=1);

// Inner request for fibers/test_non_removable_buffer_ends_with_its_request.
// ?leave=1 writes into a buffer that ob_end_*() cannot remove, and leaves it
// open.

if (isset($_GET['leave'])) {
    ob_start(null, 0, PHP_OUTPUT_HANDLER_CLEANABLE | PHP_OUTPUT_HANDLER_FLUSHABLE);
    echo 'left';

    return;
}

echo 'next';
