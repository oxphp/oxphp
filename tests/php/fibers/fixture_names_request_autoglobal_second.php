<?php

declare(strict_types=1);

// For fibers/test_request_autoglobal_built_between_slices, which says what loads it and
// when. Nothing else may.

function oxphp_reads_request_autoglobal_second(): ?array
{
    return $_REQUEST;
}
