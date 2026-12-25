<?php

declare(strict_types=1);

// Every request asks a SOAP service that is not there and handles the SoapFault
// ext/soap turns its fatal error into. The request answers 200 with the count
// of requests its worker has served, so the client can tell whether the worker
// was replaced. Under /timeout, the SOAP call outlasts max_execution_time
// instead, and the application answers 502 for it.
//
// /park waits inside a SOAP call without holding the worker, and /fatal fails
// with a fatal error outside any, to be sent while /park waits. Each of the
// /timeout-* routes catches the SoapFault of a timeout first: /timeout-fatal
// then fails with a fatal error, /timeout-shutdown-fatal with one in a shutdown
// function, and /timeout-twice runs out of time again outside the call.
// /shutdown-timeout catches the SoapFault of a timeout in a shutdown function,
// says whether it did, and ends normally. The fatal errors are a class declared twice, through
// eval() of a fixed string.

require __DIR__ . '/slow_client.php';

oxphp_worker(static function (): void {
    $uri = $_SERVER['REQUEST_URI'];
    if (str_starts_with($uri, '/timeout-fatal')) {
        soap_timeout_caught();
        eval('class SoapFaultTimeoutThenFatal {}');
        eval('class SoapFaultTimeoutThenFatal {}');
        return;
    }
    if (str_starts_with($uri, '/timeout-shutdown-fatal')) {
        soap_timeout_caught();
        register_shutdown_function(static function (): void {
            eval('class SoapFaultTimeoutThenShutdownFatal {}');
            eval('class SoapFaultTimeoutThenShutdownFatal {}');
        });
        return;
    }
    if (str_starts_with($uri, '/timeout-twice')) {
        soap_timeout_caught();
        set_time_limit(1);
        while (true) {
        }
    }
    if (str_starts_with($uri, '/shutdown-timeout')) {
        register_shutdown_function(static function (): void {
            echo soap_timeout_caught() ? "caught\n" : "missed\n";
        });
        echo "shutdown-timeout\n";
        return;
    }
    if (str_starts_with($uri, '/timeout')) {
        echo soap_timeout_answer();
        return;
    }
    if (str_starts_with($uri, '/park')) {
        try {
            (new ParkingSoapClient(null, ['location' => 'http://127.0.0.1:1/', 'uri' => 'urn:oxphp-test']))->ping();
            echo "no-fault\n";
        } catch (SoapFault $e) {
            echo "parked-fault\n";
        }
        return;
    }
    if (str_starts_with($uri, '/fatal')) {
        eval('class SoapFaultNeighbourFatal {}');
        eval('class SoapFaultNeighbourFatal {}');
        return;
    }
    try {
        new SoapClient('http://127.0.0.1:1/nope?wsdl', ['connection_timeout' => 1]);
        echo "no-fault\n";
    } catch (SoapFault $e) {
        echo 'fault ', OxPHP\Server\Worker::current()->requestCount(), "\n";
    }
});
