<?php

declare(strict_types=1);

// Inner request for fibers/test_the_file_of_a_failed_compile_is_closed_in_one_go.
//
// Includes a file that fails to compile through a stream wrapper of its own, so that closing
// the file runs PHP. ?close=wait: the wrapper asks this server for another page there.
// ?close=fatal: it ends in a fatal of its own. ?close=suspend: it suspends the Fiber the
// file is included in.

if (!class_exists('OxphpClosing', false)) {
    final class OxphpClosing
    {
        public static ?\WeakReference $held = null;
        public static string $closed = 'no';
        public $context;
        private int $at = 0;
        private const CODE = '<?php abstract class OxphpClosingFailed { abstract function f() {} }';

        public function stream_open(): bool
        {
            return true;
        }

        public function stream_read(int $count): string
        {
            $read = substr(self::CODE, $this->at, $count);
            $this->at += strlen($read);
            return $read;
        }

        public function stream_eof(): bool
        {
            return $this->at >= strlen(self::CODE);
        }

        public function stream_stat(): array
        {
            return [];
        }

        public function stream_set_option(): bool
        {
            return false;
        }

        public function stream_close(): void
        {
            self::$closed = 'yes';
            if ($_GET['close'] === 'fatal') {
                oxphp_closing_fatal();
                oxphp_closing_fatal();
            }
            if ($_GET['close'] === 'suspend') {
                try {
                    \Fiber::suspend();
                    self::$closed = 'after it was resumed';
                } catch (\FiberError) {
                    self::$closed = 'in one go';
                }
                return;
            }
            $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 1.0);
            stream_set_timeout($sock, 1);
            fwrite($sock, "GET /tests/fibers/fixture_fatal.php HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
            self::$closed = str_contains((string) fread($sock, 8192), '200 OK') ? 'after another request' : 'in one go';
        }

        public static function load(): void
        {
            $held = new \stdClass();
            self::$held = \WeakReference::create($held);
            include 'oxphpcompileclosing://file';
        }
    }

    function oxphp_closing_fatal(): void
    {
        class OxphpClosingFatal
        {
        }
    }
}

OxphpClosing::$closed = 'no';
if (!in_array('oxphpcompileclosing', stream_get_wrappers(), true)) {
    stream_wrapper_register('oxphpcompileclosing', OxphpClosing::class);
}

// After the worker has dealt with the abandoned frames.
register_shutdown_function(static function (): void {
    echo 'CLOSED:', OxphpClosing::$closed, "\n";
    echo 'HELD:', OxphpClosing::$held?->get() === null ? 'gone' : 'standing', "\n";
});

if ($_GET['close'] === 'suspend') {
    (new \Fiber(static function (): void {
        error_reporting(E_ALL); // PHP 8.6 starts a Fiber at none where php.ini sets no level
        OxphpClosing::load();
    }))->start();
} else {
    OxphpClosing::load();
}
