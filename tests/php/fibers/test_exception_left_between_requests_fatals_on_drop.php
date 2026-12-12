<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/../engine_fatal.php';

// An exception left standing between two requests, whose destructor ends in a
// fatal error, does not cost the worker.
//
// ?action=arm leaves one there. Its $_GET holds an object whose destructor, run
// as the request's own end lets go of $_GET, stores in $_POST an object that
// throws from its destructor. The worker lets go of that $_POST once the request
// has ended, on its own frame, where a throw is handed to nothing and stays
// standing. Before it starts the next request on its own, with nothing else in
// flight, the worker drops what stands, which runs the exception's destructor.
//
// ?action=check is that next request. It reads that the destructor ran and that
// the worker which ran it is the one serving it. The worker drops what stands
// with that request's response already current, so the fatal still answers it
// with a 500; the destructor turns display_errors off first, so that its
// message does not land ahead of this test's result in the body.

if (!class_exists('OxphpBetweenRequestsFatalingException', false)) {
    final class OxphpBetweenRequestsFatalingException extends \RuntimeException
    {
        public const MARKER = '/tmp/oxphp-fibers-exception-between-requests.txt';

        public function __destruct()
        {
            file_put_contents(self::MARKER, "dropped\n", FILE_APPEND);
            ini_set('display_errors', '0');
            engine_fatal('OxphpBetweenRequestsFatal');
        }
    }

    final class OxphpBetweenRequestsThrower
    {
        public function __destruct()
        {
            throw new OxphpBetweenRequestsFatalingException('left standing between two requests');
        }
    }

    final class OxphpBetweenRequestsPutsBack
    {
        public function __destruct()
        {
            $_POST['late'] = new OxphpBetweenRequestsThrower();
        }
    }
}

$marker = OxphpBetweenRequestsFatalingException::MARKER;
$t = new TestCase('exception_left_between_requests_fatals_on_drop', 'fibers');
$worker = OxPHP\Server\Worker::current();

if (($_GET['action'] ?? '') === 'arm') {
    // The periodic collection runs once the count is a multiple of its
    // interval, and drops what stands in a window of its own, which retires the
    // worker for the fatal. One request more moves this one's end off it. The
    // count includes this request.
    if ($worker->requestCount() % 100 === 0) {
        $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
        $t->assertTrue('the padding request was sent', $sock !== false);
        if ($sock !== false) {
            fwrite($sock, "GET /?action=is_worker HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
            // Hooked: parks this request so the worker serves the inner one.
            stream_get_contents($sock);
            fclose($sock);
        }
    }

    file_put_contents($marker, $worker->startTime() . "\n");
    $_GET['holder'] = new OxphpBetweenRequestsPutsBack();
    $t->assertTrue('armed', true);
    $t->done();
}

$lines = file_exists($marker) ? file($marker, FILE_IGNORE_NEW_LINES) : [];
@unlink($marker);

$t->meta('marker', $lines);
$t->assertSame("the exception's destructor ran before this request", $lines[1] ?? null, 'dropped');
$t->assertSame('on the worker that served the request before', (string) $worker->startTime(), $lines[0] ?? null);

$t->done();
