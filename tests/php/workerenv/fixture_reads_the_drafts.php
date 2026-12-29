<?php

declare(strict_types=1);

// Asked by the bootstrap that has set the two and is to change them.

echo json_encode([getenv('OX_WORKER_ENV_REVISED'), getenv('OX_WORKER_ENV_DROPPED')]);
