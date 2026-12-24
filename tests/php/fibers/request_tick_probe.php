<?php

declare(strict_types=1);

// Shared by the tests of which declare(ticks) functions a worker request calls.
// Each function a test registers counts its calls under a name, in a class the
// worker keeps from one request to the next. called() runs them through
// oxphp_tick_probe_run(), whose file is compiled with ticks.
//
// Declared conditionally for the reason fixture_closure_fatal.php gives.

require_once __DIR__ . '/tick_probe_run.inc.php';

if (!class_exists('OxphpRequestTickProbe', false)) {
    final class OxphpRequestTickProbe
    {
        /** @var array<string, int> */
        public static array $calls = [];

        /** @var list<string> Every name register() was called with, on this worker. */
        public static array $registered = [];

        /** A tick function counting its calls under $who, holding $holds while it lives. */
        public static function make(string $who, ?object $holds = null): \Closure
        {
            self::$registered[] = $who;

            return static function () use ($who, $holds): void {
                OxphpRequestTickProbe::$calls[$who] = (OxphpRequestTickProbe::$calls[$who] ?? 0) + 1;
            };
        }

        public static function register(string $who, ?object $holds = null): void
        {
            register_tick_function(self::make($who, $holds));
        }

        /**
         * Which tick functions a few statements under declare(ticks=1) call, by
         * name; the one tests/fixtures/worker/boot_registrations.php registers
         * at boot counts as "boot".
         *
         * @return list<string>
         */
        public static function called(): array
        {
            $before = self::$calls;
            $bootBefore = $GLOBALS['oxphp_boot_ticks'] ?? 0;
            oxphp_tick_probe_run();
            $called = [];
            foreach (self::$calls as $who => $n) {
                if ($n > ($before[$who] ?? 0)) {
                    $called[] = (string) $who;
                }
            }
            if (($GLOBALS['oxphp_boot_ticks'] ?? 0) > $bootBefore) {
                $called[] = 'boot';
            }
            sort($called);

            return $called;
        }
    }
}
