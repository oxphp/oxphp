<?php

declare(strict_types=1);

// Inner request for fibers/test_a_file_opcache_caches_is_read_without_a_fiber_switch.
//
// ?role=reader: includes a file in a Fiber of its own, through a stream wrapper registered
// over `file` that suspends the Fiber as PHP reads the text, and waits ?sleep= seconds
// ahead of resuming it. The file is new, for OPcache to compile and cache it.
// ?role=neighbour: raises two errors its own handler hears, and evaluates a text that uses
// a class ahead of its declaration.
// ?role=failing: evaluates a text in a Fiber that its error handler suspends past ten
// functions, waits, and goes on into the compile error at its end. Ends in a fatal error.

header('Content-Type: application/json');

if (!class_exists('OxphpReadsInAFiber', false)) {
    final class OxphpReadsInAFiber
    {
        public $context;
        public static ?string $suspended = null;
        /** @var resource */
        private $file;

        public function stream_open(string $path, string $mode): bool
        {
            stream_wrapper_restore('file');
            $this->file = fopen($path, $mode);
            return true;
        }

        public function stream_read(int $count): string
        {
            if (self::$suspended === null) {
                self::$suspended = 'yes';
                try {
                    Fiber::suspend();
                } catch (FiberError $e) {
                    self::$suspended = $e->getMessage();
                }
            }
            return (string) fread($this->file, $count);
        }

        public function stream_eof(): bool
        {
            return feof($this->file);
        }

        public function stream_stat(): array
        {
            return fstat($this->file);
        }

        public function stream_set_option(): bool
        {
            return false;
        }
    }
}

$id = bin2hex(random_bytes(4));
$wait = static fn () => oxphp_sleep((float) ($_GET['sleep'] ?? 0));

switch ($_GET['role'] ?? '') {
    case 'reader':
        $path = sys_get_temp_dir() . "/oxphp-read-{$id}.php";
        file_put_contents($path, "<?php\nfunction read_a_{$id}() { return 'a'; }\nfunction read_b_{$id}() { return 'b'; }\nreturn read_a_{$id}() . read_b_{$id}();\n");
        touch($path, time() - 3600); // past opcache.file_update_protection
        OxphpReadsInAFiber::$suspended = null;
        $fiber = new Fiber(static fn () => include $path);
        stream_wrapper_unregister('file');
        stream_wrapper_register('file', OxphpReadsInAFiber::class);
        $fiber->start();
        $wait();
        if ($fiber->isSuspended()) {
            $fiber->resume();
        }
        echo json_encode([
            'suspended' => OxphpReadsInAFiber::$suspended,
            'returned' => $fiber->getReturn(),
            'cached' => opcache_is_script_cached($path),
        ]);
        unlink($path);
        break;
    case 'neighbour':
        $heard = [];
        set_error_handler(static function (int $severity, string $message) use (&$heard): bool {
            $heard[] = $message;
            return true;
        });
        trigger_error('first');
        trigger_error('second');
        restore_error_handler();
        eval("class ReadParent{$id} {}");
        echo json_encode([
            'heard' => $heard,
            'class' => eval("\$o = new ReadChild{$id}; class ReadChild{$id} extends ReadParent{$id} {} return \$o::class;") === "ReadChild{$id}",
        ]);
        break;
    case 'failing':
        $functions = implode('', array_map(static fn (int $i) => "function failing_{$i}_{$id}() {}\n", range(1, 10)));
        $fiber = new Fiber(static fn () => eval("{$functions}function failing_{$id}(\$a = 1, \$b) {}\nbreak;"));
        set_error_handler(static function (): bool {
            Fiber::suspend();
            return true;
        });
        $fiber->start();
        restore_error_handler();
        $wait();
        $fiber->resume();
        break;
}
