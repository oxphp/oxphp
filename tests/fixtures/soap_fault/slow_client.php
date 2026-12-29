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

// A SoapClient whose transport waits without holding the worker, so another
// request runs on it while this one is inside the call. It answers nothing,
// which is no fault: one the caller gets is somebody else's.
final class ParkingSoapClient extends SoapClient
{
    public function __doRequest($request, $location, $action, $version, $oneWay = false, ...$rest): ?string
    {
        oxphp_sleep(1.5);
        return '';
    }
}

// Runs a SOAP call that outlasts max_execution_time, and catches the SoapFault
// ext/soap turns the timeout into. Returns whether it did. The call goes
// through __call(), or through __soapCall() with $soapCall.
function soap_timeout_caught(bool $soapCall = false): bool
{
    set_time_limit(1);
    try {
        $client = new SlowSoapClient(null, ['location' => 'http://127.0.0.1:1/', 'uri' => 'urn:oxphp-test']);
        $soapCall ? $client->__soapCall('ping', []) : $client->ping();
        return false;
    } catch (SoapFault $e) {
        return true;
    }
}

// The application's own answer to a SOAP service that timed out: 502.
function soap_timeout_answer(bool $soapCall = false): string
{
    if (!soap_timeout_caught($soapCall)) {
        return "no-fault\n";
    }
    http_response_code(502);
    return "timeout-fault\n";
}
