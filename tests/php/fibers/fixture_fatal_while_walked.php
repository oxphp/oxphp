<?php

declare(strict_types=1);

// Inner request for fibers/test_fatal_while_a_kept_value_is_walked.
//
// Has PHP go over a value the worker keeps, by what ?form= names, with code of that
// value's own called on the way. With ?fatal=1 the code ends in a fatal. ?form=spent and
// ?form=spent_third have the time limit end it, in a function going over a list that only
// the call holds.
//
// Declared conditionally for the reason fixture_closure_fatal.php gives.

require_once __DIR__ . '/../engine_fatal.php';

if (!class_exists('OxphpWalked', false)) {
    final class OxphpWalked implements \JsonSerializable
    {
        public static array $kept = [];
        public static bool $fatal = false;
        public static ?object $key = null;

        public function __construct(public ?self $in = null, private array $hidden = [])
        {
        }

        public static function reached(): void
        {
            if (self::$fatal) {
                engine_fatal('OxphpWalkedFatal');
            }
        }

        // What it returns holds objects that no property of this one leads to straight.
        public function jsonSerialize(): array
        {
            if ($this->in === null && $this->hidden === []) {
                self::reached();
            }
            return ['in' => $this->in, 'hidden' => array_map(static fn (array $one) => $one[0], $this->hidden)];
        }

        public function __debugInfo(): array
        {
            if ($this->in === null) {
                self::reached();
            }
            return ['in' => $this->in];
        }
    }

    final class OxphpWalkedHook
    {
        public int $hook {
            get {
                OxphpWalked::reached();
                return 5;
            }
        }
    }

    final class OxphpWalkedText
    {
        public function __toString(): string
        {
            OxphpWalked::reached();
            return 'text';
        }
    }

    // Of a class with __get(), PHP marks an object in another place.
    final class OxphpWalkedGuarded
    {
        public function __construct(public mixed $in)
        {
        }

        public function __get(string $name): mixed
        {
            return null;
        }
    }

    #[\AllowDynamicProperties]
    final class OxphpWalkedPlain
    {
        public function __construct(public mixed $in)
        {
        }
    }

    // Encoded as a list it makes of what it holds, two objects deep.
    final class OxphpWalkedCollection implements \JsonSerializable
    {
        public function __construct(private array $items)
        {
        }

        public function jsonSerialize(): array
        {
            return array_merge(...array_values($this->items));
        }
    }

    // Encoded as a list that is kept somewhere else, inside of another array.
    final class OxphpWalkedElsewhere implements \JsonSerializable
    {
        public static array $lists = [];
        private array $own = [];

        public function __construct(private string $where)
        {
            $list = ['deeper' => ['list' => [[new OxphpWalked()]]]];
            match ($where) {
                'static' => self::$lists = $list,
                'property' => $this->own = $list,
                'global' => $GLOBALS['oxphpWalkedLists'] = $list,
                'function' => oxphp_walked_lists($list),
                'method' => self::lists($list),
            };
        }

        private static function lists(array $set = []): array
        {
            static $lists = [];
            return $lists = $set ?: $lists;
        }

        public function jsonSerialize(): array
        {
            $lists = match ($this->where) {
                'static' => self::$lists,
                'property' => $this->own,
                'global' => $GLOBALS['oxphpWalkedLists'],
                'function' => oxphp_walked_lists(),
                'method' => self::lists(),
            };
            return $lists['deeper']['list'];
        }
    }

    function oxphp_walked_lists(array $set = []): array
    {
        static $lists = [];
        return $lists = $set ?: $lists;
    }

    // One of PHP's own collections, with the object in it.
    function oxphp_walked_held(string $in, mixed $object): object
    {
        $held = match ($in) {
            'array' => new \ArrayObject([[$object]]),
            'iterator' => new \ArrayIterator([[$object]]),
            'fixed' => \SplFixedArray::fromArray([[$object]]),
            'list' => new \SplDoublyLinkedList(),
            'heap' => new \SplPriorityQueue(),
            'storage', 'key' => new \SplObjectStorage(),
            'map', 'map_key' => new \WeakMap(),
            'closure' => static fn (): array => [[$object]],
        };
        match ($in) {
            'list' => $held->push([$object]),
            'heap' => $held->insert([$object], 1),
            'storage', 'map' => $held[OxphpWalked::$key ??= new \stdClass()] = [$object],
            'key', 'map_key' => $held[$object] = 1,
            default => null,
        };
        return $held;
    }
}

