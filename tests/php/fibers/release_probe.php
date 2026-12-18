<?php

declare(strict_types=1);

// What fixture_release_interrupted.php leaves for the test that sends it: the
// request's client has gone, so a response cannot carry it. Declared
// conditionally for the reason fixture_closure_fatal.php gives.

if (!class_exists('OxphpReleaseProbe', false)) {
    final class OxphpReleaseProbe
    {
        /** How a destructor leaves: 'throw', 'exit', 'fatal' or 'quiet-fatal'. */
        public static string $how = 'throw';

        /** @var list<string> The places whose destructor ran, in order. */
        public static array $left = [];

        /** @var array<string, \WeakReference> What each place held after it. */
        public static array $held = [];

        public static bool $ended = false;

        /** Held here, and by several places ahead of what leaves. */
        public static ?object $shared = null;

        public static ?\WeakReference $sharedIs = null;

        /** @var list<string> What each destructor found of the thread's state. */
        public static array $found = [];

        public static function reset(): void
        {
            self::$left = [];
            self::$held = [];
            self::$ended = false;
            self::$found = [];
            self::$shared = new stdClass();
            self::$sharedIs = \WeakReference::create(self::$shared);
        }

        public static function hold(string $where): object
        {
            $held = new stdClass();
            self::$held[$where] = \WeakReference::create($held);
            return $held;
        }

        /** @return list<string> */
        public static function stillHeld(): array
        {
            return array_keys(array_filter(self::$held, static fn (\WeakReference $r): bool => $r->get() !== null));
        }
    }
}
