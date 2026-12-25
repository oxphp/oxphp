<?php

declare(strict_types=1);

// The timeout case, handled by a script that runs once per request, with the
// call made through __soapCall() where the worker makes it through __call().

require __DIR__ . '/slow_client.php';

echo soap_timeout_answer(true);
