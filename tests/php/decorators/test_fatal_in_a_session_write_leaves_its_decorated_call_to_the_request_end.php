<?php

declare(strict_types=1);

// A session save handler writes the session in the session module's own
// request shutdown, after the server's. A decorated write() that fatals there is
// ended with the request all the same, and a Rust decorator is told it failed.
// That happens after this request has answered: a later line of the suite,
// decorators/test_calls_a_fatal_left_end_with_the_request, reads what the
// decorator was told, so this request leaves the list of outcomes alone.

ini_set('display_errors', '0');

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('fatal_in_a_session_write_leaves_its_decorated_call_to_the_request_end', 'decorators');

final class FatalSessionWriteHandler implements \SessionHandlerInterface
{
    public function open(string $path, string $name): bool
    {
        return true;
    }

    public function close(): bool
    {
        return true;
    }

    public function read(string $id): string|false
    {
        return '';
    }

    // Declaring the same class twice is E_COMPILE_ERROR: a fatal no handler
    // intercepts.
    #[\OxPHP\Test\Mark('fataled-in-session-write')]
    public function write(string $id, string $data): bool
    {
        require __DIR__ . '/../breaker/breaker_redeclare.php';
        require __DIR__ . '/../breaker/breaker_redeclare.php';
        return true;
    }

    public function destroy(string $id): bool
    {
        return true;
    }

    public function gc(int $max_lifetime): int|false
    {
        return 0;
    }

    // PHP 8.6 warns once for each of these a handler class lacks, and TestCase
    // turns a warning into an error.
    public function create_sid(): string
    {
        return bin2hex(random_bytes(16));
    }

    public function validateId(string $id): bool
    {
        return true;
    }
}

// Without a shutdown function of its own, so that the session is written in the
// session module's request shutdown rather than among the shutdown functions.
session_set_save_handler(new FatalSessionWriteHandler(), false);
session_start();
$_SESSION['written'] = true;

$t->assertSame('the session is active', session_status(), PHP_SESSION_ACTIVE);

// After the fatal the session module calls the handler again and warns that the
// call is recursive; TestCase's handlers would turn that into a second answer.
restore_error_handler();
restore_exception_handler();
$t->done();
