<?php

declare(strict_types=1);

// Shared state for fibers/test_error_handler_outlives_a_fatal_inside_it and the
// requests it sends. Pulled in with require_once, so in worker mode it outlives
// a single request and all of them read and write the same one.
//
// Declared conditionally for the reason fixture_closure_fatal.php gives.

require_once __DIR__ . '/destruct_probe.php';

if (!class_exists('OxphpErrorHandlerFatalProbe', false)) {
    final class OxphpErrorHandlerFatalProbe
    {
        /** @var list<string> "<handler>:<message>" for every call of a handler made here. */
        public static array $heard = [];

        /** A Fiber one request left suspended for another to resume. */
        public static ?\Fiber $fiber = null;

        /**
         * A handler that fatals on the message "fatal-$run", and is otherwise
         * heard. On "nested-$run" and "set-$run" it installs another under the
         * name "inner" first: the former raises the error that one fatals on,
         * the latter fatals itself. "nestedfiber-$run" is "nested-$run" with the
         * second error raised in a Fiber. On "none-$run" it sets none, and fatals.
         * On "pair-$run" it has one named "temporary" hear an error and takes that
         * one off again, and then fatals. On "suspend-$run" it suspends the Fiber
         * it was called in.
         * On "park-$run" it returns, and the destructor of a variable of its own,
         * which PHP runs before it puts the handler back, parks until the test lets
         * it go on and then raises "inside-$run". On "refused-$run" it leaves the
         * error to PHP. The notice that PHP raises for trigger_error() with
         * E_USER_ERROR goes unheard.
         */
        public static function handler(string $name, string $run): \Closure
        {
            return static function (int $severity, string $message) use ($name, $run): bool {
                if ($severity === E_DEPRECATED) {
                    return true;
                }
                self::$heard[] = "$name:$message";
                if ($message === "refused-$run") {
                    return false;
                }
                if ($message === "nested-$run") {
                    set_error_handler(self::handler('inner', $run));
                    trigger_error("fatal-$run", E_USER_WARNING);
                }
                if ($message === "nestedfiber-$run") {
                    set_error_handler(self::handler('inner', $run));
                    (new \Fiber(static fn () => trigger_error("fatal-$run", E_USER_WARNING)))->start();
                }
                if ($message === "set-$run") {
                    set_error_handler(self::handler('inner', $run));
                    oxphp_destruct_probe_fatal();
                }
                if ($message === "pair-$run") {
                    set_error_handler(self::handler('temporary', $run));
                    trigger_error("temporary-$run", E_USER_WARNING);
                    restore_error_handler();
                    oxphp_destruct_probe_fatal();
                }
                if ($message === "suspend-$run") {
                    \Fiber::suspend();
                }
                if ($message === "park-$run") {
                    $leaving = new class (static function () use ($run): void {
                        OxphpDestructProbe::mark('handler_parked');
                        for ($i = 0; $i < 300 && !OxphpDestructProbe::destructed('go_on_1'); $i++) {
                            usleep(10_000);
                        }
                        trigger_error("inside-$run", E_USER_WARNING);
                    }) {
                        public function __construct(private readonly \Closure $then)
                        {
                        }

                        public function __destruct()
                        {
                            ($this->then)();
                        }
                    };
                }
                if ($message === "none-$run") {
                    set_error_handler(null);
                    oxphp_destruct_probe_fatal();
                }
                if ($message === "fatal-$run") {
                    oxphp_destruct_probe_fatal();
                }

                return true;
            };
        }

        /**
         * The same handler under the name "magic", called through __call().
         *
         * @return array{object, string}
         */
        public static function magicHandler(string $run): array
        {
            $handler = self::handler('magic', $run);

            return [new class ($handler) {
                public function __construct(private readonly \Closure $handler)
                {
                }

                public function __call(string $name, array $arguments): mixed
                {
                    return ($this->handler)(...$arguments);
                }
            }, 'hear'];
        }

        /** How many OxphpErrorHandlerRenewed there are, and the most there were at once. */
        public static int $alive = 0;

        public static int $mostAlive = 0;

        /** The handler that stands on the worker, left standing. */
        public static function standing(): mixed
        {
            $standing = set_error_handler(null);
            restore_error_handler();

            return $standing;
        }
    }

    /**
     * A handler as an array that names a static method. No frame of a call of it
     * holds the array, so what its references count is the calls.
     */
    final class OxphpErrorHandlerCounted
    {
        public static ?\Closure $handler = null;

        public static function handle(int $severity, string $message): bool
        {
            return (self::$handler)($severity, $message);
        }

        public static function handleAny(mixed ...$arguments): bool
        {
            return (self::$handler)(...$arguments);
        }

        /** @return array{class-string, string} not a literal, which has no count */
        public static function callable(string $method = 'handle'): array
        {
            return [self::class, strtolower($method)];
        }

        public static function references(array $callable): int
        {
            ob_start();
            debug_zval_dump($callable);
            preg_match('/refcount\((\d+)\)/', (string) ob_get_clean(), $m);

            return (int) ($m[1] ?? -1);
        }
    }

    /**
     * The handler of one number in a row of them: on the message "renew-$run" it
     * sets the next inside its call, and the last one fatals instead. Each is
     * heard under its number.
     */
    final class OxphpErrorHandlerRenewed
    {
        public function __construct(
            private readonly int $number,
            private readonly int $last,
            private readonly string $run,
            private readonly bool $closure,
        ) {
            OxphpErrorHandlerFatalProbe::$mostAlive = max(
                OxphpErrorHandlerFatalProbe::$mostAlive,
                ++OxphpErrorHandlerFatalProbe::$alive
            );
        }

        public function __destruct()
        {
            OxphpErrorHandlerFatalProbe::$alive--;
        }

        public function set(): void
        {
            set_error_handler($this->closure ? $this->hear(...) : [$this, 'hear']);
        }

        public function hear(int $severity, string $message): bool
        {
            OxphpErrorHandlerFatalProbe::$heard[] = "{$this->number}:$message";
            if ($message === "renew-{$this->run}") {
                if ($this->number === $this->last) {
                    oxphp_destruct_probe_fatal();
                }
                (new self($this->number + 1, $this->last, $this->run, $this->closure))->set();
            }

            return true;
        }
    }
}
