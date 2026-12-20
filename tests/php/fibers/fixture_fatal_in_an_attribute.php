<?php

declare(strict_types=1);

// Inner request for fibers/test_fatal_while_an_attribute_is_instantiated_keeps_the_server.
//
// Creates an attribute's object, which ends the request by what ?how= names: a fatal in
// the attribute's constructor, the same in a Fiber or in an async task, the time limit in
// there, or a compile error in the file autoloaded for an argument. Without it the object
// is made.
//
// Declared conditionally for the reason fixture_closure_fatal.php gives.

require_once __DIR__ . '/../engine_fatal.php';

if (!class_exists('OxphpAttributeEnding', false)) {
    #[\Attribute(\Attribute::TARGET_FUNCTION)]
    final class OxphpAttributeEnding
    {
        public static string $how = '';

        public function __construct(public array $held, public mixed $more = null)
        {
            if (self::$how === 'limit') {
                set_time_limit(1);
                while (true) {
                }
            }
            if (self::$how !== '') {
                engine_fatal('OxphpAttributeFatal');
            }
        }
    }

    #[OxphpAttributeEnding(['held'], more: new \ArrayObject([1]))]
    function oxphp_attribute_target(): void
    {
    }

    #[OxphpAttributeEnding([OxphpAttributeNeverCompiles::NAME])]
    function oxphp_attribute_target_argument(): void
    {
    }
}

$how = (string) ($_GET['how'] ?? '');
$instantiate = static function () use ($how): string {
    OxphpAttributeEnding::$how = in_array($how, ['', 'argument'], true) ? '' : $how;
    $target = new \ReflectionFunction($how === 'argument' ? 'oxphp_attribute_target_argument' : 'oxphp_attribute_target');
    return $target->getAttributes()[0]->newInstance()->held[0];
};

echo 'MADE:';
if ($how === 'argument') {
    $autoload = static function (string $name): void {
        if ($name === 'OxphpAttributeNeverCompiles') {
            engine_fatal('OxphpAttributeFatal');
        }
    };
    spl_autoload_register($autoload);
}
if ($how === 'fiber') {
    $fiber = new \Fiber($instantiate);
    $fiber->start();
    echo $fiber->getReturn();
} elseif ($how === 'async') {
    $dir = __DIR__;
    try {
        echo oxphp_async_await(oxphp_async(static function () use ($dir): string {
            $_GET = ['how' => 'constructor'];
            ob_start();
            require "{$dir}/fixture_fatal_in_an_attribute.php";
            return (string) ob_get_clean();
        }), 10.0);
    } catch (\Throwable $e) {
        echo $e->getMessage(); // has that of the fatal
    }
} else {
    echo $instantiate();
}
echo "\n";
