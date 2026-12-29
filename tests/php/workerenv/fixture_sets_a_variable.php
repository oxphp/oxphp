<?php

declare(strict_types=1);

// A request's own value for a variable both bootstraps set. It ends with the request.

putenv('OX_WORKER_ENV_EACH=request');
echo getenv('OX_WORKER_ENV_EACH');
