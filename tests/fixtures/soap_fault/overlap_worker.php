<?php

declare(strict_types=1);

// SOAP calls of several requests on one worker, each waiting inside its call
// without holding the worker. Every answer names what the call made of the
// response, so a call that went on with another request's settings shows.
//
// /item?class=A&wait=1.0 asks a service described by a WSDL file and maps its
// Item to the class named. /server?class=A&wait=1.0 answers such a call with
// SoapServer, waiting inside the function it calls. /fatal fails with a fatal
// error outside any call, and /fatal-beside with one raised while a Fiber it started
// is suspended inside a call. /state answers whether errors are turned into SOAP
// faults for it, and /handler asks for that, waits, and answers the same. /tasks has one
// oxphp_async() task do that and another, run while it waits, only answer. /leave
// ends with a call suspended in a Fiber of its own, kept by the worker, and /drop
// lets go of it. /cancelled waits inside a call, or with no wait spins there, and logs
// that it went on if the call throws.
//
// /item and /server take &cached=1, to have the WSDL file described from the worker's
// memory, and /renew?times=1 has that description made anew so many times and answers by
// how many megabytes the process has grown, then takes the memory just freed for zeros.
// /release drops a SoapServer whose last use of an object waits as that is destroyed.
// /encode?wait=1.0 sends one object as two arguments, which are written as the
// object and a reference to it, and waits between the two, in the callback that
// writes the argument between them. /broken answers a call that breaks the
// encoding rules inside an object, with SoapServer. /ping answers "pong".

abstract class SoapOverlapItem
{
    public string $name = '';
}
final class SoapOverlapA extends SoapOverlapItem
{
}
final class SoapOverlapB extends SoapOverlapItem
{
}

final class OverlapSoapClient extends SoapClient
{
    public float $wait = 0.0;
    public bool $suspend = false;
    public bool $spin = false;
    public string $sent = '';

    public function __doRequest($request, $location, $action, $version, $oneWay = false, ...$rest): ?string
    {
        $this->sent = $request;
        while ($this->spin) {
        }
        $this->suspend ? Fiber::suspend() : oxphp_sleep($this->wait);
        return '<?xml version="1.0"?><e:Envelope xmlns:e="http://schemas.xmlsoap.org/soap/envelope/"'
            . ' xmlns:n="urn:oxphp-items" xmlns:xsd="http://www.w3.org/2001/XMLSchema"'
            . ' xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance"'
            . ' e:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/"><e:Body><n:fetchResponse>'
            . '<return xsi:type="n:Item"><name xsi:type="xsd:string">x</name></return>'
            . '</n:fetchResponse></e:Body></e:Envelope>';
    }
}

final class SoapOverlapService
{
    public function __construct(private float $wait, private string $class)
    {
    }

    public function fetch($id): object
    {
        oxphp_sleep($this->wait);
        $item = new $this->class();
        $item->name = 'x';
        return $item;
    }
}

final class SoapOverlapSlowDrop
{
    public function __construct(private float $wait)
    {
    }

    public function __destruct()
    {
        oxphp_sleep($this->wait);
    }
}

$kept = [];

