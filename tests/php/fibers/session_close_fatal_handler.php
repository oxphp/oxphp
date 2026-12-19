<?php

declare(strict_types=1);

// A session save handler whose close() marks "close_called" and fatals, or, given
// a run, raises the error that a handler made by
// OxphpErrorHandlerFatalProbe::handler() for that run fatals on.
//
// Declared conditionally for the reason fixture_closure_fatal.php gives.

require_once __DIR__ . '/destruct_probe.php';

if (!class_exists('OxphpSessionCloseFatalHandler', false)) {
    final class OxphpSessionCloseFatalHandler implements SessionHandlerInterface
    {
        public function __construct(private readonly ?string $run = null)
        {
        }

        public function open(string $path, string $name): bool
        {
            return true;
        }

        public function close(): bool
        {
            OxphpDestructProbe::mark('close_called');
            if ($this->run !== null) {
                trigger_error("fatal-{$this->run}", E_USER_WARNING);
            } else {
                oxphp_destruct_probe_fatal();
            }

            return true;
        }

        public function read(string $id): string
        {
            return '';
        }

        public function write(string $id, string $data): bool
        {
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

        // PHP 8.6 warns once for each of these a handler class lacks.
        public function create_sid(): string
        {
            return bin2hex(random_bytes(16));
        }

        public function validateId(string $id): bool
        {
            return true;
        }

        public function updateTimestamp(string $id, string $data): bool
        {
            return true;
        }
    }
}
