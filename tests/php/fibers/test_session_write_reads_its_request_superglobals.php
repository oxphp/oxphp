<?php

declare(strict_types=1);

// A request's session is written as the request ends, by the save handler the
// application installed — and that write is still the request's: a handler that
// records the client's address or the URI it was asked for, as audit trails do,
// reads them from $_SERVER. The worker lets go of the request's superglobals only
// after the write.
//
//   ?step=write&ox_sess_pin=1  opens a session under a handler that records what
//                              its write() reads
//   ?step=check                reads the record back

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('session_write_reads_its_request_superglobals', 'fibers');
$record = sys_get_temp_dir() . '/oxphp-session-write-superglobals.json';

if (($_GET['step'] ?? '') === 'write') {
    if (is_file($record)) {
        unlink($record);
    }
    session_set_save_handler(new class ($record) implements SessionHandlerInterface {
        public function __construct(private string $record)
        {
        }

        public function open(string $path, string $name): bool
        {
            return true;
        }

        public function close(): bool
        {
            return true;
        }

        public function read(string $id): string
        {
            return '';
        }

        public function write(string $id, string $data): bool
        {
            file_put_contents($this->record, json_encode([
                'uri' => $_SERVER['REQUEST_URI'] ?? null,
                'get' => $_GET['ox_sess_pin'] ?? null,
            ]));

            return true;
        }

        public function destroy(string $id): bool
        {
            return true;
        }

        public function gc(int $max_lifetime): int
        {
            return 0;
        }

        // PHP 8.6 deprecates a handler object without either of these, and a
        // deprecation here ends the request before its session has started.
        public function create_sid(): string
        {
            return bin2hex(random_bytes(16));
        }

        public function validateId(string $id): bool
        {
            return true;
        }
    }, false);
    session_start();
    $_SESSION['n'] = 1;
    $t->assertSame('the session is open', session_status(), PHP_SESSION_ACTIVE);
    $t->done();
}

$seen = is_file($record) ? json_decode((string) file_get_contents($record), true) : null;
if (is_file($record)) {
    unlink($record);
}
$t->assertTrue('the write ran', is_array($seen));
$t->assertContains('it read the URI of its request', (string) ($seen['uri'] ?? ''), 'step=write');
$t->assertSame('and its $_GET', $seen['get'] ?? null, '1');

$t->done();
