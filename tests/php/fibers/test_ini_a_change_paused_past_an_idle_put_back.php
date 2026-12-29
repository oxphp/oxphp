<?php

declare(strict_types=1);

// A second change of a directive, paused inside its handler for longer than its worker has
// anything in flight. The worker puts the directive back in the meantime, and over a refusal:
// with a session open, the session module refuses every change. The change then finishes as
// one of the request that resumes it, and each value the directive held is let go of once.
//
//   ?step=leave&then=nothing  leaves the paused change behind
//   ?step=leave&then=third    and sets the directive once more past it
//   ?step=resume&then=…       the next request, which resumes the change
//
// Two destructors open a session for it. One as the request's own directives go back, held by
// assert.callback: the refusal then leaves the directive changed. The other between the two
// requests, held by the $_SESSION of a session the onClose() of a filter opens, on a
// php://input that outlived its request: it runs as the worker closes that session, right
// before it puts back what is still changed.
//
// A reference too few is what frees a string a script still holds, so it is counted.

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('ini_a_change_paused_past_an_idle_put_back', 'fibers');

if (!class_exists('OxphpPausedPastIdle', false)) {
    final class OxphpPausedPastIdle extends php_user_filter
    {
        public const NAME = 'session.use_only_cookies';

        /** @var resource|null the stream, kept past its request */
        public static mixed $kept = null;
        public static ?Fiber $change = null;
        /** @var array<string, string> what the directive was given */
        public static array $values = [];
        /** @var list<string> each once more, which keeps it whole for the counting either way */
        public static array $whole = [];
        /** @var array<string, int> the references to each before that */
        public static array $free = [];
        /** @var array<string, mixed> */
        public static array $seen = [];

        public static function references(string $which): int
        {
            ob_start();
            debug_zval_dump(self::$values[$which]);

            return preg_match('/refcount\((\d+)\)/', (string) ob_get_clean(), $m) ? (int) $m[1] : -1;
        }

        public function onClose(): void
        {
            session_start();
            $_SESSION['opener'] = new OxphpOpensASession('idle');
        }
    }

    final class OxphpOpensASession
    {
        public function __construct(private string $when)
        {
        }

        public function __destruct()
        {
            OxphpPausedPastIdle::$seen[$this->when] = [
                Fiber::getCurrent() !== null,
                strlen((string) ini_get(OxphpPausedPastIdle::NAME)),
                session_status() === PHP_SESSION_NONE && session_start(),
            ];
        }
    }
}

$then = ($_GET['then'] ?? '') === 'third' ? 'third' : 'nothing';
$name = OxphpPausedPastIdle::NAME;

if (($_GET['step'] ?? '') === 'leave') {
    OxphpPausedPastIdle::$seen = [];
    foreach (['first' => 1500, 'second' => 1600, 'third' => 1700] as $which => $length) {
        OxphpPausedPastIdle::$whole[] = OxphpPausedPastIdle::$values[$which] = str_repeat('0', $length);
        OxphpPausedPastIdle::$free[$which] = OxphpPausedPastIdle::references($which);
    }

    set_error_handler(static fn (): bool => true, E_DEPRECATED);
    // Ahead of the session's in the set of changed directives, so put back first.
    ini_set('assert.callback', 'strlen');
    $opener = new OxphpOpensASession('end');
    assert_options(ASSERT_CALLBACK, static function () use ($opener): void {
    });
    unset($opener);
    // What session_start() asks for once the headers are out.
    ini_set('session.use_cookies', '0');
    ini_set('session.cache_limiter', '');
    ini_set($name, OxphpPausedPastIdle::$values['first']);
    restore_error_handler();

    OxphpPausedPastIdle::$change = new Fiber(static function () use ($name): void {
        ini_set($name, OxphpPausedPastIdle::$values['second']);
    });
    set_error_handler(static fn (): bool => Fiber::suspend() ?? true, E_DEPRECATED);
    OxphpPausedPastIdle::$change->start();
    restore_error_handler();
    $t->assertTrue('the second change is paused in its handler', OxphpPausedPastIdle::$change->isSuspended());
    if ($then === 'third') {
        set_error_handler(static fn (): bool => true, E_DEPRECATED);
        ini_set($name, OxphpPausedPastIdle::$values['third']);
        restore_error_handler();
    }

    stream_filter_register('oxphp.paused_past_idle', OxphpPausedPastIdle::class);
    OxphpPausedPastIdle::$kept = fopen('php://input', 'r');
    $filter = stream_filter_append(OxphpPausedPastIdle::$kept, 'oxphp.paused_past_idle', STREAM_FILTER_READ);
    $t->assertTrue('the filter is on the stream', is_resource($filter));
    $t->done();
}

$left = $then === 'third' ? 1700 : 1500;
$t->assertSame('a session opened as the request ended, and one with none running, over the value it left',
    OxphpPausedPastIdle::$seen, ['end' => [true, $left, true], 'idle' => [false, $left, true]]);
$t->assertSame('the directive is back at what the worker starts with', ini_get($name), '1');

OxphpPausedPastIdle::$change->resume();
$t->assertTrue('the change has finished', OxphpPausedPastIdle::$change->isTerminated());
$t->assertSame('and is what the directive holds', strlen((string) ini_get($name)), 1600);
foreach (['first', 'third'] as $which) {
    $t->assertSame("the $which value was let go of once",
        OxphpPausedPastIdle::references($which), OxphpPausedPastIdle::$free[$which]);
}
ini_restore($name);
$t->assertSame('ini_restore() puts it back', ini_get($name), '1');
$t->assertSame('and lets go of the second once',
    OxphpPausedPastIdle::references('second'), OxphpPausedPastIdle::$free['second']);

$t->done();
