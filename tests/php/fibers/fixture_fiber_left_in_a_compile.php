<?php

declare(strict_types=1);

// Inner request for fibers/test_a_fiber_left_in_a_compile_leaves_the_worker_compiling.
//
// ?step=leave: a Fiber compiles code that raises a deprecation, and the error handler
// suspends it there. The request then ends in a fatal, after which no destructor runs to
// resume it. ?of=file has it include a file, ?of=text evaluate a text. ?of=both has two such
// Fibers, the second held by the open file of the first, so that closing the file lets go of
// it. ?of=inner evaluates a text as well, in a Fiber started by the error handler of another
// compile, which the fatal ends; that Fiber is kept. ?step=resume goes on with it,
// ?step=next has the worker compile on its own, and ?step=fatal ends in a fatal raised
// outside any compile.

require_once __DIR__ . '/../engine_fatal.php';

if (!class_exists('OxphpLeftInACompile', false)) {
    /** Also the stream the file is read from: past OPcache, which on PHP 8.4 has no error handler called while it compiles. */
    final class OxphpLeftInACompile
    {
        public const FILE = 'oxphp-left://file';
        private const CODE = "<?php\nfunction oxphp_left_first() {}\nfunction oxphp_left_second(\$a = 1, \$b) {}\nreturn 'included';\n";
        public static int $count = 0;
        public static ?\Fiber $kept = null;
        public static ?\Fiber $forTheFile = null;
        public $context;
        private ?\Fiber $held = null;
        private int $at = 0;

        public function stream_open(string $path, string $mode, int $options, ?string &$opened): bool
        {
            $this->held = self::$forTheFile;
            self::$forTheFile = null;
            return true;
        }

        public function stream_read(int $count): string
        {
            $read = substr(self::CODE, $this->at, $count);
            $this->at += strlen($read);
            return $read;
        }

        public function stream_eof(): bool
        {
            return $this->at >= strlen(self::CODE);
        }

        public function stream_stat(): array
        {
            return [];
        }

        public function stream_set_option(int $option, int $arg1, int $arg2): bool
        {
            return false;
        }

        public function stream_close(): void
        {
            $this->held = null;
        }

        public static function text(): string
        {
            $name = 'oxphp_left_text_' . self::$count++;
            return "function {$name}(\$a = 1, \$b) { return 'compiled'; } return {$name}(1, 2);";
        }

        public static function fiber(bool $file): \Fiber
        {
            $fiber = new \Fiber(static function () use ($file): void {
                error_reporting(E_ALL);
                set_error_handler(static function (): bool {
                    \Fiber::suspend();
                    return true;
                });
                $said = $file ? include self::FILE : eval(self::text());
                echo 'FIBER:', $said, "\n";
            });
            $fiber->start();
            echo 'LEFT:', $fiber->isSuspended() ? 'in the compile' : 'over', "\n";
            return $fiber;
        }
    }
    stream_wrapper_register('oxphp-left', OxphpLeftInACompile::class);

    function oxphp_left_fatal(): void
    {
        class OxphpLeftFatal
        {
        }
    }
}

switch ($_GET['step']) {
    case 'leave':
        if ($_GET['of'] === 'inner') {
            set_error_handler(static function (): bool {
                OxphpLeftInACompile::$kept = OxphpLeftInACompile::fiber(false);
                engine_fatal('OxphpLeftInACompileFatal');
                return true;
            });
            eval(OxphpLeftInACompile::text());
        }
        if ($_GET['of'] === 'both') {
            OxphpLeftInACompile::$forTheFile = OxphpLeftInACompile::fiber(false);
        }
        $fiber = OxphpLeftInACompile::fiber($_GET['of'] !== 'text');
        echo 'HELD:', OxphpLeftInACompile::$forTheFile === null ? 'by nothing else' : 'still', "\n";
        engine_fatal('OxphpLeftInACompileFatal');
        break;
    case 'resume':
        OxphpLeftInACompile::$kept->resume();
        OxphpLeftInACompile::$kept = null;
        break;
    case 'next':
        set_error_handler(static fn (): bool => true);
        echo 'TEXT:', eval(OxphpLeftInACompile::text()), "\n";
        // Once on a worker: it declares functions.
        if ($_GET['of'] === 'file') {
            echo 'FILE:', include OxphpLeftInACompile::FILE, "\n";
        }
        break;
    case 'fatal':
        oxphp_left_fatal();
        oxphp_left_fatal();
}
