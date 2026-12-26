<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';

// A userland wrapper whose stream_stat() reports a negative size, read by each
// function that takes a file as PHP or INI source. PHP takes only -1 for a
// failure and allocates a buffer of any other size, which ends the process; here
// every negative size has to do what -1 does. One path per way the file is
// opened: by PHP, by OPcache (for a path it can cache, so with the file://
// wrapper replaced), by the INI scanner and by spl_autoload() itself.
$t = new TestCase('stream_wrapper_negative_size', 'sapi');

final class SizedSource
{
    /** What stream_stat() gives as the size; null leaves it out. */
    public static ?int $size = null;

    public static string $source = '';

    /** @var resource|null */
    public $context;

    private int $at = 0;

    public function stream_open(string $path, string $mode, int $options, ?string &$opened): bool
    {
        return true;
    }

    public function stream_read(int $count): string
    {
        $chunk = substr(self::$source, $this->at, $count);
        $this->at += strlen($chunk);
        return $chunk;
    }

    public function stream_eof(): bool
    {
        return $this->at >= strlen(self::$source);
    }

    public function stream_stat(): array
    {
        return self::$size === null ? [] : ['size' => self::$size];
    }

    public function url_stat(string $path, int $flags): array
    {
        return ['mode' => 0100644];
    }

    public function stream_set_option(int $option, int $arg1, int $arg2): bool
    {
        return false;
    }

    public function stream_close(): void
    {
    }
}

/** What a call gives and what it reports, with the file reporting $size. */
$outcome = static function (callable $call, ?int $size, string $source): array {
    SizedSource::$size = $size;
    SizedSource::$source = $source;
    $reported = [];
    // On PHP 8.4 OPcache compiles with the error handler set aside.
    error_clear_last();
    $display = ini_set('display_errors', '0');
    set_error_handler(static function (int $level, string $message) use (&$reported): bool {
        $reported[] = $message;
        return true;
    });
    try {
        $gave = $call();
    } catch (\Error $e) {
        $gave = null;
        $reported[] = $e->getMessage();
    } finally {
        restore_error_handler();
        ini_set('display_errors', $display);
    }
    $reported[] = error_get_last()['message'] ?? '';
    return [$gave, trim(implode("\n", $reported))];
};

$onReplacedFile = static function (callable $call): callable {
    return static function () use ($call): mixed {
        stream_wrapper_unregister('file');
        stream_wrapper_register('file', SizedSource::class);
        try {
            return $call();
        } finally {
            stream_wrapper_restore('file');
        }
    };
};

stream_wrapper_register('sized', SizedSource::class);

$php = '<?php return "read";';
$calls = [
    'include' => [static fn () => include 'sized://dir/code.php', $php, 'read'],
    'require' => [static fn () => require 'sized://dir/code.php', $php, 'read'],
    'parse_ini_file' => [static fn () => parse_ini_file('sized://dir/conf.ini'), 'a = 1', ['a' => '1']],
    'php_strip_whitespace' => [static fn () => php_strip_whitespace('sized://dir/code.php'), $php, $php],
    'highlight_file' => [static fn () => is_string(highlight_file('sized://dir/code.php', true)), $php, true],
    'opcache_compile_file' => [static fn () => opcache_compile_file('sized://dir/code.php'), $php, true],
];
foreach ($calls as $name => [$call, $source, $read]) {
    $t->assertSame("$name: read without a size", $outcome($call, null, $source), [$read, '']);
    $t->assertSame("$name: read with the right size", $outcome($call, strlen($source), $source), [$read, '']);
    $refused = $outcome($call, -1, $source);
    $t->assertNotEqual("$name: refused at -1", $refused[0], $read);
    foreach ([-2, -4127, -4128, -1048576, PHP_INT_MIN] as $size) {
        $t->assertSame("$name: $size does what -1 does", $outcome($call, $size, $source), $refused);
    }
}

// OPcache opens these through the function pointer it saved as it started.
$cacheable = [
    'include' => static fn () => include '/no/such/dir/sized.php',
    'opcache_compile_file' => static fn () => opcache_compile_file('/no/such/dir/sized.php'),
];
$t->assertSame('premise: OPcache is on', ini_get('opcache.enable'), '1');
foreach ($cacheable as $name => $call) {
    foreach ([-1, -2, -1048576] as $size) {
        [$gave, $reported] = $outcome($onReplacedFile($call), $size, $php);
        $t->assertFalse("$name with file:// replaced: $size is refused", $gave);
        $t->assertContains("$name with file:// replaced: $size is reported", $reported, 'Failed opening');
    }
}

// spl_autoload() opens the file without zend_stream_open_function, and loads a
// name only once, so each size has a class of its own.
$includePath = set_include_path('sized://dir');
foreach (['Whole' => null, 'MinusOne' => -1, 'MinusTwo' => -2, 'MinusMega' => -1048576] as $suffix => $size) {
    $class = 'SizedAutoload' . $suffix;
    [, $reported] = $outcome(static fn () => spl_autoload($class, '.php'), $size, "<?php class $class {}");
    $t->assertSame("spl_autoload: $class is loaded", class_exists($class, false), $size === null);
    if ($size !== null) {
        $t->assertContains("spl_autoload: $class is reported", $reported, 'Failed opening required');
    }
}
set_include_path($includePath);

// A filter gives more bytes than the size says: the size is not asked for.
$inflated = '<?php return "' . str_repeat('x', 5000) . '";';
$deflated = gzdeflate($inflated);
$t->assertSame(
    'a filtered file is read to its end',
    $outcome(
        static fn () => strlen((string) include 'php://filter/read=zlib.inflate/resource=sized://dir/code.php'),
        strlen($deflated),
        $deflated
    ),
    [5000, '']
);

$t->done();
