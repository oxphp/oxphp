<?php

declare(strict_types=1);

// The same SoapFault, handled by a script that runs once per request.

try {
    new SoapClient('http://127.0.0.1:1/nope?wsdl', ['connection_timeout' => 1]);
    echo "no-fault\n";
} catch (SoapFault $e) {
    echo "fault\n";
}
