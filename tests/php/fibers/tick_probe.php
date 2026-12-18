<?php

declare(strict_types=1);

// A declare(ticks) function that counts its calls and, once armed, fatals in the
// next. Pulled in with require_once, so in worker mode it outlives a single
// request and all that read it read the same one. Arm it before registering it: that
// call is a statement PHP runs a tick after, and an assignment is not one on PHP 8.6.
//
// Declared conditionally for the reason fixture_closure_fatal.php gives.

require_once __DIR__ . '/destruct_probe.php';

if (!class_exists('OxphpTickProbe', false)) {
    final class OxphpTickProbe
    {
        public static bool $armed = false;

        public static int $calls = 0;

        /** @var resource|null the connection of a request an inner one sent */
        public static $next = null;

        public static function tick(): void
        {
            self::$calls++;
            if (self::$armed) {
                self::$armed = false;
                oxphp_destruct_probe_fatal();
            }
        }
    }
}
