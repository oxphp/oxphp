<?php

declare(strict_types=1);

// Loaded by tasks on the async worker thread. The handle and the count are kept
// in the function's static variables, which live as long as the thread. A task's
// closure cannot declare a class, so the stream wrapper is declared here.

if (!function_exists('oxphp_test_task_curl')) {
    /** @return array{0: \CurlHandle, 1: int} the thread's handle, and how many tasks on the thread asked for it */
    function oxphp_test_task_curl(): array
    {
        static $h = null;
        static $asked = 0;
        $h ??= curl_init();

        return [$h, ++$asked];
    }
}

if (!class_exists('OxphpCurlTaskFailingStream', false)) {
    final class OxphpCurlTaskFailingStream
    {
        public $context;

        public static ?\Closure $fatal = null;

        public function stream_open(string $path, string $mode, int $options, ?string &$opened): bool
        {
            return true;
        }

        public function stream_write(string $data): int
        {
            (self::$fatal)();

            return strlen($data);
        }
    }
}
