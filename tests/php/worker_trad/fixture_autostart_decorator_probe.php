<?php

declare(strict_types=1);

// Reports how many decorator instances this request created: one when the
// session's object woke up, while the request started, and none more for the
// same decorated method called from the script.

$woken = ($_SESSION['decorated'] ?? null) instanceof WorkerTradDecoratedWake;
$log = WorkerTradDecoratorProbe::$log;
(new WorkerTradDecoratedWake())->touch(2);

header('Content-Type: application/json');
echo json_encode([
    'worker' => oxphp_worker_id(),
    'woken' => $woken,
    'log_at_wake' => $log,
    'log' => WorkerTradDecoratorProbe::$log,
    'constructed' => WorkerTradDecoratorProbe::$constructed,
]);
