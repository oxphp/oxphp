<?php

declare(strict_types=1);

// A fatal raised while the engine evaluates the default of a parameter a call
// skipped by naming a later one: the default constructs an object, and its
// constructor fatals. The call has not been entered, but the engine evaluates
// the default with the call standing as the current frame, so the frames the
// fatal leaves behind include one whose arguments are all that is set up. The
// call is made from the calling frame, as an argument of another call there
// with ?via=nested, after the $kept object, or through zend_call_function() with
// ?via=reflection, or by a file spl_autoload() runs with ?via=loaded. ?via=const has a constant make the object instead, and
// ?via=attributed one with an attribute, which PHP 8.5 has. With
// ?via=autoloader the class of the default is not there, and what fatals is its
// autoloader, the constructor of an object that is there already.
// See test_fatal_in_a_default_argument_leaves_the_call_alone.php.

require_once __DIR__ . '/../engine_fatal.php';
require_once __DIR__ . '/argument_probe.php';

OxphpArgumentProbe::$held ??= new stdClass();
OxphpArgumentProbe::$kept ??= new stdClass();

if (!class_exists('OxphpDefaultArgumentDep', false)) {
    final class OxphpDefaultArgumentDep
    {
        public function __construct()
        {
            OxphpArgumentProbe::$made = \WeakReference::create($this);
            engine_fatal('OxphpDefaultArgumentFatal');
        }
    }

    final class OxphpDefaultArgumentLoader
    {
        public static ?self $loader = null;

        public function __construct(string $class = '')
        {
            if ($class === 'OxphpDefaultArgumentMissing') {
                engine_fatal('OxphpDefaultArgumentFatal');
            }
        }

        public static function refcount(): int
        {
            ob_start();
            debug_zval_dump(self::$loader);
            return (int) preg_replace('/^.*?refcount\((\d+)\).*$/s', '$1', (string) ob_get_clean());
        }
    }

    function oxphp_default_argument_autoload(object $dep = new OxphpDefaultArgumentMissing(), ?object $o = null): void
    {
    }

    // A variable past the arguments, which a call never entered has not set.
    function oxphp_default_argument_take(object $dep = new OxphpDefaultArgumentDep(), ?object $o = null): void
    {
        $kept = [$dep, $o];
        OxphpArgumentProbe::take($kept);
    }

    // Leaves the object in every slot of the stack its variables stood on,
    // references already given back, where the call made next stands.
    function oxphp_default_argument_spread(object $o): void
    {
        $a = $b = $c = $d = $e = $f = $g = $h = $i = $j = $k = $l = $m = $n = $p = $o;
        OxphpArgumentProbe::take([$a, $b, $c, $d, $e, $f, $g, $h, $i, $j, $k, $l, $m, $n, $p]);
    }
}

if (OxphpDefaultArgumentLoader::$loader === null) {
    OxphpDefaultArgumentLoader::$loader = new OxphpDefaultArgumentLoader();
    spl_autoload_register([OxphpDefaultArgumentLoader::$loader, '__construct']);
}

if (!isset($_GET['via'])) {
    return;
}

(static function (string $via): void {
    $o = OxphpArgumentProbe::$held;
    oxphp_default_argument_spread($o);
    match ($via) {
        'reflection' => (new ReflectionFunction('oxphp_default_argument_take'))->invokeArgs(['o' => $o]),
        'nested' => OxphpArgumentProbe::take2(OxphpArgumentProbe::$kept, oxphp_default_argument_take(o: $o)),
        'autoloader' => oxphp_default_argument_autoload(o: $o),
        'loaded' => set_include_path(__DIR__) && spl_autoload('OxphpDefaultArgumentLoaded'),
        'const' => eval('const OXPHP_DEFAULT_ARGUMENT = new OxphpDefaultArgumentDep();'),
        'attributed' => eval("#[\\Deprecated]\nconst OXPHP_DEFAULT_ARGUMENT = new OxphpDefaultArgumentDep();"),
        default => oxphp_default_argument_take(o: $o),
    };
})((string) $_GET['via']);

echo "NOT-REACHED\n";
