<?php

declare(strict_types=1);

// A stream wrapper registered as a local one, whose next open does what $do says:
// fatals in stream_open() ('fatal') or in the wrapper's constructor ('construct'),
// or parks its request ('park'), with another open made first ('nest'), or calls
// opens() in a Fiber of its own ('fiber'), or in one that is suspended first and goes on
// after the open ('fiber_after'), or resumes $fiber, started ahead of it, for that and
// leaves it suspended ('fiber_before'). Any other opens an empty stream.
// Declared conditionally for the reason fixture_closure_fatal.php gives.

require_once __DIR__ . '/../engine_fatal.php';

if (!class_exists('OxphpStreamOpenWrapper', false)) {
    final class OxphpStreamOpenWrapper
    {
        public const PATH = 'oxphpopening://stream';

        public static string $do = '';

        public static bool $parked = false;

        /** The path the last open was for: what an open of the same stream from inside it names. */
        public static string $opening = self::PATH;

        /** What opens() gave inside the open, once the request went on. */
        public static string $inside = '';

        public static ?\Fiber $fiber = null;

        /** @var resource|null */
        public $context;

        public function __construct()
        {
            if (self::$do === 'construct') {
                self::$do = '';
                engine_fatal('OxphpStreamOpenFatal');
            }
        }

        public function stream_open(string $path, string $mode, int $options, ?string &$opened): bool
        {
            $do = self::$do;
            self::$do = '';
            self::$opening = $path;
            if ($do === 'fatal') {
                engine_fatal('OxphpStreamOpenFatal');
            }
            if ($do === 'nest') {
                fopen(self::PATH . '/other', 'r');
            }
            if ($do === 'park' || $do === 'nest') {
                self::$parked = true;
                // Hooked: parks this request.
                sleep(2);
                self::$parked = false;
                self::$inside = self::opens();
            }
            if ($do === 'fiber') {
                (new \Fiber(static function (): void {
                    self::$inside = self::opens();
                }))->start();
            }
            if ($do === 'fiber_after') {
                self::$fiber = self::suspended();
            }
            if ($do === 'fiber_before') {
                self::$fiber->resume();
            }
            return true;
        }

        /** A Fiber that calls opens() each time it is resumed. */
        public static function suspended(): \Fiber
        {
            $fiber = new \Fiber(static function (): void {
                while (true) {
                    \Fiber::suspend();
                    self::$inside .= self::opens() . "\n";
                }
            });
            $fiber->start();
            return $fiber;
        }

        public function stream_read(int $count): string
        {
            return '';
        }

        public function stream_eof(): bool
        {
            return true;
        }

        /** @return array<string, int> */
        public function stream_stat(): array
        {
            return [];
        }

        public function stream_set_option(int $option, int $arg1, int $arg2): bool
        {
            return false;
        }

        public function stream_close(): void
        {
        }

        /** How an open of this wrapper's stream ends, and one of a remote stream. */
        public static function opens(): string
        {
            $ends = [];
            foreach (['same' => self::$opening, 'remote' => 'data:,x'] as $which => $path) {
                try {
                    $opened = is_resource(@fopen($path, 'r'));
                } catch (\Throwable) {
                    $opened = false;
                }
                $ends[] = $which . ($opened ? ' opened' : ' refused');
            }
            return implode(', ', $ends);
        }
    }

    stream_wrapper_register('oxphpopening', OxphpStreamOpenWrapper::class);
}
