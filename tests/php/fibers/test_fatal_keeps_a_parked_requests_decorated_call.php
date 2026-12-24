<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/recovery_probe.php';

// A request's fatal ends that request's decorated calls without their after(),
// and only that request's: this one is parked inside a decorated call of its own
// on the same thread meanwhile, and its after() still runs, once, with the
// call's own arguments.

if (!class_exists('OxphpParkedCallDecorator', false)) {
    #[\Attribute(\Attribute::TARGET_FUNCTION)]
    final class OxphpParkedCallDecorator implements \OxPHP\Decorator\AttributeInterface
    {
        public static array $log = [];

        public function before(\OxPHP\Decorator\Context $ctx): void
        {
            self::$log[] = ['before', ...$ctx->getParams()];
        }

        public function after(\OxPHP\Decorator\Context $ctx): void
        {
            self::$log[] = ['after', ...$ctx->getParams()];
        }
    }

    oxphp_register_decorator(OxphpParkedCallDecorator::class);
}

if (!function_exists('oxphp_parked_decorated_call')) {
    #[OxphpParkedCallDecorator]
    function oxphp_parked_decorated_call(string $arg): string
    {
        $sock = recovery_inner_send('/tests/fibers/fixture_recovery_skips_decorator_after.php?case=none');

        // Reading parks this request, which is what lets the inner one run.
        return $sock === false ? 'not connected' : recovery_inner_read($sock);
    }
}

$t = new TestCase('fatal_keeps_a_parked_requests_decorated_call', 'fibers');

OxphpRecoveryProbe::reset();
OxphpParkedCallDecorator::$log = [];
$resp = oxphp_parked_decorated_call('mine');
$t->assertContains('the inner request fataled', $resp, ' 500 ');
$t->assertSame('inside a decorated call', OxphpRecoveryProbe::$stage, 'calling');
$t->assertSame('this call has its before() and after()', OxphpParkedCallDecorator::$log,
    [['before', 'mine'], ['after', 'mine']]);

$t->done();
