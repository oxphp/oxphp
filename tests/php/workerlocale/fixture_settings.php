<?php

declare(strict_types=1);

// The settings workerlocale's tests follow, read and set in one place. Functions,
// not closures: a task's closure can capture none, so a task requires this file.
//
// date_errors is DateTime::getLastErrors()'s error count, which a failed parse sets;
// illegal_chars and http_input are what mbstring reports of the text it was given:
// how many characters it could not convert, and the encoding mb_parse_str() read.

if (!function_exists('workerlocale_read')) {
    // mb_regex_encoding() is deprecated from PHP 8.6, and the tests' error handler
    // throws a deprecation whatever `@` says.
    function workerlocale_regex_encoding(string ...$to): string|bool
    {
        set_error_handler(static fn (): bool => true, E_DEPRECATED);
        try {
            return mb_regex_encoding(...$to);
        } finally {
            restore_error_handler();
        }
    }

    function workerlocale_read(): array
    {
        return [
            'locale' => setlocale(LC_ALL, '0'),
            'internal' => mb_internal_encoding(),
            'http_output' => mb_http_output(),
            'substitute' => mb_substitute_character(),
            'detect_order' => mb_detect_order(),
            'regex' => workerlocale_regex_encoding(),
            'timezone' => date_default_timezone_get(),
            'date_errors' => (DateTime::getLastErrors() ?: ['error_count' => 0])['error_count'],
            'illegal_chars' => mb_get_info('illegal_chars'),
            'http_input' => mb_http_input(),
        ];
    }

    function workerlocale_set(array $to): void
    {
        setlocale(LC_ALL, $to['locale']);
        mb_internal_encoding($to['internal']);
        mb_http_output($to['http_output']);
        mb_substitute_character($to['substitute']);
        mb_detect_order($to['detect_order']);
        workerlocale_regex_encoding($to['regex']);
        date_default_timezone_set($to['timezone']);
        date_create_from_format('Y-m-d', $to['date_errors'] === 0 ? '2026-01-02' : 'x');
        mb_convert_encoding(str_repeat("\xFF", $to['illegal_chars']), 'UTF-16BE', 'UTF-8');
        if ($to['http_input'] !== false) {
            mb_parse_str('a=1', $parsed);
        }
    }
}
