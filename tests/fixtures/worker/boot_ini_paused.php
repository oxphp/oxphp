<?php

declare(strict_types=1);

// Included by worker_entry.php at boot once
// fibers/test_ini_a_change_paused_at_boot_finishes_in_a_request has armed it: a Fiber
// for each directive, whose change waits in the directive's handler as the worker
// starts to serve. PHP deprecates each of those values, and the error handler suspends.

final class OxphpIniPausedAtBoot
{
    /** What the bootstrap set each directive to before the change that waits; null for
     *  nothing. PHP applies assert.callback's to no baseline a second time. */
    public const DIRECTIVES = [
        'session.use_trans_sid' => [null, '1'],
        'session.use_only_cookies' => ['0', '0'],
        'assert.callback' => ['a', 'b'],
    ];

    /** @var array<string, Fiber> */
    public static array $changes = [];
    /** @var array<string, string> what each directive reads as the bootstrap ends */
    public static array $baseline = [];
    /** @var array<string, string> the values given, by directive and turn */
    public static array $values = [];
    /** @var list<string> each once more, which keeps it whole for the counting either way */
    public static array $whole = [];
    /** @var array<string, int> the references to each before that */
    public static array $free = [];
    public static bool $headersSent = false;

    /** How long a directive's value is and what it ends with: the value itself would be
     *  one more reference to it. */
    public static function reads(string $name): string
    {
        $value = (string) ini_get($name);

        return strlen($value) . ' ' . substr($value, -1);
    }

    public static function references(string $which): int
    {
        ob_start();
        debug_zval_dump(self::$values[$which]);

        return preg_match('/refcount\((\d+)\)/', (string) ob_get_clean(), $m) ? (int) $m[1] : -1;
    }

    /** A string of its own, which the engine counts the references to. */
    public static function value(string $which, string $last, int $length): string
    {
        self::$whole[] = self::$values[$which] = str_pad($last, $length, ctype_digit($last) ? '0' : $last, STR_PAD_LEFT);
        self::$free[$which] = self::references($which);

        return self::$values[$which];
    }

    public static function boot(): void
    {
        foreach (self::DIRECTIVES as $name => [$first, $second]) {
            if ($first !== null) {
                set_error_handler(static fn (): bool => true, E_DEPRECATED);
                ini_set($name, self::value("$name first", $first, 1500));
                restore_error_handler();
            }
            self::$baseline[$name] = self::reads($name);
            self::value("$name second", $second, 1600);
            self::$changes[$name] = new Fiber(static function () use ($name): void {
                ini_set($name, self::$values["$name second"]);
            });
            set_error_handler(static fn (): bool => Fiber::suspend() ?? true, E_DEPRECATED);
            self::$changes[$name]->start();
            restore_error_handler();
        }
        self::$headersSent = headers_sent();
    }
}

OxphpIniPausedAtBoot::boot();
