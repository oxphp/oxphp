<?php

declare(strict_types=1);

// The request after one that left something on the worker.

require_once __DIR__ . '/destruct_probe.php';

OxphpDestructProbe::mark('next_ran');
echo 'served';
