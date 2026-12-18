<?php

declare(strict_types=1);

// A fatal inside the open a SplFileObject makes, through a stream wrapper whose
// stream_open() (?at=open) or url_stat() (?at=stat) raises it. ?via=object opens
// with new SplFileObject(), ?via=info with SplFileInfo::openFile(), ?via=dropped with
// that and no use of its result, beside an object that has opened the path already,
// ?via=callback with that called by array_map(), and ?via=fopen with fopen(), which
// holds a reference to the path it opens.
// See test_fatal_in_a_splfileobject_open_leaves_its_path_alone.php.

require_once __DIR__ . '/../engine_fatal.php';

if (!class_exists('OxphpSplPathWrapper', false)) {
    final class OxphpSplPathWrapper
    {
        public static string $at = 'open';

        /** Kept past the request, so that the test can count its references. */
        public static ?string $path = null;

        public static ?SplFileObject $open = null;

        /** @var resource|null */
        public $context;

        /** @return array<int|string, int>|false */
        public function url_stat(string $path, int $flags): array|false
        {
            if (self::$at === 'stat') {
                engine_fatal('OxphpSplPathFatal');
            }
            return false;
        }

        public function stream_open(string $path, string $mode, int $options, ?string &$opened): bool
        {
            if (self::$at === 'open') {
                engine_fatal('OxphpSplPathFatal');
            }
            return true;
        }

        public static function refcount(): int
        {
            ob_start();
            debug_zval_dump(self::$path);
            return (int) preg_replace('/^.*refcount\((\d+)\).*$/s', '$1', (string) ob_get_clean());
        }
    }

    stream_wrapper_register('oxphpsplpath', OxphpSplPathWrapper::class);
}

if (isset($_GET['via'])) {
    OxphpSplPathWrapper::$at = (string) ($_GET['at'] ?? 'open');
    // Made at run time: a literal is interned and has no count to lose.
    $path = 'oxphpsplpath://file/' . bin2hex(random_bytes(16));
    OxphpSplPathWrapper::$path = $path;
    if ($_GET['via'] === 'dropped') {
        $info = new SplFileInfo($path);
        OxphpSplPathWrapper::$at = '';
        OxphpSplPathWrapper::$open = $info->openFile();
        OxphpSplPathWrapper::$at = 'open';
        $info->openFile();
    }
    match ($_GET['via']) {
        'info' => (new SplFileInfo($path))->openFile(),
        'callback' => array_map([new SplFileInfo($path), 'openFile'], ['r']),
        'fopen' => fopen($path, 'r'),
        default => new SplFileObject($path),
    };
    echo "NOT-REACHED\n";
}