oxphp_worker(static function () use (&$kept): void {
    $path = strtok($_SERVER['REQUEST_URI'], '?');
    $wait = (float) ($_GET['wait'] ?? 0);
    $class = ($_GET['class'] ?? 'A') === 'B' ? SoapOverlapB::class : SoapOverlapA::class;
    $wsdl = __DIR__ . '/item.wsdl';
    $cache = isset($_GET['cached']) ? WSDL_CACHE_MEMORY : WSDL_CACHE_NONE;
    $options = ['classmap' => ['Item' => $class], 'cache_wsdl' => $cache];

    switch ($path) {
        case '/item':
            $client = new OverlapSoapClient($wsdl, $options);
            $client->wait = $wait;
            echo get_debug_type($client->fetch(1));
            return;
        case '/server':
            $server = new SoapServer($wsdl, $options);
            $server->setObject(new SoapOverlapService($wait, $class));
            $server->handle('<?xml version="1.0"?><e:Envelope xmlns:e="http://schemas.xmlsoap.org/soap/envelope/"'
                . ' xmlns:n="urn:oxphp-items"><e:Body><n:fetch><id>1</id></n:fetch></e:Body></e:Envelope>');
            return;
        case '/encode':
            $client = new OverlapSoapClient(null, [
                'location' => 'http://127.0.0.1:1/',
                'uri' => 'urn:oxphp-items',
                'typemap' => [[
                    'type_ns' => 'urn:oxphp-items',
                    'type_name' => 'Item',
                    'to_xml' => static function (object $item) use ($wait): string {
                        oxphp_sleep($wait);
                        return "<Item><name>{$item->name}</name></Item>";
                    },
                ]],
            ]);
            $item = new $class();
            $item->name = 'x';
            $shared = (object) ['value' => 1];
            $client->fetch($shared, new SoapVar($item, SOAP_ENC_OBJECT, 'Item', 'urn:oxphp-items'), $shared);
            echo substr_count($client->sent, 'href="#ref1"'), ' of 1 reference, ',
                substr_count($client->sent, '<value '), ' of 1 value';
            return;
        case '/broken':
            $server = new SoapServer($wsdl, $options);
            $server->setObject(new SoapOverlapService($wait, $class));
            $server->handle('<?xml version="1.0"?><e:Envelope xmlns:e="http://schemas.xmlsoap.org/soap/envelope/"'
                . ' xmlns:n="urn:oxphp-items" xmlns:xsd="http://www.w3.org/2001/XMLSchema"'
                . ' xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance"><e:Body><n:fetch><id xsi:type="n:Item">'
                . '<name xsi:type="xsd:int">none</name></id></n:fetch></e:Body></e:Envelope>');
            return;
        case '/fatal-beside':
            $client = new OverlapSoapClient($wsdl, $options);
            $client->suspend = true;
            $fiber = new Fiber(static fn () => $client->fetch(1));
            $fiber->start();
            // Fails as /fatal does.
        case '/fatal':
            eval('class SoapOverlapFatal {}');
            eval('class SoapOverlapFatal {}');
            return;
        case '/state':
            $on = use_soap_error_handler(false);
            use_soap_error_handler($on);
            echo $on ? 'on' : 'off';
            return;
        case '/handler':
            use_soap_error_handler(true);
            oxphp_sleep($wait);
            $on = use_soap_error_handler(false);
            use_soap_error_handler($on);
            echo $on ? 'on' : 'off';
            return;
        case '/tasks':
            $holds = oxphp_async(static function (): string {
                use_soap_error_handler(true);
                oxphp_sleep(0.3);
                return use_soap_error_handler(false) ? 'on' : 'off';
            });
            $reads = oxphp_async(static fn (): string => use_soap_error_handler(false) ? 'on' : 'off');
            echo oxphp_async_await($holds), ' ', oxphp_async_await($reads);
            return;
        case '/cancelled':
            $client = new OverlapSoapClient($wsdl, $options);
            $client->wait = $wait;
            $client->spin = $wait === 0.0;
            try {
                $client->fetch(1);
            } catch (SoapFault $e) {
                error_log("a request went on after {$e->getMessage()}");
            }
            return;
        case '/renew':
            $resident = static fn (): int => (int) explode(' ', file_get_contents('/proc/self/statm'))[1] * 4096;
            // Every entry is too old then, one of this second included.
            ini_set('soap.wsdl_cache_ttl', '-1');
            $before = $resident();
            for ($i = 0; $i < (int) $_GET['times']; $i++) {
                new SoapClient($wsdl, ['cache_wsdl' => WSDL_CACHE_MEMORY]);
            }
            echo intdiv(max(0, $resident() - $before), 1 << 20);
            // As long as the description is, in the pattern cache's copies of new patterns.
            static $patterns = 0;
            for ($i = 0; $i < 200; $i++) {
                preg_match('/' . str_pad((string) $patterns++, 98, "\0") . '/', '');
            }
            return;
        case '/release':
            $server = new SoapServer($wsdl, $options);
            $server->setClass(SoapOverlapService::class, new SoapOverlapSlowDrop($wait));
            unset($server);
            echo 'released';
            return;
        case '/leave':
            $client = new OverlapSoapClient($wsdl, $options);
            $client->suspend = true;
            $fiber = new Fiber(static fn () => $client->fetch(1));
            $fiber->start();
            $kept[] = $fiber;
            echo 'left';
            return;
        case '/drop':
            $kept = [];
            echo 'dropped';
            return;
    }
    echo 'pong';
});
