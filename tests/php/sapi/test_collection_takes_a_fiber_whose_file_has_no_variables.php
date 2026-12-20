<?php

declare(strict_types=1);

// A shutdown function of PHP's own has no PHP code around it. A Fiber that one starts, to
// load a file, runs the file without a table of variables; a function the file calls can
// have one. When nothing but its own variables holds such a Fiber any more, a cycle
// collection takes both.

require_once __DIR__ . '/../test_helper.php';

final class CollectedWithItsFiber
{
    /** @var list<string> */
    public static array $gone = [];

    public function __construct(private string $name, private ?Fiber $fiber)
    {
    }

    public function __destruct()
    {
        self::$gone[] = $this->name;
    }
}

set_include_path(__DIR__);
$t = new TestCase('collection_takes_a_fiber_whose_file_has_no_variables', 'sapi');

// class_exists() starts the Fiber as an autoloader, which can be taken back, where the list
// of shutdown functions would hold it to the end.
$loads = static function (string $file): void {
    spl_autoload_register([new Fiber('spl_autoload'), 'start']);
    register_shutdown_function('class_exists', $file);
};
$collects = static function (string $where) use ($t): void {
    [$loader] = spl_autoload_functions();
    $t->assertTrue("the Fiber waits {$where}", $loader[0]->isSuspended());
    spl_autoload_unregister($loader);
    unset($loader);
    CollectedWithItsFiber::$gone = [];
    gc_collect_cycles();
    $t->assertSame("a collection takes the one that waits {$where}", CollectedWithItsFiber::$gone, [$where]);
};

$loads('fixture_function_waits');
register_shutdown_function(static function () use ($t, $loads, $collects): void {
    $collects('in a function');
    $loads('fixture_function_waits_in_an_include');
    register_shutdown_function(static function () use ($t, $collects): void {
        $collects('in an include of a function');
        $t->done();
    });
});
