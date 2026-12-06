<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

$exitInAfter = ($_GET['in'] ?? '') === 'after';
$t = new TestCase($exitInAfter ? 'exit_inside_after' : 'exit_inside_a_decorated_function', 'decorators');

// exit() inside a decorated function unwinds its frame with the engine's
// UnwindExit, which is not a Throwable: the decorator's end handler must not
// read it as one. The request ends as exit() ends any request — the shutdown
// function below runs and answers — and the call is not reported to after(),
// which the engine does not call while that object is pending. Read as a
// Throwable, that object takes the whole server down, and the request gets no
// answer.
//
// ?in=after: the function throws and its after() calls exit(). The exit() is
// not dropped as an after() exception would be while the function's is in
// flight: it ends the request, and the caller's catch does not run.

#[\Attribute(\Attribute::TARGET_FUNCTION)]
class ExitProbeDecorator implements \OxPHP\Decorator\AttributeInterface
{
    public static array $log = [];
    public static bool $exitInAfter = false;

    public function before(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = 'before';
    }

    public function after(\OxPHP\Decorator\Context $ctx): void
    {
        self::$log[] = 'after';
        if (self::$exitInAfter) {
            exit();
        }
    }
}

oxphp_register_decorator(ExitProbeDecorator::class);

#[ExitProbeDecorator]
function exit_probe_leaves(): void
{
    ExitProbeDecorator::$log[] = 'body';
    exit();
}

#[ExitProbeDecorator]
function exit_probe_throws(): void
{
    ExitProbeDecorator::$log[] = 'body';
    throw new \DomainException('from the body');
}

register_shutdown_function(static function () use ($t, $exitInAfter): void {
    if ($exitInAfter) {
        $t->assertSame(
            'after() ran for the throw, and its exit() ended the request before the caller\'s catch',
            ExitProbeDecorator::$log,
            ['before', 'body', 'after']
        );
        $t->done();
        return;
    }
    $t->assertSame(
        'the body ran to its exit(), and after() was not called',
        ExitProbeDecorator::$log,
        ['before', 'body']
    );
    $t->done();
});

if ($exitInAfter) {
    ExitProbeDecorator::$exitInAfter = true;
    try {
        exit_probe_throws();
    } catch (\DomainException $e) {
        ExitProbeDecorator::$log[] = 'caught';
    }
    ExitProbeDecorator::$log[] = 'went on';
} else {
    exit_probe_leaves();
}
