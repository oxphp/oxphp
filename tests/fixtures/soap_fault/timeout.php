<?php

declare(strict_types=1);

// The timeout case, handled by a script that runs once per request.

require __DIR__ . '/slow_client.php';

echo soap_timeout_answer();