$form = $_GET['form'];
// Those of PHP's own collections: what goes over it, and what it is.
$on = preg_match('/^on_([a-z]+)_([a-z_]+)$/', $form, $m) === 1 ? $m : null;
if ($on !== null && !isset(OxphpWalked::$kept[$form])) {
    $nested = match ($on[1]) {
        'equal' => new OxphpWalkedText(),
        'export' => new OxphpWalkedHook(),
        default => new OxphpWalked(new OxphpWalked()),
    };
    OxphpWalked::$kept[$form] = oxphp_walked_held($on[2], $nested);
    if ($on[2] === 'map_key') {
        OxphpWalked::$kept["{$form}_object"] = $nested; // which a WeakMap does not keep
    }
}
if (!isset(OxphpWalked::$kept[$form])) {
    $table = new OxphpWalkedPlain(new OxphpWalked());
    $table->more = 1; // has its properties in a table from here on
    OxphpWalked::$kept[$form] = match ($form) {
        'json', 'dump', 'print' => new OxphpWalked(new OxphpWalked(new OxphpWalked())),
        'json_hidden' => new OxphpWalked(null, [[new OxphpWalked()]]),
        'json_array' => [[new OxphpWalked()]],
        'json_collection' => new OxphpWalkedCollection([[new OxphpWalked(new OxphpWalked())]]),
        'json_table' => $table,
        'in_static', 'in_property', 'in_global', 'in_function', 'in_method' => new OxphpWalkedElsewhere(substr($form, 3)),
        'dump_guarded' => new OxphpWalkedGuarded(new OxphpWalked()),
        'json_guarded', 'export_guarded' => new OxphpWalkedGuarded(new OxphpWalkedHook()),
        'json_hook', 'export' => [new OxphpWalkedPlain(new OxphpWalkedHook())],
        'walk' => [1, [2, [3]]],
        'walk_object' => new OxphpWalkedPlain([1, [2, [3]]]),
        'yielded' => (static function (): \Generator {
            $list = [[new OxphpWalked()]];
            while (true) {
                yield $list;
            }
        })(),
        'handler' => new OxphpWalkedPlain([new OxphpWalkedPlain(new OxphpWalked())]),
        default => new OxphpWalkedPlain([new OxphpWalkedPlain(new OxphpWalkedText())]),
    };
}
$kept = &OxphpWalked::$kept[$form];
OxphpWalked::$fatal = isset($_GET['fatal']);

$text = new OxphpWalkedPlain([new OxphpWalkedPlain('text')]);
$number = new OxphpWalkedPlain([new OxphpWalkedPlain(1)]);
$walk = static function () use (&$kept, $form, $on, $text, $number): string {
    ob_start();
    try {
        switch ($on === null ? $form : "on_{$on[1]}") {
            case 'on_json':
                echo json_encode($kept) ?: json_last_error_msg();
                break;
            case 'on_dump':
                var_dump($kept);
                break;
            case 'on_export':
                var_export($kept);
                break;
            case 'on_equal':
                var_dump($kept == oxphp_walked_held($on[2], 'text'));
                break;
            case 'dump':
            case 'dump_guarded':
                var_dump($kept);
                break;
            case 'print':
                print_r($kept);
                break;
            case 'export':
            case 'export_guarded':
                var_export($kept);
                break;
            case 'yielded':
                echo json_encode($kept->current()) ?: json_last_error_msg();
                break;
            case 'walk':
            case 'walk_object':
                array_walk_recursive($kept, static function (int &$v): void {
                    if ($v === 3) {
                        OxphpWalked::reached();
                    }
                });
                echo json_encode($kept);
                break;
            case 'equal':
                var_dump(OxphpWalked::$kept[$form] == $text);
                break;
            case 'less':
                var_dump($kept < $text);
                break;
            case 'order':
                var_dump($kept <=> $text);
                break;
            case 'switch':
                switch (OxphpWalked::$kept[$form]) {
                    case $text:
                        echo 'matched';
                }
                break;
            case 'in_array':
                var_dump(in_array($kept, [$text]));
                break;
            case 'in_array_temporary':
                var_dump(in_array(OxphpWalked::$kept[$form], [$text]));
                break;
            case 'spent':
            case 'spent_third':
                // Going over the list takes far longer than copying it does, so the limit is
                // all but sure to expire there.
                $numbers = array_fill(0, 200_000, '123456789.123456789');
                // Freed ahead, so that the list's own memory, once it is freed, points on to
                // theirs and does not read as a count of no references.
                $freed = array_map(static fn (int $i): array => [$i], range(1, 64));
                unset($freed);
                // Nor should the trace PHP 8.5 adds to the error: that takes up the memory first.
                ini_set('fatal_error_backtraces', '0');
                set_time_limit(1);
                while ($form === 'spent') {
                    in_array('1.5', array_slice($numbers, 1));
                }
                while (true) {
                    str_replace('x', 'y', array_slice($numbers, 1));
                }
            case 'in_array_loose':
                var_dump(in_array($kept, [$text], false));
                break;
            case 'clamp':
                var_dump(clamp(1, $text, $kept) === 1);
                break;
            case 'sort':
                $list = [$kept, $text];
                var_dump(sort($list));
                break;
            case 'handler':
                set_error_handler(static function (): bool {
                    OxphpWalked::reached();
                    return true;
                });
                var_dump($kept == $number);
                restore_error_handler();
                break;
            default:
                echo json_encode($kept) ?: json_last_error_msg();
        }
    } catch (\Error $e) {
        echo $e->getMessage();
    }
    return preg_replace(['/\s+/', '/#\d+/'], [' ', ''], (string) ob_get_clean());
};

echo 'WALKED:', $walk(), "\n";
