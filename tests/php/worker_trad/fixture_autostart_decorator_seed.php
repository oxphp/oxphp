<?php

declare(strict_types=1);

// Prepares the next request on this thread for
// test_decorator_instance_during_request_startup, in the tradautostart profile:
// registers the preloaded decorator, has this request create its instance, and
// leaves an object in the session whose wake-up makes a decorated call.

oxphp_register_decorator(WorkerTradDecoratorProbe::class);
(new WorkerTradDecoratedWake())->touch(1);

$id = session_id();
$_SESSION['decorated'] = new WorkerTradDecoratedWake();
session_write_close();

header('Content-Type: application/json');
echo json_encode([
    'worker' => oxphp_worker_id(),
    'sid' => $id,
    'constructed' => WorkerTradDecoratorProbe::$constructed,
]);
