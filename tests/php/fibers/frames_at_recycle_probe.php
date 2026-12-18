<?php

declare(strict_types=1);

// Declared conditionally for the reason fixture_closure_fatal.php gives.

if (!class_exists('OxphpFramesAtRecycle', false)) {
    final class OxphpFramesAtRecycle
    {
        /** Where the parked request reports: its worker is gone by the time it is read. */
        public const MARKER = '/tmp/oxphp-fibers-frames-at-recycle.json';

        public static bool $parked = false;

        public static ?\WeakReference $held = null;

        /** @var resource|null The parked request's connection, kept open past the trigger. */
        public static $connection = null;
    }
}
