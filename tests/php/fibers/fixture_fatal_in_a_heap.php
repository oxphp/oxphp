<?php

declare(strict_types=1);

// Inner request for fibers/test_fatal_while_a_heap_is_put_in_order_keeps_the_server.
//
// Fills one of PHP's heaps by ?of= and does to it what ?do= names, with the ?at=-th
// comparison ending in a fatal, or with ?waits=1 in a wait. ?kept=1 uses one the worker
// keeps, and without ?at= tells what that has in it, the mark PHP leaves on it when a
// comparison fails taken off.
//
// Declared conditionally for the reason fixture_closure_fatal.php gives.

require_once __DIR__ . '/../engine_fatal.php';

if (!class_exists('OxphpHeaps', false)) {
    final class OxphpHeaps
    {
        public static array $kept = [];
        public static int $left = 0;
        public static bool $waits = false;

        public static function compared(): void
        {
            if (self::$left > 0 && --self::$left === 0) {
                if (self::$waits) {
                    usleep(300_000);
                    return;
                }
                engine_fatal('OxphpHeapFatal');
            }
        }
    }

    final class OxphpHeap extends \SplMinHeap
    {
        protected function compare(mixed $value1, mixed $value2): int
        {
            OxphpHeaps::compared();
            return $value2[0] <=> $value1[0];
        }
    }

    final class OxphpQueue extends \SplPriorityQueue
    {
        public function compare(mixed $priority1, mixed $priority2): int
        {
            OxphpHeaps::compared();
            return $priority2[0] <=> $priority1[0];
        }
    }

    // What PHP itself compares, it has the object converted for.
    final class OxphpHeapText
    {
        public function __construct(private string $text)
        {
        }

        public function __toString(): string
        {
            OxphpHeaps::compared();
            return $this->text;
        }
    }
}

$of = (string) $_GET['of'];
$put = static function (object $heap, int $number) use ($of): void {
    // Held by the heap and by nothing else.
    $value = [$number, str_repeat("value {$number} ", 5)];
    match ($of) {
        'heap' => $heap->insert($value),
        'queue' => $heap->insert($value, [$number, str_repeat("priority {$number} ", 5)]),
        'text' => $heap->insert($number % 20 === 0 ? new OxphpHeapText("text {$number}") : str_repeat("text {$number}", 2)),
        'sorted', 'iterated' => $heap->append($value),
    };
};
$heap = isset($_GET['kept']) ? OxphpHeaps::$kept["{$of} {$_GET['do']} {$_GET['key']}"] ?? null : null;
if ($heap === null) {
    $heap = match ($of) {
        'heap' => new OxphpHeap(),
        'queue' => new OxphpQueue(),
        'text' => new \SplMinHeap(),
        'sorted' => new \ArrayObject(),
        'iterated' => new \ArrayIterator(),
    };
    foreach ([40, 90, 20, 110, 60, 150, 30, 80, 100, 50, 130, 70, 120, 140, 10] as $number) {
        $put($heap, $number);
    }
    if (isset($_GET['kept'])) {
        OxphpHeaps::$kept["{$of} {$_GET['do']} {$_GET['key']}"] = $heap;
    }
}

header('Content-Type: text/plain');
if (isset($_GET['at'])) {
    OxphpHeaps::$left = (int) $_GET['at'];
    OxphpHeaps::$waits = isset($_GET['waits']);
    if ($of === 'iterated') {
        // Deprecated in PHP 8.6, which the handler of the test that asks would throw for.
        set_error_handler(static fn (): bool => true, E_DEPRECATED);
    }
    match ($_GET['do']) {
        'insert' => $put($heap, 0),
        'extract' => $heap->extract(),
        'next' => $heap->next(),
        'each' => (static function () use ($heap): void {
            foreach ($heap as $value) {
            }
        })(),
        'to_array' => iterator_to_array($heap, false),
        'unpack' => [...$heap],
        'wrapped' => iterator_count(new \IteratorIterator($heap)),
        'sort' => $heap->uasort(static function (array $a, array $b): int {
            OxphpHeaps::compared();
            return $a[0] <=> $b[0];
        }),
    };
    OxphpHeaps::$left = 0;
    echo "SPARED\n";
    return;
}

try {
    $held = [];
    if ($of === 'sorted' || $of === 'iterated') {
        $put($heap, 160);
        foreach ($heap as $value) {
            $held[] = $value[1] === str_repeat("value {$value[0]} ", 5) ? $value[0] : 'broken';
        }
        sort($held);
    } else {
        $corrupted = $heap->isCorrupted();
        $heap->recoverFromCorruption();
        // Out of order, the heap gives them out in some order, and each of them once.
        while (count($heap) > 0) {
            $value = $heap->extract();
            $held[] = $value[1] === str_repeat("value {$value[0]} ", 5) ? $value[0] : 'broken';
        }
        sort($held);
        $held[] = $corrupted ? 'corrupted' : 'whole';
        $put($heap, 10);
        $held[] = count($heap);
    }
    echo 'HELD:', implode(' ', $held), "\n";
} catch (\Throwable $e) {
    echo get_class($e), ': ', $e->getMessage(), "\n";
}
