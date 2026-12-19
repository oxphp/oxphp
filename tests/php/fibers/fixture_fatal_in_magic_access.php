<?php

declare(strict_types=1);

// Inner request for fibers/test_fatal_in_magic_access_gives_back_its_object.
//
// A fatal in what PHP calls for access to a property or an element of an object, or to
// count or iterate it, by what ?form= names. With ?kept=1 the object is one the worker keeps, and with
// ?after=1 the request does the same to that one with nothing going wrong. The list
// forms have an ArrayObject, whose own handlers take no reference for the call, and
// storage an SplObjectStorage, whose own do. The renamed forms assign to the argument
// that named the property, and column has an internal function read it.
//
// Declared conditionally for the reason fixture_closure_fatal.php gives.

if (!class_exists('OxphpAccessed', false)) {
    final class OxphpAccessed implements \ArrayAccess, \Countable, \IteratorAggregate
    {
        public static ?\WeakReference $made = null;
        public static ?self $kept = null;
        public static ?\ArrayObject $list = null;
        public static ?OxphpAccessedStorage $storage = null;
        public static ?OxphpAccessedCursor $cursor = null;
        public static bool $fatal = true;

        public string $hooked = '' {
            get {
                return $this->hooked . self::access('hook');
            }
            set(string $value) {
                self::access('hook');
                $this->hooked = '';
            }
        }

        public static function object(): self
        {
            $object = isset($_GET['kept']) || isset($_GET['after']) ? self::$kept : new self();
            self::$made = \WeakReference::create($object);
            return $object;
        }

        // As in fixture_fatal.php, and for its reasons.
        public static function access(string $by, bool $fatal = true): string
        {
            if (self::$fatal && $fatal) {
                oxphp_accessed_declare();
                oxphp_accessed_declare();
            }
            echo "CALLED:{$by}\n";
            return $by;
        }

        public function __get(string $name): string
        {
            if ($name === 'Outer' || $name === 'Inner') {
                $name = strtolower($name); // and PHP has marked the other name
                return $name === 'outer' ? self::access('outer', false) . $this->Inner : self::access('get');
            }
            return $name === 'outer' ? self::access('outer', false) . $this->inner : self::access('get');
        }

        public function __isset(string $name): bool
        {
            return $name === 'known' || self::access('isset') !== '';
        }

        public function __set(string $name, mixed $value): void
        {
            self::access('set');
        }

        public function __unset(string $name): void
        {
            self::access('unset');
        }

        public function offsetGet(mixed $offset): mixed
        {
            return self::access('offsetGet') === '' ? null : [];
        }

        public function offsetExists(mixed $offset): bool
        {
            return self::access('offsetExists') !== '';
        }

        public function offsetSet(mixed $offset, mixed $value): void
        {
            self::access('offsetSet');
        }

        public function offsetUnset(mixed $offset): void
        {
            self::access('offsetUnset');
        }

        public function count(): int
        {
            return strlen(self::access('count'));
        }

        public function getIterator(): \Iterator
        {
            return new \ArrayIterator([self::access('getIterator')]);
        }

        public function own(): string
        {
            return $this->missing;
        }

        /** How many references there are to what the worker keeps. */
        public static function references(): string
        {
            $counts = [];
            foreach ([self::$kept, self::$list, self::$storage, self::$cursor] as $object) {
                ob_start();
                debug_zval_dump($object);
                $counts[] = preg_replace('/^.*?refcount\((\d+)\).*$/s', '$1', (string) ob_get_clean());
            }
            return implode(',', $counts);
        }

        public static function run(string $form): void
        {
            switch ($form) {
                case 'get':
                    $value = self::object()->missing;
                    break;
                case 'variable':
                    $object = self::object();
                    $value = $object->missing;
                    break;
                case 'this':
                    $value = self::object()->own();
                    break;
                case 'nested':
                    $object = self::object();
                    $value = $object->outer;
                    break;
                case 'renamed':
                    $object = self::object();
                    $value = $object->Outer;
                    break;
                case 'renamed_variable':
                    $object = self::object();
                    $name = $_GET['name'] ?? 'Outer'; // nothing OPcache can put in its place
                    $value = $object->$name;
                    break;
                case 'column':
                    $value = array_column([self::object()], 'known');
                    break;
                case 'isset':
                    $object = self::object();
                    $value = isset($object->missing);
                    break;
                case 'empty':
                    $object = self::object();
                    $value = empty($object->known);
                    break;
                case 'increment':
                    $object = self::object();
                    $object->missing++;
                    break;
                case 'append':
                    $object = self::object();
                    $object->missing .= 'more';
                    break;
                case 'set':
                    $object = self::object();
                    $object->missing = 1;
                    break;
                case 'unset':
                    $object = self::object();
                    unset($object->missing);
                    break;
                case 'offset_get':
                    $value = self::object()['key'];
                    break;
                case 'offset_isset':
                    $object = self::object();
                    $value = isset($object['key']);
                    break;
                case 'offset_set':
                    $object = self::object();
                    $object['key'] = 1;
                    break;
                case 'offset_append':
                    $object = self::object();
                    $object['key'] .= 'more';
                    break;
                case 'offset_unset':
                    $object = self::object();
                    unset($object['key']);
                    break;
                case 'offset_nested':
                    $object = self::object();
                    $object['key']['more'] = 1;
                    break;
                case 'offset_coalesce':
                    $object = self::object();
                    $value = $object['key']['more'] ?? null;
                    break;
                case 'offset_unset_in':
                    $object = self::object();
                    unset($object['key']['more']);
                    break;
                case 'offset_list':
                    ['key' => $value] = self::object();
                    break;
                case 'count':
                    $value = count(self::object());
                    break;
                case 'iterate':
                    foreach (self::object() as $value) {
                        break;
                    }
                    break;
                case 'hook_get':
                    $value = self::object()->hooked;
                    break;
                case 'hook_set':
                    $object = self::object();
                    $object->hooked = 'value';
                    break;
                case 'list':
                    $value = self::$list['key'];
                    break;
                case 'storage':
                    $storage = isset($_GET['kept']) || isset($_GET['after']) ? self::$storage : new OxphpAccessedStorage();
                    self::$made = \WeakReference::create($storage);
                    $value = $storage[new \stdClass()];
                    break;
                case 'list_count':
                    $value = count(self::$list);
                    break;
                case 'cursor':
                case 'cursor_valid':
                    foreach (isset($_GET['kept']) || isset($_GET['after']) ? self::$cursor : new OxphpAccessedCursor() as $value) {
                        break;
                    }
                    break;
            }
        }
    }

    final class OxphpAccessedList extends \ArrayObject
    {
        public function offsetGet(mixed $key): mixed
        {
            return OxphpAccessed::access('offsetGet');
        }

        public function count(): int
        {
            return strlen(OxphpAccessed::access('count'));
        }
    }

    final class OxphpAccessedStorage extends \SplObjectStorage
    {
        public function offsetGet(mixed $object): mixed
        {
            return OxphpAccessed::access('offsetGet');
        }
    }

    final class OxphpAccessedCursor implements \Iterator
    {
        public function __construct()
        {
            OxphpAccessed::$made = \WeakReference::create($this);
        }

        public function rewind(): void
        {
            OxphpAccessed::access('rewind', $_GET['form'] === 'cursor');
        }

        public function valid(): bool
        {
            return OxphpAccessed::access('valid') === '';
        }

        public function current(): mixed
        {
            return null;
        }

        public function key(): mixed
        {
            return null;
        }

        public function next(): void
        {
        }
    }

    function oxphp_accessed_declare(): void
    {
        class OxphpAccessedFatal
        {
        }
    }
}

header('Content-Type: text/plain');
OxphpAccessed::$kept ??= new OxphpAccessed();
OxphpAccessed::$list ??= new OxphpAccessedList();
OxphpAccessed::$storage ??= new OxphpAccessedStorage();
OxphpAccessed::$cursor ??= new OxphpAccessedCursor();
OxphpAccessed::$made = null;
OxphpAccessed::$fatal = !isset($_GET['after']);
$before = OxphpAccessed::references();

// From PHP 8.5 the error keeps a backtrace, and through it the arguments of the calls.
ini_set('fatal_error_backtraces', '0');

// After the worker has dealt with the abandoned frames.
register_shutdown_function(static function () use ($before): void {
    echo 'ERROR:', error_get_last()['message'] ?? 'none', "\n";
    echo 'OBJECT:', OxphpAccessed::$made?->get() === null ? 'gone' : 'standing', "\n";
    echo 'KEPT:', $before === OxphpAccessed::references() ? 'as before' : $before . ' -> ' . OxphpAccessed::references(), "\n";
});

OxphpAccessed::run($_GET['form'] ?? 'get');

echo "DONE\n";
