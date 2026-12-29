<?php

declare(strict_types=1);

// Has the worker that serves this exit; with ?setter=1, the one whose bootstrap set the
// variables, and with ?newest=1 the one that booted last, whichever of the two that is.

require_once __DIR__ . '/lib.php';

$thisOne = match (true) {
    isset($_GET['setter']) => $workerSetTheVariables,
    isset($_GET['newest']) => $workerBoot === count(worker_env_boots(0)),
    default => true,
};
if ($thisOne) {
    worker_env_retire_this();
} else {
    worker_env_retire_other();
}

echo 'retired';
