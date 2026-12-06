<?php

declare(strict_types=1);

// Shared by test_decorated_calls_of_two_requests_interleave.php and
// fixture_inner_decorated_sleep.php. Guarded: in worker mode what one request
// declares outlives it.

if (!class_exists('HooksSleepProbe', false)) {
    #[\Attribute(\Attribute::TARGET_FUNCTION)]
    final class HooksSleepProbe implements \OxPHP\Decorator\AttributeInterface
    {
        public static array $log = [];

        public function before(\OxPHP\Decorator\Context $ctx): void
        {
            self::$log[] = "before:{$ctx->target}:" . $ctx->getParams()[0];
        }

        public function after(\OxPHP\Decorator\Context $ctx): void
        {
            self::$log[] = "after:{$ctx->target}:" . $ctx->getParams()[0];
        }
    }

    oxphp_register_decorator(HooksSleepProbe::class);

    #[HooksSleepProbe]
    function hooks_dec_sleeper(int $seconds): int
    {
        sleep($seconds); // hooked: suspends the request's fiber
        return $seconds;
    }
}
