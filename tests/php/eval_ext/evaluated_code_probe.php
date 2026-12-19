<?php

declare(strict_types=1);

require_once __DIR__ . '/../engine_fatal.php';

// Declared conditionally: the worker keeps this process across requests.
if (!class_exists('OxphpEvaluatedProbe', false)) {
    final class OxphpEvaluatedProbe
    {
        /** @var array<string, \WeakReference> */
        public static array $made = [];

        /** Stays with the worker. */
        public static ?self $kept = null;

        public static function made(string $where): object
        {
            $object = new stdClass();
            self::$made[$where] = \WeakReference::create($object);
            return $object;
        }

        public static function refcount(): int
        {
            ob_start();
            debug_zval_dump(self::$kept);
            return (int) preg_replace('/^.*?refcount\((\d+)\).*$/s', '$1', (string) ob_get_clean());
        }

        public function fatal(): void
        {
            engine_fatal('OxphpEvaluatedFatal');
        }

        /** @return list<string> */
        public static function standing(): array
        {
            return array_keys(array_filter(self::$made, static fn (\WeakReference $r): bool => $r->get() !== null));
        }
    }

    // Once closed, which PHP calls it for after a fatal too, takes whatever memory the
    // evaluated code has given back. Each string is held twice, so that its reference
    // count, which comes first, reads as the type of PHP code and not of a C function.
    final class OxphpEvaluatedTaker
    {
        public static int $ran = 0;

        /** @var list<string> */
        public static array $taken = [];

        /** @var resource|null */
        public $context;

        public function stream_open(string $path, string $mode, int $options, ?string &$opened): bool
        {
            return true;
        }

        public function stream_close(): void
        {
            self::$ran++;
            foreach ([64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512, 640, 768, 896, 1024] as $size) {
                for ($i = 0; $i < 100; $i++) {
                    $taken = str_repeat('<', $size - 25);
                    array_push(self::$taken, $taken, $taken);
                }
            }
        }

        /** @return resource */
        public static function open()
        {
            return fopen('oxphp-evaluated://taker', 'r');
        }
    }

    function oxphp_evaluated_fatal(): void
    {
        $held = OxphpEvaluatedProbe::made('called');
        $taker = OxphpEvaluatedTaker::open();
        engine_fatal('OxphpEvaluatedFatal');
    }

    function oxphp_evaluated_callback(mixed $taker): void
    {
        engine_fatal('OxphpEvaluatedFatal');
    }

    function oxphp_evaluated_pass(mixed $taker, mixed $value): void
    {
    }

    final class OxphpEvaluatedDefault
    {
        public function __construct()
        {
            engine_fatal('OxphpEvaluatedFatal');
        }
    }

    // A variable past the arguments, which a call never entered has not set.
    function oxphp_evaluated_default(object $dep = new OxphpEvaluatedDefault(), ?object $last = null): void
    {
        $both = [$dep, $last];
        oxphp_evaluated_pass($both, null);
    }

    // Leaves the object in every slot of the stack its variables stood on, references
    // already given back, where the call made next stands.
    function oxphp_evaluated_spread(object $o): void
    {
        $a = $b = $c = $d = $e = $f = $g = $h = $i = $j = $k = $l = $m = $n = $p = $o;
        oxphp_evaluated_pass([$a, $b, $c, $d, $e, $f, $g, $h, $i, $j, $k, $l, $m, $n, $p], null);
    }

    function oxphp_evaluated_call(string $code): void
    {
        $mine = OxphpEvaluatedProbe::made('caller');
        oxphp_test_eval($code);
    }
}

OxphpEvaluatedProbe::$kept ??= new OxphpEvaluatedProbe();

// A worker registers a wrapper once for all the requests it serves.
if (!in_array('oxphp-evaluated', stream_get_wrappers(), true)) {
    stream_wrapper_register('oxphp-evaluated', OxphpEvaluatedTaker::class);
}
