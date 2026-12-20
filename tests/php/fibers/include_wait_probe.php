<?php

declare(strict_types=1);

// Pulled in with require_once for the reason fiber_park_registry.php gives.

final class IncludeWaitProbe
{
    public static ?Fiber $fiber = null;
    public static ?self $shared = null;

    /** @var list<string> */
    public static array $destroyed = [];

    public function __construct(private string $name)
    {
    }

    public function __destruct()
    {
        self::$destroyed[] = $this->name;
    }
}

/**
 * What a Fiber is to run to wait in code that shares the variables of the code around it,
 * by how it gets there.
 *
 * @return array<string, Closure(): mixed>
 */
function include_wait_ways(): array
{
    $waits = __DIR__ . '/fixture_waits_in_an_include.inc';
    $includes = __DIR__ . '/fixture_includes_one_that_waits.inc';

    return [
        'an included file' => static fn () => include $waits,
        'a file an included one includes' => static fn () => include $includes,
        'eval()ed code' => static fn () => eval(substr((string) file_get_contents($waits), 5)),
        'a file a generator includes' => static function () use ($waits): string {
            $generator = (static function () use ($waits): Generator {
                yield include $waits;
            })();

            return $generator->current();
        },
        'a file a function called from another file includes' => static function () use ($includes, $waits): string {
            $wait = static fn () => include $waits;
            $call = static fn () => $wait();

            return include $includes;
        },
    ];
}
