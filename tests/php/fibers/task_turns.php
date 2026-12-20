<?php

declare(strict_types=1);

// For tests whose oxphp_async() tasks take turns on one thread: each says where it is
// and waits for another to get somewhere. A task loads this itself, since no class of
// the request that starts it is there.

if (!class_exists('TaskTurns', false)) {
    final class TaskThrowsAsItGoes
    {
        public function __destruct()
        {
            throw new \RuntimeException('thrown as it goes');
        }
    }

    final class TaskTurns
    {
        public function __construct(private string $base)
        {
        }

        public function reach(string $mark, string $with = ''): void
        {
            file_put_contents("{$this->base}.{$mark}.part", $with);
            rename("{$this->base}.{$mark}.part", "{$this->base}.{$mark}");
        }

        /** Whether the other got there, told rather than assumed: the wait is bounded. */
        public function await(string $mark): string
        {
            for ($i = 0; $i < 150 && !is_file("{$this->base}.{$mark}"); $i++) {
                usleep(20_000);
            }
            return is_file("{$this->base}.{$mark}") ? 'met' : 'alone';
        }

        public function said(string $mark): string
        {
            $file = "{$this->base}.{$mark}";
            return is_file($file) ? (string) file_get_contents($file) : '';
        }

        public function forget(): void
        {
            foreach (glob("{$this->base}.*") ?: [] as $file) {
                unlink($file);
            }
        }
    }
}
