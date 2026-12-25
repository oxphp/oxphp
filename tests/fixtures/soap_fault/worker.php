<?php

declare(strict_types=1);

// Every request asks a SOAP service that is not there and handles the SoapFault
// ext/soap turns its fatal error into. The request answers 200 with the count
// of requests its worker has served, so the client can tell whether the worker
// was replaced. Under /timeout, the SOAP call outlasts max_execution_time
// instead, and the application answers 502 for it.

require __DIR__ . '/slow_client.php';

oxphp_worker(static function (): void {
    if (str_starts_with($_SERVER['REQUEST_URI'], '/timeout')) {
        echo soap_timeout_answer();
        return;
    }
    try {
        new SoapClient('http://127.0.0.1:1/nope?wsdl', ['connection_timeout' => 1]);
        echo "no-fault\n";
    } catch (SoapFault $e) {
        echo 'fault ', OxPHP\Server\Worker::current()->requestCount(), "\n";
    }
});
