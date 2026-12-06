<?php

declare(strict_types=1);

// Inner request for fibers/test_fatal_in_after_releases_the_set_aside_exception.
//
// A decorated function throws, and its decorator's after(), which runs with
// that exception set aside, fatals.

require_once __DIR__ . '/recovery_probe.php';
require_once __DIR__ . '/../engine_fatal.php';

if (!class_exists('OxphpSetAsideDecorator', false)) {
    #[\Attribute(\Attribute::TARGET_FUNCTION)]
    final class OxphpSetAsideDecorator implements \OxPHP\Decorator\AttributeInterface
    {
        public function before(\OxPHP\Decorator\Context $ctx): void
        {
        }

        public function after(\OxPHP\Decorator\Context $ctx): void
        {
            OxphpRecoveryProbe::$stage = 'after-fataling';
            engine_fatal('OxphpSetAsideAfterFatal');
        }
    }

    oxphp_register_decorator(OxphpSetAsideDecorator::class);
}

if (!function_exists('oxphp_set_aside_throws')) {
    #[OxphpSetAsideDecorator]
    function oxphp_set_aside_throws(): void
    {
        $e = new \RuntimeException('set aside while after() runs');
        OxphpRecoveryProbe::$setAside = \WeakReference::create($e);
        throw $e;
    }
}

OxphpRecoveryProbe::$stage = 'calling';
oxphp_set_aside_throws();
