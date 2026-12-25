<?php

declare(strict_types=1);

// A SoapClient whose transport outlasts max_execution_time: the timeout's fatal
// is raised inside the call, where ext/soap turns it into a SoapFault. The
// parameters are left untyped, with a variadic tail, so that the override stays
// compatible with every supported release's signature.
final class SlowSoapClient extends SoapClient
{
    public function __doRequest($request, $location, $action, $version, $oneWay = false, ...$rest): ?string
    {
        while (true) {
        }
    }
}

// The application's own answer to a SOAP service that timed out: 502.
function soap_timeout_answer(): string
{
    set_time_limit(1);
    try {
        (new SlowSoapClient(null, ['location' => 'http://127.0.0.1:1/', 'uri' => 'urn:oxphp-test']))->ping();
        return "no-fault\n";
    } catch (SoapFault $e) {
        http_response_code(502);
        return "timeout-fault\n";
    }
}
