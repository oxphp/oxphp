<?php

declare(strict_types=1);

// Objects that leave a file behind when their destructor runs, for the tests
// that a fatal in one request does not take the destructors of what another
// request, task or the worker itself holds. A file rather than a static: a
// static set by a destructor that never ran reads the same as one that was
// never reset, and the trigger and its probe can run on different workers.
//
// Declared conditionally for the reason fixture_closure_fatal.php gives.

if (!class_exists('OxphpDestructProbe', false)) {
    final class OxphpDestructProbe
    {
        private const MARK = '/tmp/oxphp-destruct-probe-';

        /** Held by the worker rather than by any request. */
        public static ?self $kept = null;

        /** @var array{resource, string}|null an open connection, and the path to ask for on it */
        private static ?array $next = null;

        /** @var array{resource, resource}|null where the request sent that way says that it is over */
        private static ?array $over = null;

        /** Set to the object itself, which only the cycle collector then frees. */
        public ?self $cycle = null;

        public function __construct(private readonly string $name)
        {
        }

        public function __destruct()
        {
            self::mark($this->name);
        }

        /** Leaves the file for $name, which destructed() then reads. */
        public static function mark(string $name): void
        {
            file_put_contents(self::MARK . $name, '1');
        }

        /**
         * Prepares a request for $path that another request sends, at the moment
         * the test is about, with sendNext(). The test then waits in waitNext()
         * without being resumed until that one has called nextIsOver() as its last
         * act: not on the connection, which one fiber uses at a time.
         *
         * @return resource what waitNext() takes
         */
        public static function prepareNext(string $path)
        {
            $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
            stream_set_timeout($sock, 10);
            self::$over = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
            stream_set_timeout(self::$over[0], 10);
            self::$next = [$sock, $path];

            return $sock;
        }

        public static function sendNext(): void
        {
            if (self::$next !== null) {
                [$sock, $path] = self::$next;
                self::$next = null;
                fwrite($sock, "GET $path HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
            }
        }

        public static function nextIsOver(): void
        {
            fwrite(self::$over[1], '1');
        }

        /**
         * @param resource $sock
         *
         * @return string what the request answered, or nothing if it never ran
         */
        public static function waitNext($sock): string
        {
            $said = fread(self::$over[0], 1) === '1' ? (string) stream_get_contents($sock) : '';
            self::$next = self::$over = null;

            return $said;
        }

        /** @param list<string> $names */
        public static function reset(array $names): void
        {
            foreach ($names as $name) {
                if (is_file(self::MARK . $name)) {
                    unlink(self::MARK . $name);
                }
            }
        }

        public static function destructed(string $name): bool
        {
            clearstatcache();

            return is_file(self::MARK . $name);
        }
    }
}

if (!class_exists('OxphpCompileFatalOnRelease', false)) {
    /**
     * Raises a fatal that PHP catches itself as the last reference to it goes, and
     * goes on: marks "compile-failed" and leaves the time in the file it was given.
     */
    final class OxphpCompileFatalOnRelease
    {
        public function __construct(private readonly string $file)
        {
        }

        public function __destruct()
        {
            $source = $this->file . '.php';
            file_put_contents($source, '<?php abstract class OxphpCompileFatal { abstract function f() {} }');
            if (@opcache_compile_file($source) === false) {
                OxphpDestructProbe::mark('compile-failed');
            }
            unlink($source);
            file_put_contents($this->file, (string) microtime(true));
        }
    }
}

if (!function_exists('oxphp_destruct_probe_fatal')) {
    // A fatal the engine bails out of: a class declared at run time fails with
    // E_COMPILE_ERROR once its name is taken. Called twice so that it fails on a
    // worker no earlier request has declared it on. Not a timeout and not a
    // memory error, which reach the engine's report through other paths.
    function oxphp_destruct_probe_fatal(): void
    {
        oxphp_destruct_probe_declare();
        oxphp_destruct_probe_declare();
    }

    function oxphp_destruct_probe_declare(): void
    {
        class OxphpDestructProbeFatal
        {
        }
    }
}
