<?php

declare(strict_types=1);

// For fibers/test_fatal_gives_back_what_the_opcode_was_given: expressions in which PHP
// calls a method for one of the operands, __set() for an assignment say, while it has the
// others in hand. Each runs the expression a number of times, with the method PHP calls
// ending in a fatal at last. Many turns have the JIT compile it first.

require_once __DIR__ . '/../engine_fatal.php';

if (!class_exists('OxphpOperands', false)) {
    class OxphpOperandsMagic
    {
        /** Which call from here on ends in a fatal; 0 for none. */
        public static int $left = 0;

        public int $backed = 0;

        public mixed $hooked {
            get => $this->backed;
            set {
                self::called();
            }
        }

        public static function called(): void
        {
            if (self::$left > 0 && --self::$left === 0) {
                engine_fatal('OxphpOperandsFatal');
            }
        }

        public function __set(string $name, mixed $value): void
        {
            self::called();
        }

        public function __get(string $name): mixed
        {
            self::called();
            return 1;
        }

        public function __isset(string $name): bool
        {
            self::called();
            return true;
        }

        public function __unset(string $name): void
        {
            self::called();
        }

        public function __toString(): string
        {
            self::called();
            return 'magic';
        }

        public function readThroughABranch(bool $own, object $other, int $turns): void
        {
            // Leaves $this where the JIT does not put it below.
            $value = [($own ? $this : $other)->backed];
            for ($i = 1; $i <= $turns; $i++) {
                $value = ($own ? $this : $other)->nope;
            }
        }
    }

    trait OxphpOperandsOffsets
    {
        public function offsetGet(mixed $offset): mixed
        {
            OxphpOperandsMagic::called();
            return 1;
        }

        public function offsetSet(mixed $offset, mixed $value): void
        {
            OxphpOperandsMagic::called();
        }

        public function offsetExists(mixed $offset): bool
        {
            OxphpOperandsMagic::called();
            return true;
        }

        public function offsetUnset(mixed $offset): void
        {
            OxphpOperandsMagic::called();
        }
    }

    final class OxphpOperandsList implements \ArrayAccess
    {
        use OxphpOperandsOffsets;
    }

    final class OxphpOperandsArrayObject extends \ArrayObject
    {
        use OxphpOperandsOffsets;
    }

    /** Ends in a fatal as it is let go of, and holds something as that comes. */
    final class OxphpOperandsLeft
    {
        public function __construct(private object $held)
        {
        }

        public function __destruct()
        {
            engine_fatal('OxphpOperandsDestructFatal');
        }
    }

    final class OxphpOperands
    {
        public static ?self $kept = null;

        public object $held;
        public string $text;
        public OxphpOperandsMagic $magic;
        public OxphpOperandsList $list;
        public OxphpOperandsArrayObject $array;

        public function __construct()
        {
            $this->held = new \stdClass();
            $this->text = str_repeat('text ', random_int(3, 3));
            $this->magic = new OxphpOperandsMagic();
            $this->list = new OxphpOperandsList();
            $this->array = new OxphpOperandsArrayObject();
        }

        /** @return array<string, int> How many references each thing kept here has. */
        public function counts(): array
        {
            $counts = [];
            foreach (['held', 'text', 'magic', 'list', 'array'] as $name) {
                ob_start();
                debug_zval_dump($this->$name);
                preg_match('/refcount\((\d+)\)/', (string) ob_get_clean(), $found);
                $counts[$name] = (int) ($found[1] ?? -1);
            }
            return $counts;
        }

        /**
         * The ways in which the JIT takes no reference to something, an object read out of
         * a property for the expression alone say, or leaves its slot unwritten, and what
         * that can be.
         */
        public const BORROWED = [
            'an element of an object in a property, read' => 'list',
            'an element of an object in a property, under a constant' => 'list',
            'an element of an object in a property, asked for' => 'list',
            'a property of an object in a property, read' => 'magic',
            'an element of an array under what a call returned, added to' => 'text',
            'a property of the $this of a closure, set' => 'magic',
            'a property of the $this of a closure, read' => 'magic',
            'a property of the $this of a closure, read after a call' => 'magic',
            'a property of $this, or else of another object, read' => 'magic',
            'a property of an object, or else of $this, read' => 'magic',
            'a property of $this, set to what is read from another object' => 'held',
        ];

        /**
         * The ways in which the object PHP calls a method of is not an operand but what one
         * leads to. PHP's own reference to it while it does stays.
         */
        public const UNNAMED = [
            'an element of an array under a number, an object, added to' => 'magic',
        ];

        /**
         * Runs a way with no fatal, on an object of its own: PHP keeps the name of the last
         * property a magic method was called for with the object. And the run that ends in
         * the fatal finds the code the JIT has made by then.
         */
        public function begin(string $name, int $turns): void
        {
            $this->magic = new OxphpOperandsMagic();
            $this->ways()[$name]($turns);
        }

        /**
         * The fatal comes in the last call but for a way that makes two a turn. Counted
         * where it is raised: a turn unlike the others would leave the code the JIT made of
         * them.
         */
        public function run(string $name, int $turns): void
        {
            OxphpOperandsMagic::$left = $turns;
            $this->ways()[$name]($turns);
        }

        public function held(): object
        {
            return $this->held;
        }

        public function magic(): object
        {
            return $this->magic;
        }

        public function list(): object
        {
            return $this->list;
        }

        public function text(): string
        {
            return $this->text;
        }

        /** @return array<string, \Closure(int): void> */
        public function ways(): array
        {
            $o = $this->magic;
            $a = $this->list;
            $s = $this->array;
            return [
                'a property set to an array' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $o->nope = [$this->held];
                    }
                },
                'a property set to what a call returned' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $o->nope = $this->held();
                    }
                },
                'a property set to a variable' => function (int $turns) use ($o): void {
                    $value = [$this->held];
                    for ($i = 1; $i <= $turns; $i++) {
                        $o->nope = $value;
                    }
                },
                'a property with a set hook' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $o->hooked = [$this->held];
                    }
                },
                'a property named by a call, read' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $o->{$this->text()};
                    }
                },
                'a property named by a call, set' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $o->{$this->text()} = [$this->held];
                    }
                },
                'a property named by a call, asked for' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = isset($o->{$this->text()});
                    }
                },
                'a property named by a call, removed' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        unset($o->{$this->text()});
                    }
                },
                'a property named by a call, counted up' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $o->{$this->text()}++;
                    }
                },
                'a property added to' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $o->nope .= $this->text();
                    }
                },
                'an element set to an array' => function (int $turns) use ($a): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $a['x'] = [$this->held];
                    }
                },
                'an element under an object, set' => function (int $turns) use ($a): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $a[$this->held()] = [$this->held];
                    }
                },
                'an element under an object, read' => function (int $turns) use ($a): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $a[$this->held()];
                    }
                },
                'an element under an object, asked for' => function (int $turns) use ($a): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = isset($a[$this->held()]);
                    }
                },
                'an element under an object, read if there' => function (int $turns) use ($a): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $a[$this->held()] ?? null;
                    }
                },
                'an element under an object, removed' => function (int $turns) use ($a): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        unset($a[$this->held()]);
                    }
                },
                'an element added to' => function (int $turns) use ($a): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $a[$this->held()] .= $this->text();
                    }
                },
                'an element taken by a list' => function (int $turns) use ($a): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        [$this->text() => $value] = $a;
                    }
                },
                'an element of an ArrayObject, read' => function (int $turns) use ($s): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $s[$this->held()];
                    }
                },
                'an element of an ArrayObject, set' => function (int $turns) use ($s): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $s[$this->held()] = [$this->held];
                    }
                },
                'a string joined to the object' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $this->text() . $o;
                    }
                },
                'the object joined to a string' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $o . $this->text();
                    }
                },
                'a string equal to the object' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $this->text() == $o;
                    }
                },
                'the object compared with a string' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $o <=> $this->text();
                    }
                },
                'an object in a switch on a string' => function (int $turns) use ($o): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        switch ($this->text()) {
                            case $o:
                                break;
                        }
                    }
                },
                'the object a call returned, joined to a string' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $this->magic() . $this->text();
                    }
                },
                'the object a call returned, equal to a string' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $this->magic() == $this->text();
                    }
                },
                'a property of the object a call returned, set' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $this->magic()->nope = [$this->held];
                    }
                },
                'an element of the object a call returned, read' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $this->list()[$this->held()];
                    }
                },
                'an element under the very object' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $this->list()[$this->list()];
                    }
                },
                'an element of an object in a property, read' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $this->list[$this->held()];
                    }
                },
                'an element of an object in a property, under a constant' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $this->list['x'];
                    }
                },
                'an element of what a call returned, under a property' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $this->list()[$this->held];
                    }
                },
                'a property of an object in a property, read' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $this->magic->nope;
                    }
                },
                'an element of an object in a property, asked for' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = isset($this->list['x']);
                    }
                },
                'a property of an object in a property, read through ?->' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $this->magic?->nope;
                    }
                },
                'a property of an object in a property, named by a call' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $this->magic->{$this->text()};
                    }
                },
                'an element of an object in a property, asked if empty' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = empty($this->list['x']);
                    }
                },
                'an element of an array under a number, added to' => function (int $turns) use ($o): void {
                    $list = ['', '', ''];
                    for ($i = 1; $i <= $turns; $i++) {
                        // The string returned here is where the number is put next.
                        $text = $this->text();
                        $list[$i % 3] .= $o;
                    }
                },
                'an element of an array under a number, an object, added to' => function (int $turns): void {
                    $list = [];
                    for ($i = 1; $i <= $turns; $i++) {
                        // As above, with the object itself.
                        $o = $this->magic();
                        $list[$i % 3] = $o;
                        $list[$i % 3] .= 'text';
                    }
                },
                'an element of an array under what a call returned, added to' => function (int $turns) use ($o): void {
                    $list = [$this->text => ''];
                    for ($i = 1; $i <= $turns; $i++) {
                        $list[$this->text()] .= $o;
                    }
                },
                'a property of $this, or else of another object, read' => function (int $turns) use ($o): void {
                    $o->readThroughABranch(true, $this, $turns);
                },
                ...oxphp_operands_this_ways($o, $this->held),
                'the $this of a closure, joined to a string' => \Closure::bind(function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $value = $this . OxphpOperands::$kept->text();
                    }
                }, $o, null),
                'an element of an object in a property, set' => function (int $turns): void {
                    for ($i = 1; $i <= $turns; $i++) {
                        $this->list[$this->held()] = [$this->held];
                    }
                },
            ];
        }
    }

    /**
     * Ways that use a property of $this in a closure written outside a class: PHP fetches
     * $this in an opcode of its own there, as an operand of another.
     *
     * @return array<string, \Closure(int): void>
     */
    function oxphp_operands_this_ways(object $magic, object $plain): array
    {
        $ways = static fn (object $bound, array $ways): array => array_map(
            static fn (\Closure $way): \Closure => \Closure::bind($way, $bound),
            $ways
        );
        return $ways($magic, [
            'a property of the $this of a closure, set' => function (int $turns): void {
                for ($i = 1; $i <= $turns; $i++) {
                    $this->nope = [OxphpOperands::$kept->held];
                }
            },
            'a property of the $this of a closure, read' => function (int $turns): void {
                for ($i = 1; $i <= $turns; $i++) {
                    $value = $this->nope;
                }
            },
            'a property of the $this of a closure, read after a call' => function (int $turns): void {
                for ($i = 1; $i <= $turns; $i++) {
                    // The object read here is where $this is put next.
                    $value = OxphpOperands::$kept->magic()->backed;
                    $value = $this->nope;
                }
            },
            'a property of what a call returned, read where $this was' => function (int $turns): void {
                for ($i = 1; $i <= $turns; $i++) {
                    $same = [$this, $i];
                    $value = OxphpOperands::$kept->magic()->nope;
                }
            },
        ]) + $ways($plain, [
            'a property of an object, or else of $this, read' => function (int $turns): void {
                for ($i = 1; $i <= $turns; $i++) {
                    $value = ($turns > 0 ? OxphpOperands::$kept->magic() : $this)->nope;
                }
            },
            'a property of $this, set to what is read from another object' => function (int $turns): void {
                $other = OxphpOperands::$kept->magic;
                for ($i = 1; $i <= $turns; $i++) {
                    $this->seen = $other->nope;
                }
            },
        ]);
    }

    OxphpOperands::$kept = new OxphpOperands();
}
