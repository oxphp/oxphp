<?php

declare(strict_types=1);

// Runner-side test: a request that throws, and whose shutdown function then
// finishes the response, answers 500 — in worker mode too, where the handler's
// exception is caught by the request's fiber rather than by the engine.

register_shutdown_function('oxphp_finish_request');
echo 'body';
throw new RuntimeException('probe');
