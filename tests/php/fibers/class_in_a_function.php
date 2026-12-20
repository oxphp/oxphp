<?php

declare(strict_types=1);

// The functions that fixture_class_in_a_function.php calls. In a file of their own, so that
// OPcache holds the classes in them and the file is loaded by the time one fails.

final class OxphpInFunction
{
    // How the next load of a class that the ones below need goes: it waits for as long as
    // $hold says, and fails.
    public static bool $wait = false;
    public static bool $fail = false;

    public static bool $hold = false;
    public static bool $waiting = false;
    public static ?object $made = null;

    public static function load(string $name): void
    {
        $needed = ['Late', 'NamedLate', 'Type', 'NamedType', 'Shared', 'NamedShared'];
        if (!in_array($name, array_map(static fn (string $end): string => "OxphpInFunction{$end}", $needed), true)) {
            return;
        }
        [$wait, $fail] = [self::$wait, self::$fail]; // which another request sets for itself meanwhile
        for ($i = 0; $wait && self::$hold && $i < 1000; $i++) {
            self::$waiting = true;
            usleep(5_000);
        }
        if ($fail) {
            engine_fatal('OxphpInFunctionFatal');
        }
        if (!class_exists($name, false)) {
            eval("class {$name} extends OxphpInFunctionBase {}");
        }
    }
}

spl_autoload_register([OxphpInFunction::class, 'load']);

class OxphpInFunctionBase
{
    public function f(): int
    {
        return 1;
    }
}

trait OxphpInFunctionTrait
{
    public int $v = 1;
}

function oxphp_in_function_anonymous(): object
{
    return new class extends OxphpInFunctionBase {
        public function f(): string
        {
            return 'x';
        }
    };
}

function oxphp_in_function_trait(): object
{
    return new class extends OxphpInFunctionBase {
        use OxphpInFunctionTrait;

        public string $v = '';
    };
}

function oxphp_in_function_autoloaded(): object
{
    return new class extends OxphpInFunctionLate {
        public function g(): int
        {
            return 2;
        }
    };
}

function oxphp_in_function_named(): object
{
    if (!class_exists('OxphpInFunctionNamed', false)) {
        class OxphpInFunctionNamed extends OxphpInFunctionNamedLate
        {
            public function g(): int
            {
                return 2;
            }
        }
    }

    return new OxphpInFunctionNamed();
}

// The same two again, for two requests at once.
function oxphp_in_function_shared(): object
{
    return new class extends OxphpInFunctionShared {
        public function g(): int
        {
            return 2;
        }
    };
}

function oxphp_in_function_named_shared(): object
{
    if (!class_exists('OxphpInFunctionNamedSharedOne', false)) {
        class OxphpInFunctionNamedSharedOne extends OxphpInFunctionNamedShared
        {
            public function g(): int
            {
                return 2;
            }
        }
    }

    return new OxphpInFunctionNamedSharedOne();
}

// The types of h() are told to match once the class of the second has been loaded, with the
// class that declares it built by then.
abstract class OxphpInFunctionVariantBase extends OxphpInFunctionBase
{
    abstract public function h(): ?OxphpInFunctionBase;
}

function oxphp_in_function_variant(): object
{
    return new class extends OxphpInFunctionVariantBase {
        public function g(): int
        {
            return 2;
        }

        public function h(): ?OxphpInFunctionType
        {
            return null;
        }
    };
}

function oxphp_in_function_named_variant(): object
{
    if (!class_exists('OxphpInFunctionNamedVariant', false)) {
        class OxphpInFunctionNamedVariant extends OxphpInFunctionVariantBase
        {
            public function g(): int
            {
                return 2;
            }

            public function h(): ?OxphpInFunctionNamedType
            {
                return null;
            }
        }
    }

    return new OxphpInFunctionNamedVariant();
}
