<?php

declare(strict_types=1);

// For fibers/test_session_a_dropped_exception_opens_is_closed. Declared conditionally
// for the reason fixture_closure_fatal.php gives.

if (!class_exists('OxphpExceptionOpeningASession', false)) {
    final class OxphpSessionLeftOpenHandler implements SessionHandlerInterface, SessionIdInterface, SessionUpdateTimestampHandlerInterface
    {
        /** @var list<string> */
        public static array $calls = [];

        public function open(string $path, string $name): bool
        {
            self::$calls[] = 'open';

            return true;
        }

        public function close(): bool
        {
            self::$calls[] = 'close';

            return true;
        }

        public function read(string $id): string
        {
            return '';
        }

        public function write(string $id, string $data): bool
        {
            self::$calls[] = 'write';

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

    /**
     * One whose own destructor opens a session and leaves it open. The first keeps an
     * object in its session that throws another of these as the session goes.
     */
    final class OxphpExceptionOpeningASession extends RuntimeException
    {
        public function __construct(private readonly bool $first = true)
        {
            parent::__construct('opens a session as it is dropped');
        }

        public function __destruct()
        {
            session_set_save_handler(new OxphpSessionLeftOpenHandler(), false);
            if (!session_start()) {
                OxphpSessionLeftOpenHandler::$calls[] = 'refused: ' . (error_get_last()['message'] ?? '');
            }
            $_SESSION['left'] = $this->first ? new OxphpThrowsAsItsSessionGoes() : 'open';
        }
    }

    final class OxphpThrowsAsItsSessionGoes
    {
        public function __destruct()
        {
            throw new OxphpExceptionOpeningASession(false);
        }
    }
}
